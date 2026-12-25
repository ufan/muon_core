#include "stages/pedestal_calibrator.hh"

#include <algorithm>
#include <fstream>
#include <vector>

#include "muon/calibration/baseline_extractor.hh"
#include "muon/calibration/pedestal_fitter.hh"
#include "muon/conditions/v3/provider.hh"
#include "muon/conditions/v3/registry.hh"
#include "muon/edm/batch_frame.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/ids.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/edm/readout_edm.hh"
#include "muon/edm/time.hh"
#include "muon/pipeline/stage_registry.hh"

namespace muon::calibration {

using namespace muon::edm;
using namespace muon::pipeline;

StageDescriptor PedestalCalibrator::Describe() const {
  return {
      "PedestalCalibrator",
      NodeKind::kRunReducer,
      StageConcurrency::kSerial,
      "Run-level Guo LM 3x3 pedestal extractor & fitter outputting RunExposure + optional CSV",
      {
          {"digis", "digis.cm", CalibDigi::kTypeName, true, false},
          {"summary", "calib.summary", RunExposure::kTypeName, true, true},
      },
  };
}

bool PedestalCalibrator::Configure(const StageConfig& cfg,
                                   const ConditionsBundle& conds,
                                   const BatchSchema& schema,
                                   std::string& error_out) {
  const auto desc = Describe();
  const std::string tag = ResolveEffectivePortTag(cfg, desc, "digis");
  digis_slot_ = schema.FindSlot(tag);
  if (digis_slot_ == kInvalidSlotId) {
    error_out = "PedestalCalibrator missing input column '" + tag + "'";
    return false;
  }
  const auto* spec = schema.Spec(digis_slot_);
  if (spec != nullptr && spec->type_name == RawDigi::kTypeName) {
    input_is_raw_ = true;
  } else if (spec != nullptr && spec->type_name == CalibDigi::kTypeName) {
    input_is_raw_ = false;
  } else {
    error_out = "PedestalCalibrator unsupported input type on '" + tag + "'";
    return false;
  }
  out_slot_ = ResolveConfiguredSlot(cfg, desc, "summary", schema, true, error_out);
  output_csv_path_ = cfg.params.GetString("output_csv");
  snapshot_id_ = cfg.params.GetString("snapshot_id", "calib-run");
  device_id_ = cfg.params.GetString("device_id", conds.run_id);
  cmap_.reset();
  if (conds.initial_slice) {
    const auto slot = muon::conditions::v3::ConditionTypeRegistry::Instance().SlotForType(
        muon::conditions::v3::PlanarChannelMap::kTypeId);
    cmap_ = conds.initial_slice->Get<muon::conditions::v3::PlanarChannelMap>(slot);
  }
  samples_.clear();
  total_frames_ = 0U;
  total_digis_ = 0U;
  return out_slot_ != kInvalidSlotId;
}

bool PedestalCalibrator::Accumulate(const BatchFrame& frame,
                                      StageExecContext& ctx,
                                      std::string& /*error_out*/) {
  if (!cmap_) {
    const muon::conditions::v3::ConditionsSlice* slice = nullptr;
    if (const auto& op = frame.conditions_slice_opaque()) {
      slice = static_cast<const muon::conditions::v3::ConditionsSlice*>(op.get());
    } else if (ctx.slice != nullptr) {
      slice = ctx.slice;
    }
    if (slice != nullptr) {
      const auto slot = muon::conditions::v3::ConditionTypeRegistry::Instance().SlotForType(
          muon::conditions::v3::PlanarChannelMap::kTypeId);
      cmap_ = slice->Get<muon::conditions::v3::PlanarChannelMap>(slot);
    }
  }
  if (!frame.SlotWritten(digis_slot_)) {
    return true;
  }
  ++total_frames_;
  constexpr std::size_t kMaxSamplesPerCh = 16384U;
  if (input_is_raw_) {
    const auto& col = frame.ConstColumn<RawDigi>(digis_slot_);
    for (const auto& d : col.rows()) {
      auto& vec = samples_[d.effective_elec_id()];
      if (vec.size() < kMaxSamplesPerCh) {
        vec.push_back(d.adc_signed);
      }
      ++total_digis_;
    }
  } else {
    const auto& col = frame.ConstColumn<CalibDigi>(digis_slot_);
    for (const auto& d : col.rows()) {
      const std::uint32_t eid =
          (d.elec_id32 != 0U) ? d.elec_id32 : MakeFx3ElecId(d.adm, d.chip, d.ch);
      auto& vec = samples_[eid];
      if (vec.size() < kMaxSamplesPerCh) {
        vec.push_back(d.adc_signed);
      }
      ++total_digis_;
    }
  }
  return true;
}

bool PedestalCalibrator::FinalizeRun(FrameLease& out_lease,
                                       StageExecContext& ctx,
                                       std::string& error_out) {
  if (ctx.event_depot == nullptr) {
    error_out = "PedestalCalibrator::FinalizeRun requires event_depot";
    return false;
  }
  out_lease = ctx.event_depot->AcquireOrGrow();
  if (!out_lease.valid()) {
    error_out = "PedestalCalibrator failed to acquire FrameLease from event_depot";
    return false;
  }

  std::vector<std::uint32_t> sorted_eids;
  sorted_eids.reserve(samples_.size());
  for (const auto& kv : samples_) {
    sorted_eids.push_back(kv.first);
  }
  std::sort(sorted_eids.begin(), sorted_eids.end());

  const PedestalFitter fitter;
  std::vector<ChannelPedestalResult> fitted;
  fitted.reserve(sorted_eids.size());
  std::uint64_t good = 0U;
  std::uint32_t unconn = 0U;
  std::uint32_t masked_cand = 0U;
  for (const std::uint32_t eid : sorted_eids) {
    const auto ef = UnpackElecId32(eid);
    auto res = fitter.FitChannel(ef.board, ef.group, static_cast<std::uint8_t>(ef.channel),
                                 samples_.at(eid));
    if (cmap_) {
      const auto* entry = cmap_->Lookup(ef.board, ef.group, static_cast<std::uint8_t>(ef.channel));
      if (entry == nullptr || !entry->connected) {
        res.quality_flag = ChannelQualityFlag::kUnconnected;
      }
    }
    if (res.quality_flag == ChannelQualityFlag::kGood) {
      ++good;
    } else if (res.quality_flag == ChannelQualityFlag::kUnconnected) {
      ++unconn;
    } else {
      ++masked_cand;
    }
    fitted.push_back(std::move(res));
  }

  PedestalCalibrationSnapshot snap;
  snap.meta.snapshot_id = snapshot_id_;
  snap.meta.device_id = device_id_;
  snap.meta.source_baseline_run_id = ctx.run_id;
  snap.meta.created_at = CaptureHostTimestamp();
  snap.meta.channel_count = static_cast<std::uint32_t>(fitted.size());
  snap.meta.good_count = static_cast<std::uint32_t>(good);
  snap.meta.unconnected_count = unconn;
  snap.meta.masked_candidate_count = masked_cand;
  snap.channels = std::move(fitted);

  std::string meta_json;
  std::string csv_payload;
  if (!SerializePedestalCalibration(snap, false, meta_json, csv_payload, error_out)) {
    return false;
  }

  if (!output_csv_path_.empty()) {
    std::ofstream ofs(output_csv_path_, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
      error_out = "PedestalCalibrator failed to write output_csv: " + output_csv_path_;
      return false;
    }
    ofs.write(csv_payload.data(), static_cast<std::streamsize>(csv_payload.size()));
  }

  auto& out_col = out_lease->MutableColumn<RunExposure>(out_slot_);
  out_col.clear_keep_capacity();
  RunExposure exp;
  exp.run_id = ctx.run_id;
  exp.conditions_sha256 = snap.meta.payload_sha256;
  exp.total_frames = total_frames_;
  exp.total_events = total_digis_;
  exp.total_tracks = good;
  out_col.push_back(std::move(exp));
  return true;
}

void RegisterPedestalCalibratorStage() {
  StageRegistry::Instance().RegisterType<PedestalCalibrator>();
}

}  // namespace muon::calibration
