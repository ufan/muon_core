#include "stages/common_mode_filter.hh"

#include <algorithm>
#include <cmath>

#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/registry.hh"
#include "muon/edm/batch_frame.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/ids.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/pipeline/node_metrics.hh"
#include "muon/pipeline/stage_registry.hh"

namespace muon::preprocess {

using namespace muon::edm;
using namespace muon::pipeline;
using namespace muon::conditions::v3;

StageDescriptor CommonModeFilter::Describe() const {
  return {
      "CommonModeFilter",
      NodeKind::kParallelTransform,
      StageConcurrency::kParallel,
      "Two-pass median + signal-clipped mean per-(event, chip) common-mode noise subtraction",
      {
          {"digis_in", "digis.ped", CalibDigi::kTypeName, true, false},
          {"digis_out", "digis.cm", CalibDigi::kTypeName, true, true},
      },
  };
}

bool CommonModeFilter::Configure(const StageConfig& cfg,
                                 const ConditionsBundle& conds,
                                 const BatchSchema& schema,
                                 std::string& error_out) {
  const auto desc = Describe();
  in_slot_ = ResolveConfiguredSlot(cfg, desc, "digis_in", schema, true, error_out);
  out_slot_ = ResolveConfiguredSlot(cfg, desc, "digis_out", schema, true, error_out);
  if (in_slot_ == kInvalidSlotId || out_slot_ == kInvalidSlotId) {
    return false;
  }

  cmap_slot_ = ConditionTypeRegistry::Instance().SlotForType(PlanarChannelMap::kTypeId);

  non_tracker_chambers_.clear();
  for (std::int32_t c : conds.tuning.dut_chambers) {
    non_tracker_chambers_.insert(c);
  }
  for (std::int32_t c : conds.tuning.disabled_chambers) {
    non_tracker_chambers_.insert(c);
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
  const std::size_t n_rows = in.size();
  out.reserve(n_rows);

  if (mode_ == "off" || n_rows == 0U) {
    for (const auto& d : in.rows()) {
      out.push_back(d);
    }
    return true;
  }

  const auto* slice = detail::ResolveSlicePtr(frame, ctx);
  std::shared_ptr<const detail::DenseChannelMapCache> cmap;
  const PlanarEffectiveGeometry* eff_geom = nullptr;
  if (slice != nullptr) {
    cmap = cmap_cache_.Get(slice->Get<PlanarChannelMap>(cmap_slot_));
    eff_geom = slice->GetDerived<PlanarEffectiveGeometry>().get();
  }

  auto is_non_tracker_chamber = [&](std::int32_t cid) noexcept -> bool {
    if (non_tracker_chambers_.count(cid) > 0U) {
      return true;
    }
    if (eff_geom != nullptr) {
      if (const auto* ec = eff_geom->FindChamber(cid); ec != nullptr && !ec->enabled) {
        return true;
      }
    }
    return false;
  };

  const bool has_non_tracker =
      !non_tracker_chambers_.empty() ||
      (eff_geom != nullptr &&
       std::any_of(eff_geom->chambers.begin(), eff_geom->chambers.end(),
                   [](const PlanarEffectiveChamber& c) { return !c.enabled; }));

  auto chip_prefix_of = [](const CalibDigi& d) noexcept -> std::uint32_t {
    const std::uint32_t eid =
        (d.elec_id32 != 0U) ? d.elec_id32 : MakeFx3ElecId(d.adm, d.chip, d.ch);
    return eid >> 10U;
  };

  auto& scratch = tls_scratch_.local();
  scratch.items.clear();
  scratch.items.reserve(n_rows);
  scratch.chip_offsets.assign(n_rows, 0.0f);
  scratch.burst_events.clear();

  const auto& rows = in.rows();
  bool already_sorted = true;
  for (std::uint32_t i = 0U; i < static_cast<std::uint32_t>(n_rows); ++i) {
    const auto& d = rows[i];
    if ((d.flags & kCalibFlagMasked) != 0U) {
      continue;
    }
    const std::uint32_t cp = chip_prefix_of(d);
    if (!scratch.items.empty()) {
      const auto& prev = scratch.items.back();
      if (d.event_key < prev.event_key ||
          (d.event_key == prev.event_key && cp < prev.chip_prefix)) {
        already_sorted = false;
      }
    }
    scratch.items.push_back(IndexedDigi{d.event_key, cp, i});
  }

  if (!already_sorted) {
    std::sort(scratch.items.begin(), scratch.items.end(),
              [](const IndexedDigi& a, const IndexedDigi& b) noexcept {
                if (a.event_key != b.event_key) return a.event_key < b.event_key;
                if (a.chip_prefix != b.chip_prefix) return a.chip_prefix < b.chip_prefix;
                return a.row_idx < b.row_idx;
              });
  }

  const std::size_t required_occupancy =
      (mode_ == "dense_only") ? std::max(min_chip_occupancy_, min_channels_) : min_channels_;

  double cm_sq_sum = 0.0;
  std::size_t cm_count = 0U;

  std::size_t pos = 0U;
  while (pos < scratch.items.size()) {
    const std::uint64_t ev_key = scratch.items[pos].event_key;
    const std::uint32_t cp = scratch.items[pos].chip_prefix;
    std::size_t end = pos + 1U;
    while (end < scratch.items.size() && scratch.items[end].event_key == ev_key &&
           scratch.items[end].chip_prefix == cp) {
      ++end;
    }

    const std::size_t occ = end - pos;
    bool is_dut_chip = false;
    bool has_calibrated_ped = false;
    std::size_t high_sn_count = 0U;
    for (std::size_t k = pos; k < end; ++k) {
      const auto& d = rows[scratch.items[k].row_idx];
      if ((d.flags & kCalibFlagPedFallback) == 0U) {
        has_calibrated_ped = true;
      }
      if (has_non_tracker && !is_dut_chip && cmap) {
        const std::uint32_t eid =
            (d.elec_id32 != 0U) ? d.elec_id32 : MakeFx3ElecId(d.adm, d.chip, d.ch);
        if (const auto* entry = cmap->LookupByElecId(eid);
            entry != nullptr && entry->connected && entry->chamber_id >= 0 &&
            is_non_tracker_chamber(entry->chamber_id)) {
          is_dut_chip = true;
        }
      }
      if (d.signal_adc >= 20.0f && d.sn_ratio >= 3.0f) {
        ++high_sn_count;
      }
    }
    const bool allow_burst_metric = has_calibrated_ped && !is_dut_chip;
    if (allow_burst_metric && high_sn_count >= coherent_channel_threshold_) {
      scratch.burst_events.push_back(ev_key);
    }

    if (occ >= required_occupancy) {
      scratch.vals.clear();
      scratch.vals.reserve(occ);
      for (std::size_t k = pos; k < end; ++k) {
        scratch.vals.push_back(rows[scratch.items[k].row_idx].signal_adc);
      }
      const std::size_t mid = occ / 2U;
      std::nth_element(scratch.vals.begin(),
                       scratch.vals.begin() + static_cast<std::ptrdiff_t>(mid),
                       scratch.vals.end());
      double m0 = static_cast<double>(scratch.vals[mid]);
      if ((occ & 1U) == 0U && mid > 0U) {
        const float lo = *std::max_element(scratch.vals.begin(),
                                           scratch.vals.begin() + static_cast<std::ptrdiff_t>(mid));
        m0 = 0.5 * (static_cast<double>(lo) + m0);
      }

      double sum_clipped = 0.0;
      std::size_t cnt_clipped = 0U;
      for (std::size_t k = pos; k < end; ++k) {
        const auto& d = rows[scratch.items[k].row_idx];
        const double sig_i = (d.pedestal_sigma > 0.5f) ? static_cast<double>(d.pedestal_sigma) : 1.0;
        if (std::fabs(static_cast<double>(d.signal_adc) - m0) <= outlier_sigma_ * sig_i) {
          sum_clipped += static_cast<double>(d.signal_adc);
          ++cnt_clipped;
        }
      }

      if (cnt_clipped >= min_channels_ || occ >= min_chip_occupancy_) {
        const float cm_val = static_cast<float>(
            (cnt_clipped >= min_channels_) ? (sum_clipped / static_cast<double>(cnt_clipped)) : m0);
        for (std::size_t k = pos; k < end; ++k) {
          scratch.chip_offsets[scratch.items[k].row_idx] = cm_val;
        }
        if (allow_burst_metric) {
          cm_sq_sum += static_cast<double>(cm_val) * static_cast<double>(cm_val);
          ++cm_count;
          if (std::fabs(static_cast<double>(cm_val)) >= coherent_cm_threshold_adc_) {
            scratch.burst_events.push_back(ev_key);
          }
        }
      }
    }
    pos = end;
  }

  std::sort(scratch.burst_events.begin(), scratch.burst_events.end());
  const std::size_t coherent_burst_events = static_cast<std::size_t>(std::distance(
      scratch.burst_events.begin(),
      std::unique(scratch.burst_events.begin(), scratch.burst_events.end())));

  const bool track_hist =
      (ctx.metrics != nullptr && ctx.metrics->mode() == MetricsMode::kPhysicsHist);
  if (track_hist) {
    scratch.hist_vals.clear();
    scratch.hist_vals.reserve(n_rows);
  }
  for (std::size_t i = 0U; i < n_rows; ++i) {
    auto d = rows[i];
    const float cm = scratch.chip_offsets[i];
    if (cm != 0.0f && (d.flags & kCalibFlagMasked) == 0U) {
      d.common_mode_offset = cm;
      const float old_sig = d.signal_adc;
      d.signal_adc -= cm;
      const float sig = (d.pedestal_sigma > 0.5f) ? d.pedestal_sigma : 1.0f;
      d.sn_ratio = d.signal_adc / sig;
      if ((d.flags & kCalibFlagGainApplied) != 0U && std::fabs(old_sig) > 1e-6f) {
        d.charge_fc *= (d.signal_adc / old_sig);
      } else {
        d.charge_fc = d.signal_adc * d.gain_scale;
      }
      d.flags |= kCalibFlagCmSubtracted;
    }
    out.push_back(d);
    if (track_hist) {
      scratch.hist_vals.push_back(d.signal_adc);
    }
  }
  if (track_hist && !scratch.hist_vals.empty()) {
    ctx.metrics->ObservePhysicsBatch("cm_signal_adc", scratch.hist_vals.data(),
                                     scratch.hist_vals.size(), -512.0, 4096.0, 64U);
  }
  if (ctx.metrics != nullptr) {
    if (cm_count > 0U) {
      const double cm_rms = std::sqrt(cm_sq_sum / static_cast<double>(cm_count));
      ctx.metrics->SetCustomGauge("cm_shift_rms_adc", cm_rms);
    }
    if (coherent_burst_events > 0U) {
      ctx.metrics->AddCustomGauge("coherent_burst_count",
                                  static_cast<double>(coherent_burst_events));
    }
  }
  return true;
}

void RegisterCommonModeFilterStage() {
  StageRegistry::Instance().RegisterType<CommonModeFilter>();
}

}  // namespace muon::preprocess
