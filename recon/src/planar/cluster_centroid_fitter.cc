#include "planar/cluster_centroid_fitter.hh"

#include <algorithm>
#include <cmath>
#include <vector>

#include "muon/edm/batch_frame.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/pipeline/node_metrics.hh"
#include "muon/pipeline/stage_registry.hh"

namespace muon::recon {

using namespace muon::edm;
using namespace muon::pipeline;

StageDescriptor ClusterCentroidFitter::Describe() const {
  return {
      "ClusterCentroidFitter",
      NodeKind::kParallelTransform,
      StageConcurrency::kParallel,
      "Fits Awes-log or linear charge-weighted cluster centroids & continuous S/N-aware pos_sigma_mm",
      {
          {"hits", "hits.strip", StripHit::kTypeName, false, false},
          {"clusters_in", "clusters.raw", Cluster1D::kTypeName, true, false},
          {"clusters", "clusters", Cluster1D::kTypeName, true, true},
      },
  };
}

bool ClusterCentroidFitter::Configure(const StageConfig& cfg,
                                      const ConditionsBundle& conds,
                                      const BatchSchema& schema,
                                      std::string& error_out) {
  const auto desc = Describe();
  hits_slot_ = ResolveConfiguredSlot(cfg, desc, "hits", schema, false, error_out);
  in_slot_ = ResolveConfiguredSlot(cfg, desc, "clusters_in", schema, true, error_out);
  out_slot_ = ResolveConfiguredSlot(cfg, desc, "clusters", schema, true, error_out);
  if (in_slot_ == kInvalidSlotId || out_slot_ == kInvalidSlotId) {
    return false;
  }
  geom_ = conds.geometry;
  weighting_ = cfg.params.GetString("weighting", "log");
  if (weighting_ != "log" && weighting_ != "linear" && weighting_ != "core_window") {
    error_out = "ClusterCentroidFitter invalid weighting '" + weighting_ +
                "' (expected log|linear|core_window)";
    return false;
  }
  log_w0_ = std::max(0.5, cfg.params.GetDouble("log_w0", 4.5));
  core_half_width_ = static_cast<int>(
      std::max<std::int64_t>(1, cfg.params.GetInt("core_half_width", 2)));
  layer_log_w0_.fill(log_w0_);
  layer_sigma_scale_.fill(1.0);
  if (conds.layer_tuning) {
    for (const auto& te : conds.layer_tuning->layers) {
      if (te.layer >= 0 && static_cast<std::size_t>(te.layer) < layer_log_w0_.size()) {
        layer_log_w0_[static_cast<std::size_t>(te.layer)] = std::max(0.5, te.log_w0);
        layer_sigma_scale_[static_cast<std::size_t>(te.layer)] =
            std::clamp(te.pos_sigma_scale, 0.2, 5.0);
      }
    }
  }
  return true;
}

bool ClusterCentroidFitter::Process(BatchFrame& frame,
                                    StageExecContext& ctx,
                                    std::string& /*error_out*/) {
  const auto& in = frame.ConstColumn<Cluster1D>(in_slot_);
  auto& out = frame.MutableColumn<Cluster1D>(out_slot_);
  out.clear_keep_capacity();
  out.reserve(in.size());
  // Preserve Cluster1D -> StripHit relation_pool across ClusterCentroidFitter (MED-09).
  out.relation_pool() = in.relation_pool();

  const FlatTable<StripHit>* hits =
      (hits_slot_ != kInvalidSlotId && frame.SlotWritten(hits_slot_))
          ? &frame.ConstColumn<StripHit>(hits_slot_)
          : nullptr;
  const auto& rel_pool = in.relation_pool();
  const auto& in_rows = in.rows();
  const std::size_t n_cl = in_rows.size();

  auto raw_hit_q = [&](std::uint32_t ridx) noexcept -> double {
    if (hits == nullptr || ridx >= hits->size()) return 1.0;
    const auto& h = (*hits)[ridx];
    if (h.charge_fc > 0.0f) return static_cast<double>(h.charge_fc);
    if (h.signal_adc > 0.0f) return static_cast<double>(h.signal_adc);
    return 1.0;
  };

  const bool track_hist =
      (ctx.metrics != nullptr && ctx.metrics->mode() == MetricsMode::kPhysicsHist);
  std::vector<float> hist_vals;
  if (track_hist) {
    hist_vals.reserve(n_cl);
  }

  for (std::size_t ci = 0U; ci < n_cl; ++ci) {
    Cluster1D c = in_rows[ci];
    if (hits != nullptr && c.hit_count > 0U &&
        static_cast<std::size_t>(c.first_hit_idx) + c.hit_count <= rel_pool.size()) {
      // Detect proportional valley sharing with immediate left/right split cluster on same plane.
      double first_frac = 1.0;
      double last_frac = 1.0;
      if (ci > 0U && c.hit_count >= 2U) {
        const auto& prev = in_rows[ci - 1U];
        if (prev.event_key == c.event_key && prev.layer == c.layer && prev.axis == c.axis &&
            prev.hit_count >= 2U &&
            static_cast<std::size_t>(prev.first_hit_idx) + prev.hit_count <= rel_pool.size()) {
          const std::uint32_t prev_last_ridx = rel_pool[prev.first_hit_idx + prev.hit_count - 1U];
          if (prev_last_ridx == rel_pool[c.first_hit_idx]) {
            const double ql = raw_hit_q(rel_pool[prev.first_hit_idx + prev.hit_count - 2U]);
            const double qr = raw_hit_q(rel_pool[c.first_hit_idx + 1U]);
            first_frac = (ql + qr > 0.0) ? std::clamp(qr / (ql + qr), 0.05, 0.95) : 0.5;
          }
        }
      }
      if (ci + 1U < n_cl && c.hit_count >= 2U) {
        const auto& next = in_rows[ci + 1U];
        if (next.event_key == c.event_key && next.layer == c.layer && next.axis == c.axis &&
            next.hit_count >= 2U &&
            static_cast<std::size_t>(next.first_hit_idx) + next.hit_count <= rel_pool.size()) {
          const std::uint32_t cur_last_ridx = rel_pool[c.first_hit_idx + c.hit_count - 1U];
          if (cur_last_ridx == rel_pool[next.first_hit_idx]) {
            const double ql = raw_hit_q(rel_pool[c.first_hit_idx + c.hit_count - 2U]);
            const double qr = raw_hit_q(rel_pool[next.first_hit_idx + 1U]);
            last_frac = (ql + qr > 0.0) ? std::clamp(ql / (ql + qr), 0.05, 0.95) : 0.5;
          }
        }
      }

      double q_tot = 0.0;
      double lin_wsum = 0.0;
      double lin_ws = 0.0;
      for (std::uint32_t k = 0U; k < c.hit_count; ++k) {
        const std::uint32_t ridx = rel_pool[c.first_hit_idx + k];
        if (ridx >= hits->size()) continue;
        double frac = 1.0;
        if (k == 0U) frac *= first_frac;
        if (k + 1U == c.hit_count) frac *= last_frac;
        const double q = frac * raw_hit_q(ridx);
        q_tot += q;
        lin_wsum += q;
        lin_ws += q * static_cast<double>((*hits)[ridx].strip);
      }

      if (q_tot > 0.0) {
        if (weighting_ == "log" && c.hit_count >= 2U) {
          // Awes et al., NIM A311 (1992) 130: w_i = max(0, w0 + ln(q_i / Q_tot)).
          // Suppresses asymmetric delta-ray & crosstalk tail strips without sharp truncation bias.
          double log_wsum = 0.0;
          double log_ws = 0.0;
          std::size_t active_log_strips = 0U;
          for (std::uint32_t k = 0U; k < c.hit_count; ++k) {
            const std::uint32_t ridx = rel_pool[c.first_hit_idx + k];
            if (ridx >= hits->size()) continue;
            double frac = 1.0;
            if (k == 0U) frac *= first_frac;
            if (k + 1U == c.hit_count) frac *= last_frac;
            const double q = frac * raw_hit_q(ridx);
            if (q <= 0.0) continue;
            const double eff_w0 =
                (c.layer >= 0 && static_cast<std::size_t>(c.layer) < layer_log_w0_.size())
                    ? layer_log_w0_[static_cast<std::size_t>(c.layer)]
                    : log_w0_;
            const double w = std::max(0.0, eff_w0 + std::log(q / q_tot));
            if (w > 0.0) {
              log_wsum += w;
              log_ws += w * static_cast<double>((*hits)[ridx].strip);
              ++active_log_strips;
            }
          }
          if (active_log_strips >= 2U && log_wsum > 0.0) {
            c.centroid_strip = static_cast<float>(log_ws / log_wsum);
          } else {
            c.centroid_strip = static_cast<float>(lin_ws / lin_wsum);
          }
        } else if (weighting_ == "core_window" && c.hit_count >= 2U) {
          double cw_sum = 0.0;
          double cw_ws = 0.0;
          for (std::uint32_t k = 0U; k < c.hit_count; ++k) {
            const std::uint32_t ridx = rel_pool[c.first_hit_idx + k];
            if (ridx >= hits->size()) continue;
            const auto& h = (*hits)[ridx];
            if (std::abs(static_cast<int>(h.strip) - static_cast<int>(c.seed_strip)) >
                core_half_width_) {
              continue;
            }
            double frac = 1.0;
            if (k == 0U) frac *= first_frac;
            if (k + 1U == c.hit_count) frac *= last_frac;
            const double q = frac * raw_hit_q(ridx);
            cw_sum += q;
            cw_ws += q * static_cast<double>(h.strip);
          }
          c.centroid_strip =
              static_cast<float>((cw_sum > 0.0) ? (cw_ws / cw_sum) : (lin_ws / lin_wsum));
        } else {
          c.centroid_strip = static_cast<float>(lin_ws / lin_wsum);
        }
      }
    }

    double pitch_mm = 1.6;
    if (geom_) {
      c.pos_local_mm = static_cast<float>(
          geom_->StripToLocalMm(c.layer, c.axis, static_cast<double>(c.centroid_strip)));
      if (const auto* pg = geom_->Plane(c.layer, c.axis)) {
        pitch_mm = std::max(0.05, pg->width_mm);
      }
    } else {
      c.pos_local_mm = c.centroid_strip;
    }

    // Dimensionless pitch-normalized Micromegas single-plane resolution model:
    //   sigma_u(N_s, S/N, rho) = p_l * sqrt(alpha(N_s, rho)^2 + (beta(N_s) / S/N_eff)^2)
    // where rho = sigma_diff_mm / p_l (sigma_diff ~ 0.42 mm in 5 mm Ar/CO2 drift gap).
    // At p_l = 1.6 mm (rho = 0.2625), reproduces calibrated open-sky cosmic LOO widths
    // (0.65, 0.58, 0.49, 0.74, 1.06 mm -> studentized pull MAD ~ 1.00); blends smoothly to
    // fine-pitch multi-strip charge sharing for 0.4 / 0.8 / 1.0 mm layers.
    double drift_gap_mm = 5.0;
    double sigma_scale = 1.0;
    if (geom_) {
      if (const auto* lg = geom_->Layer(c.layer)) {
        drift_gap_mm = std::max(1.0, lg->drift_gap_mm);
      }
    }
    if (c.layer >= 0 && static_cast<std::size_t>(c.layer) < layer_sigma_scale_.size()) {
      sigma_scale = layer_sigma_scale_[static_cast<std::size_t>(c.layer)];
    }
    const double sigma_diff_mm = 0.42 * std::sqrt(drift_gap_mm / 5.0);
    const double rho = sigma_diff_mm / pitch_mm;
    const double w_fine = std::clamp((rho - 0.30) / 0.55, 0.0, 1.0);

    const std::uint16_t n_s = std::max<std::uint16_t>(1U, c.strip_count);
    const double sn_eff = std::max(3.5, static_cast<double>(c.max_sn));
    static constexpr std::array<double, 5> kAlphaCoarse{0.335, 0.295, 0.240, 0.390, 0.540};
    static constexpr std::array<double, 5> kBeta{0.580, 0.650, 0.620, 0.780, 0.860};
    const std::size_t idx = std::min<std::size_t>(n_s - 1U, 4U);
    double alpha_c = kAlphaCoarse[idx];
    double beta = kBeta[idx];
    if (n_s > 5U) {
      alpha_c += 0.07 * static_cast<double>(n_s - 5U);
    }

    const double n_core = std::max(2.0, std::round(1.5 + 2.2 * rho));
    double alpha_f = 0.289;
    if (n_s == 1U) {
      alpha_f = 1.0 / std::sqrt(12.0);
    } else if (static_cast<double>(n_s) <= n_core) {
      alpha_f = 0.18;
    } else {
      alpha_f = 0.18 + 0.04 * (static_cast<double>(n_s) - n_core);
    }
    const double alpha = (1.0 - w_fine) * alpha_c + w_fine * alpha_f;
    const double beta_eff = (1.0 - w_fine) * beta + w_fine * (0.45 * beta);
    const double sigma_mm =
        sigma_scale * pitch_mm * std::hypot(alpha, beta_eff / sn_eff);
    c.pos_sigma_mm = static_cast<float>(std::clamp(sigma_mm, 0.07 * pitch_mm, 4.0 * pitch_mm));

    out.push_back(c);

    if (track_hist) {
      hist_vals.push_back(static_cast<float>(c.strip_count));
    }
  }
  if (track_hist && !hist_vals.empty()) {
    ctx.metrics->ObservePhysicsBatch("cluster_strip_count", hist_vals.data(), hist_vals.size(),
                                     0.0, 32.0, 32U);
  }
  return true;
}

void RegisterClusterCentroidFitterStage() {
  StageRegistry::Instance().RegisterType<ClusterCentroidFitter>();
}

}  // namespace muon::recon
