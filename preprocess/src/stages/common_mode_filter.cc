#include "stages/common_mode_filter.hh"

#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <vector>

#include "muon/edm/batch_frame.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/ids.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/pipeline/node_metrics.hh"
#include "muon/pipeline/stage_registry.hh"

namespace muon::preprocess {

using namespace muon::edm;
using namespace muon::pipeline;

StageDescriptor CommonModeFilter::Describe() const {
  return {
      "CommonModeFilter",
      NodeKind::kParallelTransform,
      StageConcurrency::kParallel,
      "Per-(event, chip) outlier-trimmed common-mode noise subtraction",
      {
          {"digis_in", "digis.ped", CalibDigi::kTypeName, true, false},
          {"digis_out", "digis.cm", CalibDigi::kTypeName, true, true},
      },
  };
}

bool CommonModeFilter::Configure(const StageConfig& cfg,
                                 const ConditionsBundle& /*conds*/,
                                 const BatchSchema& schema,
                                 std::string& error_out) {
  const auto desc = Describe();
  in_slot_ = ResolveConfiguredSlot(cfg, desc, "digis_in", schema, true, error_out);
  out_slot_ = ResolveConfiguredSlot(cfg, desc, "digis_out", schema, true, error_out);
  if (in_slot_ == kInvalidSlotId || out_slot_ == kInvalidSlotId) {
    return false;
  }

  mode_ = cfg.params.GetString("mode", "dense_only");
  if (mode_ != "dense_only" && mode_ != "always" && mode_ != "off") {
    error_out = "CommonModeFilter invalid mode '" + mode_ + "' (expected dense_only|always|off)";
    return false;
  }
  min_chip_occupancy_ = static_cast<std::size_t>(
      std::max<std::int64_t>(2, cfg.params.GetInt("min_chip_occupancy", 96)));
  min_channels_ = static_cast<std::size_t>(
      std::max<std::int64_t>(2, cfg.params.GetInt("min_channels", 32)));
  outlier_sigma_ = cfg.params.GetDouble("outlier_sigma", 3.5);
  coherent_cm_threshold_adc_ = cfg.params.GetDouble("coherent_cm_threshold_adc", 120.0);
  coherent_channel_threshold_ = static_cast<std::size_t>(
      std::max<std::int64_t>(8, cfg.params.GetInt("coherent_channel_threshold", 48)));
  return true;
}

bool CommonModeFilter::Process(BatchFrame& frame,
                               StageExecContext& ctx,
                               std::string& /*error_out*/) {
  const auto& in = frame.ConstColumn<CalibDigi>(in_slot_);
  auto& out = frame.MutableColumn<CalibDigi>(out_slot_);
  out.clear_keep_capacity();
  out.reserve(in.size());

  if (mode_ == "off") {
    for (const auto& d : in.rows()) {
      out.push_back(d);
    }
    return true;
  }

  struct ChipGroupKey {
    std::uint64_t event_key;
    std::uint32_t chip_prefix;  // elec_id[31..10] covers (board/adm, group/chip)
    bool operator<(const ChipGroupKey& o) const noexcept {
      if (event_key != o.event_key) return event_key < o.event_key;
      return chip_prefix < o.chip_prefix;
    }
  };

  auto group_of = [](const CalibDigi& d) noexcept -> ChipGroupKey {
    const std::uint32_t eid =
        (d.elec_id32 != 0U) ? d.elec_id32 : MakeFx3ElecId(d.adm, d.chip, d.ch);
    return ChipGroupKey{d.event_key, eid >> 10U};
  };

  std::map<ChipGroupKey, std::size_t> chip_occupancy;
  std::map<ChipGroupKey, std::size_t> chip_high_sn_count;
  std::map<ChipGroupKey, std::vector<float>> group_vals;
  for (const auto& d : in.rows()) {
    if ((d.flags & kCalibFlagMasked) != 0U) {
      continue;
    }
    const ChipGroupKey gk = group_of(d);
    ++chip_occupancy[gk];
    if (d.signal_adc >= 20.0f && d.sn_ratio >= 3.0f) {
      ++chip_high_sn_count[gk];
    }
    const double outlier_thresh = outlier_sigma_ * static_cast<double>(d.pedestal_sigma);
    if (std::fabs(static_cast<double>(d.signal_adc)) <= outlier_thresh) {
      group_vals[gk].push_back(d.signal_adc);
    }
  }

  const std::size_t required_occupancy =
      (mode_ == "dense_only") ? std::max(min_chip_occupancy_, min_channels_) : min_channels_;

  std::map<ChipGroupKey, float> cm_offsets;
  double cm_sq_sum = 0.0;
  std::size_t cm_count = 0U;
  std::set<std::uint64_t> burst_event_keys;
  for (const auto& kv : chip_high_sn_count) {
    if (kv.second >= coherent_channel_threshold_) {
      burst_event_keys.insert(kv.first.event_key);
    }
  }
  for (auto& kv : group_vals) {
    const std::size_t total_chip_ch = chip_occupancy[kv.first];
    auto& v = kv.second;
    if (total_chip_ch < required_occupancy || v.size() < min_channels_) {
      continue;
    }
    std::sort(v.begin(), v.end());
    // Trimmed median over central 50% of baseline channels.
    const std::size_t lo = v.size() / 4U;
    const std::size_t hi = v.size() - lo;
    const std::size_t mid = lo + (hi - lo) / 2U;
    const float cm_val = v[mid];
    cm_offsets[kv.first] = cm_val;
    cm_sq_sum += static_cast<double>(cm_val) * static_cast<double>(cm_val);
    ++cm_count;
    if (std::fabs(static_cast<double>(cm_val)) >= coherent_cm_threshold_adc_) {
      burst_event_keys.insert(kv.first.event_key);
    }
  }

  if (ctx.metrics != nullptr) {
    if (!burst_event_keys.empty()) {
      ctx.metrics->AddCustomGauge("coherent_burst_count",
                                  static_cast<double>(burst_event_keys.size()));
    }
    if (cm_count > 0U) {
      ctx.metrics->SetCustomGauge("cm_shift_rms_adc",
                                  std::sqrt(cm_sq_sum / static_cast<double>(cm_count)));
    }
  }

  for (auto d : in.rows()) {
    const auto it = cm_offsets.find(group_of(d));
    const float cm = (it != cm_offsets.end()) ? it->second : 0.0f;
    if (cm != 0.0f) {
      d.common_mode_offset = cm;
      const float old_sig = d.signal_adc;
      d.signal_adc -= cm;
      d.sn_ratio = d.signal_adc / ((d.pedestal_sigma > 0.5f) ? d.pedestal_sigma : 1.0f);
      if ((d.flags & kCalibFlagGainApplied) != 0U && std::fabs(old_sig) > 1e-6f) {
        d.charge_fc *= (d.signal_adc / old_sig);
      } else {
        d.charge_fc = d.signal_adc * d.gain_scale;
      }
      d.flags |= kCalibFlagCmSubtracted;
    }
    out.push_back(d);
    if (ctx.metrics != nullptr && ctx.metrics->mode() == MetricsMode::kPhysicsHist) {
      ctx.metrics->ObservePhysics("cm_signal_adc", static_cast<double>(d.signal_adc), -512.0,
                                  4096.0, 64U);
    }
  }
  return true;
}

void RegisterCommonModeFilterStage() {
  StageRegistry::Instance().RegisterType<CommonModeFilter>();
}

}  // namespace muon::preprocess
