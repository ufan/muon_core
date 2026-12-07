#include "stages/pedestal_subtractor.hh"

#include <cmath>
#include <optional>
#include <string>

#include "muon/conditions/conditions_store.hh"
#include "muon/edm/batch_frame.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/edm/readout_edm.hh"
#include "muon/pipeline/stage_registry.hh"

namespace muon::preprocess {

using namespace muon::edm;
using namespace muon::pipeline;

StageDescriptor PedestalSubtractor::Describe() const {
  return {
      "PedestalSubtractor",
      NodeKind::kParallelTransform,
      StageConcurrency::kParallel,
      "Subtracts channel pedestal means and computes initial S/N ratio",
      {
          {"digis_in", "digis.raw", RawDigi::kTypeName, true, false},
          {"digis_out", "digis.ped", CalibDigi::kTypeName, true, true},
      },
  };
}

bool PedestalSubtractor::Configure(const StageConfig& cfg,
                                   const ConditionsBundle& conds,
                                   const BatchSchema& schema,
                                   std::string& error_out) {
  const auto desc = Describe();
  in_slot_ = ResolveConfiguredSlot(cfg, desc, "digis_in", schema, true, error_out);
  out_slot_ = ResolveConfiguredSlot(cfg, desc, "digis_out", schema, true, error_out);
  if (in_slot_ == kInvalidSlotId || out_slot_ == kInvalidSlotId) {
    return false;
  }

  polarity_ = conds.signal_polarity;
  const std::string pol_override = cfg.params.GetString("signal_polarity");
  if (pol_override == "negative") polarity_ = SignalPolarity::kNegative;
  if (pol_override == "positive") polarity_ = SignalPolarity::kPositive;
  if (pol_override == "abs") polarity_ = SignalPolarity::kAbs;

  const float default_mean =
      static_cast<float>(cfg.params.GetDouble("default_pedestal", 16384.0));
  const float default_sigma =
      static_cast<float>(cfg.params.GetDouble("default_sigma", 640.0));
  store_.Clear();
  store_.SetDefaults(default_mean, default_sigma);

  const std::string ped_path = cfg.params.GetString("pedestal_csv", conds.pedestal_csv_path);
  std::string load_err;
  if (!ped_path.empty()) {
    (void)store_.LoadFromCsvFile(ped_path, load_err);
  } else if (conds.conditions_store != nullptr && conds.conditions_store->IsOpen()) {
    std::optional<muon::conditions::IovRecord> iov;
    std::string iov_err;
    if (conds.conditions_store->ResolveIovAt("pedestal", "default", 0, iov, iov_err) &&
        iov.has_value()) {
      muon::conditions::BlobRecord blob;
      if (conds.conditions_store->GetBlob(iov->blob_sha256, blob, iov_err) &&
          !blob.bytes.empty()) {
        const std::string_view csv_sv(reinterpret_cast<const char*>(blob.bytes.data()),
                                      blob.bytes.size());
        (void)store_.LoadFromCsvString(csv_sv, iov_err);
      }
    }
  }
  return true;
}

bool PedestalSubtractor::Process(BatchFrame& frame,
                                   StageExecContext& /*ctx*/,
                                   std::string& /*error_out*/) {
  const auto& raw = frame.ConstColumn<RawDigi>(in_slot_);
  auto& out = frame.MutableColumn<CalibDigi>(out_slot_);
  out.clear_keep_capacity();
  out.reserve(raw.size());

  for (const auto& r : raw.rows()) {
    const std::uint32_t eid = r.effective_elec_id();
    const PedestalCalibEntry ped = store_.Lookup(eid);
    const float adc_f = static_cast<float>(r.adc_signed);
    float sig = 0.0f;
    if (polarity_ == SignalPolarity::kNegative) {
      sig = ped.mean - adc_f;
    } else if (polarity_ == SignalPolarity::kPositive) {
      sig = adc_f - ped.mean;
    } else {
      sig = std::fabs(adc_f - ped.mean);
    }

    CalibDigi c;
    c.event_key = r.event_key;
    c.unwrapped_ticks = r.unwrapped_ticks;
    c.trigger_id = r.trigger_id;
    c.elec_id32 = eid;
    c.adc_signed = r.adc_signed;
    c.pedestal_mean = ped.mean;
    c.pedestal_sigma = (ped.sigma > 0.5f) ? ped.sigma : 1.0f;
    c.signal_adc = sig;
    c.gain_scale = 1.0f;
    c.charge_fc = sig;
    c.sn_ratio = sig / c.pedestal_sigma;
    c.adm = r.adm;
    c.chip = r.chip;
    c.ch = r.ch;
    c.flags = kCalibFlagNone;
    if (!ped.valid) {
      c.flags |= kCalibFlagPedFallback;
    }
    if (ped.masked) {
      c.flags |= kCalibFlagMasked;
    }
    out.push_back(c);
  }
  return true;
}

void RegisterPedestalSubtractorStage() {
  StageRegistry::Instance().RegisterType<PedestalSubtractor>();
}

}  // namespace muon::preprocess
