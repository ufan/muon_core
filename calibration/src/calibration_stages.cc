#include "muon/calibration/calibration_stages.hh"

#include <cstdint>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <tuple>
#include <vector>

#include "muon/calibration/baseline_extractor.hh"
#include "muon/calibration/pedestal_fitter.hh"
#include "muon/edm/batch_frame.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/pipeline/stage.hh"
#include "muon/pipeline/stage_registry.hh"

namespace muon::calibration {
namespace {

using namespace muon::edm;
using namespace muon::pipeline;

// PedestalCalibrator (kRunReducer): accumulates channel ADC distributions across streaming
// frames (either RawDigi or post-CM CalibDigi) and runs Guo LM 3x3 pedestal fitting on EOF.
class PedestalCalibrator final : public IStage {
 public:
  StageDescriptor Describe() const override {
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

  bool Configure(const StageConfig& cfg,
                 const ConditionsBundle& conds,
                 const BatchSchema& schema,
                 std::string& error_out) override {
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
    device_id_ = cfg.params.GetString("device_id", conds.detector_model);
    cmap_ = conds.channel_map;
    samples_.clear();
    total_frames_ = 0U;
    total_digis_ = 0U;
    return out_slot_ != kInvalidSlotId;
  }

  bool Accumulate(const BatchFrame& frame,
                  StageExecContext& /*ctx*/,
                  std::string& /*error_out*/) override {
    if (!frame.SlotWritten(digis_slot_)) {
      return true;
    }
    ++total_frames_;
    if (input_is_raw_) {
      const auto& col = frame.ConstColumn<RawDigi>(digis_slot_);
      for (const auto& d : col.rows()) {
        samples_[{d.adm, d.chip, d.ch}].push_back(d.adc_signed);
        ++total_digis_;
      }
    } else {
      const auto& col = frame.ConstColumn<CalibDigi>(digis_slot_);
      for (const auto& d : col.rows()) {
        samples_[{d.adm, d.chip, d.ch}].push_back(d.adc_signed);
        ++total_digis_;
      }
    }
    return true;
  }

  bool FinalizeRun(FrameLease& out_lease,
                   StageExecContext& ctx,
                   std::string& error_out) override {
    if (ctx.event_depot == nullptr) {
      error_out = "PedestalCalibrator::FinalizeRun requires event_depot";
      return false;
    }
    out_lease = ctx.event_depot->AcquireBlocking();
    if (!out_lease.valid()) {
      error_out = "PedestalCalibrator failed to acquire FrameLease from event_depot";
      return false;
    }

    const PedestalFitter fitter;
    std::vector<ChannelPedestalResult> fitted;
    fitted.reserve(samples_.size());
    std::uint64_t good = 0U;
    for (const auto& kv : samples_) {
      const auto& [adm, chip, ch] = kv.first;
      auto res = fitter.FitChannel(adm, chip, ch, kv.second);
      if (res.quality_flag == ChannelQualityFlag::kGood) {
        ++good;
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

 private:
  using Key = std::tuple<std::uint8_t, std::uint8_t, std::uint8_t>;
  SlotId digis_slot_{kInvalidSlotId};
  SlotId out_slot_{kInvalidSlotId};
  bool input_is_raw_{false};
  std::string output_csv_path_{};
  std::string snapshot_id_{"calib-run"};
  std::string device_id_{"shentie"};
  std::shared_ptr<const muon::conditions::ChannelMap> cmap_{};
  std::map<Key, std::vector<std::int32_t>> samples_{};
  std::uint64_t total_frames_{0};
  std::uint64_t total_digis_{0};
};

struct AutoCalibrationRegistrar {
  AutoCalibrationRegistrar() { RegisterCalibrationStages(); }
} g_auto_calib_registrar;

}  // namespace

void RegisterCalibrationStages() {
  static std::once_flag once;
  std::call_once(once, []() {
    StageRegistry::Instance().RegisterType<PedestalCalibrator>();
  });
}

}  // namespace muon::calibration
