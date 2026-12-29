#include "stages/pedestal_subtractor.hh"

#include <algorithm>
#include <cmath>
#include <memory>
#include <string>

#include <muon/wire/fx3/protocol.hh>

#include "muon/conditions/v3/registry.hh"
#include "muon/edm/batch_frame.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/edm/readout_edm.hh"
#include "muon/pipeline/node_metrics.hh"
#include "muon/pipeline/stage_registry.hh"
#include "v3_slice_lookup.hh"

namespace muon::preprocess {

using namespace muon::edm;
using namespace muon::pipeline;
using namespace muon::conditions::v3;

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

  auto& reg = ConditionTypeRegistry::Instance();
  ped_slot_ = reg.SlotForType(PlanarPedestal::kTypeId);
  thr_slot_ = reg.SlotForType(PlanarTriggerThreshold::kTypeId);

  polarity_ = conds.tuning.signal_polarity;
  const std::string pol_override = cfg.params.GetString("signal_polarity");
  if (pol_override == "negative") polarity_ = SignalPolarity::kNegative;
  if (pol_override == "positive") polarity_ = SignalPolarity::kPositive;
  if (pol_override == "abs") polarity_ = SignalPolarity::kAbs;

  default_mean_ = static_cast<float>(cfg.params.GetDouble("default_pedestal", 16384.0));
  default_sigma_ = static_cast<float>(cfg.params.GetDouble("default_sigma", 250.0));
  online_ema_alpha_ = std::clamp(cfg.params.GetDouble("online_ema_alpha", 0.0), 0.0, 0.25);
  online_ema_guard_sigma_ =
      std::max(1.0, cfg.params.GetDouble("online_ema_guard_sigma", 3.0));
  online_ema_baseline_only_ = cfg.params.GetBool("online_ema_baseline_only", true);
  {
    std::lock_guard<std::mutex> lk(ema_mu_);
    online_means_.clear();
  }
  {
    std::lock_guard<std::mutex> clk(cache_mu_);
    cached_ped_raw_ = nullptr;
    cached_thr_raw_ = nullptr;
    cached_ped_owner_.reset();
    cached_thr_owner_.reset();
    cached_store_.reset();
  }

  static_store_.Clear();
  static_store_.SetDefaults(default_mean_, default_sigma_);
  use_static_csv_ = false;

  const std::string ped_path = cfg.params.GetString("pedestal_csv", "");
  if (!ped_path.empty()) {
    if (!static_store_.LoadFromCsvFile(ped_path, error_out)) {
      error_out = "PedestalSubtractor failed loading pedestal_csv '" + ped_path + "': " + error_out;
      return false;
    }
    use_static_csv_ = true;
  }
  return true;
}

bool PedestalSubtractor::Process(BatchFrame& frame,
                                 StageExecContext& ctx,
                                 std::string& /*error_out*/) {
  const auto& raw = frame.ConstColumn<RawDigi>(in_slot_);
  auto& out = frame.MutableColumn<CalibDigi>(out_slot_);
  out.clear_keep_capacity();
  out.reserve(raw.size());

  std::shared_ptr<const PedestalCalibStore> slice_store;
  const PedestalCalibStore* active_store = &static_store_;

  if (!use_static_csv_) {
    const auto* slice = detail::ResolveSlicePtr(frame, ctx);
    if (slice != nullptr) {
      const auto ped = slice->Get<PlanarPedestal>(ped_slot_);
      const auto thr = slice->Get<PlanarTriggerThreshold>(thr_slot_);
      if (ped) {
        std::lock_guard<std::mutex> clk(cache_mu_);
        if (cached_ped_raw_ != ped.get() || cached_thr_raw_ != thr.get() ||
            cached_ped_owner_.lock() != ped || cached_thr_owner_.lock() != thr || !cached_store_) {
          auto built = std::make_shared<PedestalCalibStore>();
          built->SetDefaults(default_mean_, default_sigma_);
          built->LoadFromPlanarPedestal(*ped, thr.get());
          cached_ped_raw_ = ped.get();
          cached_thr_raw_ = thr.get();
          cached_ped_owner_ = ped;
          cached_thr_owner_ = thr;
          cached_store_ = std::move(built);
        }
        slice_store = cached_store_;
        active_store = slice_store.get();
      }
    }
  }

  std::size_t ema_updates = 0U;
  std::size_t fallback_digis = 0U;
  std::size_t saturated_digis = 0U;
  for (const auto& r : raw.rows()) {
    const std::uint32_t eid = r.effective_elec_id();
    const PedestalCalibEntry ped = active_store->Lookup(eid);
    const double adc_d = static_cast<double>(r.adc_signed);
    double mean_used = static_cast<double>(ped.mean);

    const bool allow_ema_here =
        online_ema_alpha_ > 0.0 &&
        (!online_ema_baseline_only_ || r.trigger_mode == muon::wire::fx3::kUsbModeBaseline);
    if (allow_ema_here) {
      std::lock_guard<std::mutex> lk(ema_mu_);
      auto [it, inserted] = online_means_.emplace(eid, mean_used);
      mean_used = it->second;
      const double diff = adc_d - mean_used;
      const double sig_guard = (ped.sigma > 0.5f) ? static_cast<double>(ped.sigma) : 1.0;
      if (!ped.masked && std::fabs(diff) <= online_ema_guard_sigma_ * sig_guard) {
        it->second = (1.0 - online_ema_alpha_) * mean_used + online_ema_alpha_ * adc_d;
        ++ema_updates;
      }
    } else if (online_ema_alpha_ > 0.0) {
      std::lock_guard<std::mutex> lk(ema_mu_);
      const auto it = online_means_.find(eid);
      if (it != online_means_.end()) {
        mean_used = it->second;
      }
    }

    double sig_d = 0.0;
    if (polarity_ == SignalPolarity::kNegative) {
      sig_d = mean_used - adc_d;
    } else if (polarity_ == SignalPolarity::kPositive) {
      sig_d = adc_d - mean_used;
    } else {
      sig_d = std::fabs(adc_d - mean_used);
    }
    const float sig = static_cast<float>(sig_d);

    CalibDigi c;
    c.event_key = r.event_key;
    c.unwrapped_ticks = r.unwrapped_ticks;
    c.trigger_id = r.trigger_id;
    c.elec_id32 = eid;
    c.adc_signed = r.adc_signed;
    c.pedestal_mean = static_cast<float>(mean_used);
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
      ++fallback_digis;
    }
    if (ped.masked) {
      c.flags |= kCalibFlagMasked;
    }
    const bool neg_rail_sat =
        (polarity_ == SignalPolarity::kNegative || polarity_ == SignalPolarity::kAbs) &&
        (r.adc_signed <= 1);
    const bool pos_rail_sat =
        (polarity_ == SignalPolarity::kPositive || polarity_ == SignalPolarity::kAbs) &&
        (r.adc_signed >= 0xFFFF && (r.adc_raw == 0xFFFFU || r.adc_raw >= 0xFFFFFEU));
    if (neg_rail_sat || pos_rail_sat) {
      // Purely observational metadata tag: never blocks/suppresses hit or track reconstruction.
      c.flags |= kCalibFlagAdcSaturated;
      ++saturated_digis;
    }
    out.push_back(c);
  }
  if (ctx.metrics != nullptr) {
    if (online_ema_alpha_ > 0.0 && ema_updates > 0U) {
      ctx.metrics->AddCustomGauge("online_ped_updates", static_cast<double>(ema_updates));
    }
    if (fallback_digis > 0U) {
      ctx.metrics->AddCustomGauge("pedestal_fallback_digis",
                                  static_cast<double>(fallback_digis));
    }
    if (saturated_digis > 0U) {
      ctx.metrics->AddCustomGauge("adc_saturated_digis",
                                  static_cast<double>(saturated_digis));
    }
  }
  return true;
}

void RegisterPedestalSubtractorStage() {
  StageRegistry::Instance().RegisterType<PedestalSubtractor>();
}

}  // namespace muon::preprocess
