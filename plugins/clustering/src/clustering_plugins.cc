#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "muon/conditions/detector_geometry.hh"
#include "muon/edm/batch_frame.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/pipeline/node_metrics.hh"
#include "muon/pipeline/stage.hh"
#include "muon/pipeline/stage_registry.hh"

namespace muon::plugin::clustering {
namespace {

using namespace muon::edm;
using namespace muon::pipeline;

constexpr double kPi = 3.14159265358979323846;

double ComputeContinuousSigmaMm(double pitch_mm, std::uint16_t strip_count, float max_sn) noexcept {
  const double p = std::max(0.05, pitch_mm);
  const double rho = 0.42 / p;
  const double w_fine = std::clamp((rho - 0.30) / 0.55, 0.0, 1.0);
  const std::uint16_t n_s = std::max<std::uint16_t>(1U, strip_count);
  const double sn_eff = std::max(3.5, static_cast<double>(max_sn));
  static constexpr std::array<double, 5> kAlphaCoarse{0.353, 0.316, 0.247, 0.425, 0.594};
  static constexpr std::array<double, 5> kBeta{0.594, 0.688, 0.656, 0.844, 0.938};
  const std::size_t idx = std::min<std::size_t>(n_s - 1U, 4U);
  double alpha_c = kAlphaCoarse[idx];
  const double beta = kBeta[idx];
  if (n_s > 5U) {
    alpha_c += 0.10 * static_cast<double>(n_s - 5U);
  }
  const double n_core = std::max(2.0, std::round(1.5 + 2.2 * rho));
  double alpha_f = (n_s == 1U)
                       ? (1.0 / std::sqrt(12.0))
                       : ((static_cast<double>(n_s) <= n_core)
                              ? 0.20
                              : (0.20 + 0.10 * (static_cast<double>(n_s) - n_core)));
  const double alpha = (1.0 - w_fine) * alpha_c + w_fine * alpha_f;
  const double sigma_mm = p * std::hypot(alpha, beta / sn_eff);
  return std::clamp(sigma_mm, 0.16 * p, 4.0 * p);
}

// 1. MathiesonPeakClusterFinder (Mathieson 1988, NIM A270 602):
//    Gatti-Mathieson cathode strip induced-charge distribution expectation-maximization (EM)
//    multi-peak deconvolution for wide / overlapping Micromegas clusters & delta-ray shoulders.
class MathiesonPeakClusterFinder final : public IStage {
 public:
  StageDescriptor Describe() const override {
    return {
        "MathiesonPeakClusterFinder",
        NodeKind::kParallelTransform,
        StageConcurrency::kParallel,
        "Plugin Gatti-Mathieson EM multi-peak deconvolution strip cluster finder (Mathieson 1988)",
        {
            {"hits", "hits.strip", StripHit::kTypeName, true, false},
            {"clusters", "clusters.raw", Cluster1D::kTypeName, true, true},
        },
    };
  }

  bool Configure(const StageConfig& cfg,
                 const ConditionsBundle& /*conds*/,
                 const BatchSchema& schema,
                 std::string& error_out) override {
    const auto desc = Describe();
    hits_slot_ = ResolveConfiguredSlot(cfg, desc, "hits", schema, true, error_out);
    out_slot_ = ResolveConfiguredSlot(cfg, desc, "clusters", schema, true, error_out);
    max_gap_ = static_cast<int>(std::max<std::int64_t>(0, cfg.params.GetInt("max_gap", 0)));
    require_seed_ = cfg.params.GetBool("require_seed", true);
    min_cluster_charge_ = static_cast<float>(cfg.params.GetDouble("min_cluster_charge_fc", 0.0));
    max_plane_hits_ = static_cast<std::size_t>(
        std::max<std::int64_t>(0, cfg.params.GetInt("max_plane_hits", 64)));
    em_iterations_ = static_cast<int>(std::clamp<std::int64_t>(
        cfg.params.GetInt("em_iterations", 8), 2, 32));
    // Dimensionless Mathieson K2 parameter (~0.75-0.95 for 128 um amplification / 5 mm drift gap).
    mathieson_k2_ = std::clamp(cfg.params.GetDouble("mathieson_k2", 0.88), 0.2, 3.0);
    valley_ratio_ = std::clamp(cfg.params.GetDouble("valley_ratio", 0.65), 0.1, 0.98);
    return hits_slot_ != kInvalidSlotId && out_slot_ != kInvalidSlotId;
  }

  bool Process(BatchFrame& frame,
               StageExecContext& /*ctx*/,
               std::string& /*error_out*/) override {
    const auto& hits = frame.ConstColumn<StripHit>(hits_slot_);
    auto& out = frame.MutableColumn<Cluster1D>(out_slot_);
    out.clear_keep_capacity();
    if (hits.empty()) return true;

    struct HitIdx {
      std::uint32_t row_idx;
      std::uint64_t event_key;
      std::int8_t layer;
      char axis;
      std::int16_t strip;
    };
    std::vector<HitIdx> order;
    order.reserve(hits.size());
    for (std::uint32_t i = 0U; i < static_cast<std::uint32_t>(hits.size()); ++i) {
      const auto& h = hits[i];
      if (h.layer < 0 || h.strip < 0 ||
          (h.axis != 'X' && h.axis != 'Y' && h.axis != 'U' && h.axis != 'V')) {
        continue;
      }
      order.push_back(HitIdx{i, h.event_key, h.layer, h.axis, h.strip});
    }
    std::sort(order.begin(), order.end(), [](const HitIdx& a, const HitIdx& b) noexcept {
      if (a.event_key != b.event_key) return a.event_key < b.event_key;
      if (a.layer != b.layer) return a.layer < b.layer;
      if (a.axis != b.axis) return a.axis < b.axis;
      return a.strip < b.strip;
    });

    if (max_plane_hits_ > 0U && !order.empty()) {
      std::size_t wr = 0U, sb = 0U;
      while (sb < order.size()) {
        std::size_t se = sb + 1U;
        while (se < order.size() && order[se].event_key == order[sb].event_key &&
               order[se].layer == order[sb].layer && order[se].axis == order[sb].axis) {
          ++se;
        }
        if (se - sb <= max_plane_hits_) {
          for (std::size_t k = sb; k < se; ++k) order[wr++] = order[k];
        }
        sb = se;
      }
      order.resize(wr);
    }

    auto hit_q = [&](std::size_t ord_i) noexcept -> double {
      const auto& h = hits[order[ord_i].row_idx];
      if (h.charge_fc > 0.0f) return static_cast<double>(h.charge_fc);
      if (h.signal_adc > 0.0f) return static_cast<double>(h.signal_adc);
      return 1.0;
    };

    // Integrated Mathieson charge fraction over strip [s - 0.5, s + 0.5] centered at mu (strip units).
    const double k2 = mathieson_k2_;
    const double norm_k1 = 1.0 / (4.0 * std::atan(std::sqrt(std::tanh(0.5 * kPi * k2))));
    auto mathieson_strip_prob = [&](double s_center, double mu) noexcept -> double {
      auto cdf = [&](double u) noexcept -> double {
        const double t = std::tanh(0.5 * kPi * k2 * u);
        const double st = std::sqrt(std::max(1e-12, std::tanh(0.5 * kPi * k2)));
        return std::atan(t / st);
      };
      const double val = 2.0 * norm_k1 * (cdf(s_center + 0.5 - mu) - cdf(s_center - 0.5 - mu));
      return std::max(1e-9, val);
    };

    auto& rel_pool = out.relation_pool();
    std::size_t pos = 0U;
    while (pos < order.size()) {
      std::size_t end = pos + 1U;
      std::int16_t prev_s = order[pos].strip;
      while (end < order.size() && order[end].event_key == order[pos].event_key &&
             order[end].layer == order[pos].layer && order[end].axis == order[pos].axis) {
        if (static_cast<int>(order[end].strip) - static_cast<int>(prev_s) <= max_gap_ + 1) {
          prev_s = order[end].strip;
          ++end;
        } else {
          break;
        }
      }

      const std::size_t m = end - pos;
      // Identify local maxima peaks separated by a genuine valley.
      std::vector<std::size_t> peaks;
      for (std::size_t k = pos; k < end; ++k) {
        const double qk = hit_q(k);
        const bool ge_l = (k == pos) || (qk >= hit_q(k - 1U));
        const bool gt_r = (k + 1U == end) || (qk > hit_q(k + 1U));
        if (ge_l && gt_r) {
          if (!peaks.empty()) {
            const std::size_t prev_pk = peaks.back();
            double min_v = qk;
            for (std::size_t v = prev_pk + 1U; v < k; ++v) {
              min_v = std::min(min_v, hit_q(v));
            }
            if (min_v > valley_ratio_ * std::min(hit_q(prev_pk), qk)) {
              if (qk > hit_q(prev_pk)) {
                peaks.back() = k;
              }
              continue;
            }
          }
          peaks.push_back(k);
        }
      }

      if (peaks.size() <= 1U || m < 3U) {
        // Single-component Mathieson MLE / COG cluster.
        const std::uint32_t rel_first = static_cast<std::uint32_t>(rel_pool.size());
        double q_tot = 0.0, adc_tot = 0.0, ws = 0.0;
        float max_sn = 0.0f;
        std::int16_t seed_strip = order[pos].strip;
        bool has_seed = false;
        int gaps = 0;
        for (std::size_t k = pos; k < end; ++k) {
          if (k > pos) {
            const int d = static_cast<int>(order[k].strip) - static_cast<int>(order[k - 1U].strip);
            if (d > 1) gaps += (d - 1);
          }
          const std::uint32_t hidx = order[k].row_idx;
          rel_pool.push_back(hidx);
          const auto& h = hits[hidx];
          const double q = hit_q(k);
          q_tot += static_cast<double>(h.charge_fc);
          adc_tot += static_cast<double>(h.signal_adc);
          ws += q * static_cast<double>(h.strip);
          if (h.sn_ratio > max_sn) {
            max_sn = h.sn_ratio;
            seed_strip = h.strip;
          }
          if (h.is_seed) has_seed = true;
        }
        double sum_wq = 0.0;
        for (std::size_t k = pos; k < end; ++k) sum_wq += hit_q(k);
        double mu = (sum_wq > 0.0) ? (ws / sum_wq) : static_cast<double>(seed_strip);
        // Refine single-peak center via 4 EM Mathieson steps.
        if (m >= 2U && sum_wq > 0.0) {
          for (int it = 0; it < 4; ++it) {
            double num = 0.0, den = 0.0;
            for (std::size_t k = pos; k < end; ++k) {
              const double s = static_cast<double>(order[k].strip);
              const double p = mathieson_strip_prob(s, mu);
              const double w = hit_q(k) * p;
              num += w * s;
              den += w;
            }
            if (den > 0.0) mu = num / den;
          }
        }

        if ((!require_seed_ || has_seed) && static_cast<float>(q_tot) >= min_cluster_charge_) {
          Cluster1D c;
          c.event_key = order[pos].event_key;
          c.unwrapped_ticks = hits[order[pos].row_idx].unwrapped_ticks;
          c.trigger_id = hits[order[pos].row_idx].trigger_id;
          c.first_hit_idx = rel_first;
          c.hit_count = static_cast<std::uint32_t>(m);
          c.centroid_strip = static_cast<float>(mu);
          c.total_charge_fc = static_cast<float>(q_tot);
          c.total_signal_adc = static_cast<float>(adc_tot);
          c.max_sn = max_sn;
          c.seed_strip = seed_strip;
          c.strip_count = static_cast<std::uint16_t>(
              std::max(1, static_cast<int>(order[end - 1U].strip) -
                              static_cast<int>(order[pos].strip) + 1));
          c.gap_count = static_cast<std::uint16_t>(gaps);
          c.layer = order[pos].layer;
          c.axis = order[pos].axis;
          out.push_back(c);
        } else {
          rel_pool.resize(rel_first);
        }
        pos = end;
        continue;
      }

      // Multi-peak Gatti-Mathieson EM deconvolution across K = peaks.size() components.
      const std::size_t K = peaks.size();
      std::vector<double> mu(K, 0.0);
      std::vector<double> amp(K, 0.0);
      for (std::size_t j = 0U; j < K; ++j) {
        mu[j] = static_cast<double>(order[peaks[j]].strip);
        amp[j] = std::max(1e-6, hit_q(peaks[j]));
      }
      std::vector<double> resp(m * K, 0.0);
      for (int it = 0; it < em_iterations_; ++it) {
        // E-step: r_{i,j} = amp_j * P(s_i | mu_j) / sum_l amp_l * P(s_i | mu_l)
        for (std::size_t i = 0U; i < m; ++i) {
          const double s = static_cast<double>(order[pos + i].strip);
          double denom = 0.0;
          for (std::size_t j = 0U; j < K; ++j) {
            const double p = amp[j] * mathieson_strip_prob(s, mu[j]);
            resp[i * K + j] = p;
            denom += p;
          }
          const double inv = (denom > 0.0) ? (1.0 / denom) : (1.0 / static_cast<double>(K));
          for (std::size_t j = 0U; j < K; ++j) {
            resp[i * K + j] = (denom > 0.0) ? (resp[i * K + j] * inv) : inv;
          }
        }
        // M-step: update component amplitudes & centroids.
        for (std::size_t j = 0U; j < K; ++j) {
          double qj = 0.0, qjs = 0.0;
          for (std::size_t i = 0U; i < m; ++i) {
            const double w = hit_q(pos + i) * resp[i * K + j];
            qj += w;
            qjs += w * static_cast<double>(order[pos + i].strip);
          }
          amp[j] = std::max(1e-6, qj);
          if (qj > 0.0) {
            mu[j] = qjs / qj;
          }
        }
      }

      for (std::size_t j = 0U; j < K; ++j) {
        const std::uint32_t rel_first = static_cast<std::uint32_t>(rel_pool.size());
        double q_fc = 0.0, adc_sum = 0.0;
        float max_sn = 0.0f;
        std::int16_t seed_s = order[peaks[j]].strip;
        bool has_seed = false;
        std::int16_t min_s = 32767, max_s = -32768;
        std::uint32_t n_member = 0U;

        for (std::size_t i = 0U; i < m; ++i) {
          const double r_ij = resp[i * K + j];
          if (r_ij < 0.15) continue;
          const std::uint32_t hidx = order[pos + i].row_idx;
          rel_pool.push_back(hidx);
          ++n_member;
          const auto& h = hits[hidx];
          q_fc += r_ij * static_cast<double>(h.charge_fc);
          adc_sum += r_ij * static_cast<double>(h.signal_adc);
          if (h.sn_ratio * static_cast<float>(r_ij) > max_sn) {
            max_sn = h.sn_ratio * static_cast<float>(r_ij);
            seed_s = h.strip;
          }
          if (h.is_seed && r_ij >= 0.35) has_seed = true;
          min_s = std::min(min_s, h.strip);
          max_s = std::max(max_s, h.strip);
        }
        if (n_member > 0U && (!require_seed_ || has_seed) &&
            static_cast<float>(q_fc) >= min_cluster_charge_) {
          Cluster1D c;
          c.event_key = order[pos].event_key;
          c.unwrapped_ticks = hits[order[peaks[j]].row_idx].unwrapped_ticks;
          c.trigger_id = hits[order[peaks[j]].row_idx].trigger_id;
          c.first_hit_idx = rel_first;
          c.hit_count = n_member;
          c.centroid_strip = static_cast<float>(mu[j]);
          c.total_charge_fc = static_cast<float>(q_fc);
          c.total_signal_adc = static_cast<float>(adc_sum);
          c.max_sn = max_sn;
          c.seed_strip = seed_s;
          c.strip_count = static_cast<std::uint16_t>(
              std::max(1, static_cast<int>(max_s) - static_cast<int>(min_s) + 1));
          c.gap_count = 0U;
          c.layer = order[pos].layer;
          c.axis = order[pos].axis;
          out.push_back(c);
        } else {
          rel_pool.resize(rel_first);
        }
      }
      pos = end;
    }
    return true;
  }

 private:
  SlotId hits_slot_{kInvalidSlotId};
  SlotId out_slot_{kInvalidSlotId};
  int max_gap_{0};
  bool require_seed_{true};
  float min_cluster_charge_{0.0f};
  std::size_t max_plane_hits_{64U};
  int em_iterations_{8};
  double mathieson_k2_{0.88};
  double valley_ratio_{0.65};
};

// 2. BelauEtaCentroidFitter (Belau et al., NIM 214 (1983) 253):
//    Two-strip charge-division eta = Q_R / (Q_L + Q_R) centroiding around the dominant strip pair
//    with smooth S-curve Diffusion erf/erfc correction for narrow 2-3 strip Micromegas clusters.
class BelauEtaCentroidFitter final : public IStage {
 public:
  StageDescriptor Describe() const override {
    return {
        "BelauEtaCentroidFitter",
        NodeKind::kParallelTransform,
        StageConcurrency::kParallel,
        "Plugin two-strip eta charge-division S-curve centroid fitter (Belau et al. 1983)",
        {
            {"hits", "hits.strip", StripHit::kTypeName, false, false},
            {"clusters_in", "clusters.raw", Cluster1D::kTypeName, true, false},
            {"clusters", "clusters", Cluster1D::kTypeName, true, true},
        },
    };
  }

  bool Configure(const StageConfig& cfg,
                 const ConditionsBundle& conds,
                 const BatchSchema& schema,
                 std::string& error_out) override {
    const auto desc = Describe();
    hits_slot_ = ResolveConfiguredSlot(cfg, desc, "hits", schema, false, error_out);
    in_slot_ = ResolveConfiguredSlot(cfg, desc, "clusters_in", schema, true, error_out);
    out_slot_ = ResolveConfiguredSlot(cfg, desc, "clusters", schema, true, error_out);
    geom_ = conds.geometry;
    diffusion_sigma_mm_ =
        std::clamp(cfg.params.GetDouble("diffusion_sigma_mm", 0.42), 0.08, 2.0);
    diffusion_sigma_strips_ =
        std::clamp(cfg.params.GetDouble("diffusion_sigma_strips", 0.28), 0.08, 1.5);
    has_explicit_sigma_strips_ = cfg.params.Has("diffusion_sigma_strips");
    return in_slot_ != kInvalidSlotId && out_slot_ != kInvalidSlotId;
  }

  bool Process(BatchFrame& frame,
               StageExecContext& ctx,
               std::string& /*error_out*/) override {
    const auto& in = frame.ConstColumn<Cluster1D>(in_slot_);
    auto& out = frame.MutableColumn<Cluster1D>(out_slot_);
    out.clear_keep_capacity();
    out.reserve(in.size());
    out.relation_pool() = in.relation_pool();

    const FlatTable<StripHit>* hits =
        (hits_slot_ != kInvalidSlotId && frame.SlotWritten(hits_slot_))
            ? &frame.ConstColumn<StripHit>(hits_slot_)
            : nullptr;
    const auto& rel_pool = in.relation_pool();

    auto make_eta_lut = [](double sigma_s) -> std::array<double, 101> {
      std::array<double, 101> lut{};
      const double inv_sqrt2_sig = 1.0 / (std::sqrt(2.0) * std::clamp(sigma_s, 0.08, 1.5));
      for (std::size_t i = 0U; i <= 100U; ++i) {
        const double u = static_cast<double>(i) * 0.01;
        const double ql =
            0.5 * (std::erf((0.5 - u) * inv_sqrt2_sig) - std::erf((-0.5 - u) * inv_sqrt2_sig));
        const double qr =
            0.5 * (std::erf((1.5 - u) * inv_sqrt2_sig) - std::erf((0.5 - u) * inv_sqrt2_sig));
        lut[i] = (ql + qr > 1e-12) ? (qr / (ql + qr)) : u;
      }
      return lut;
    };
    const auto default_lut = make_eta_lut(diffusion_sigma_strips_);
    std::array<std::array<double, 101>, 16> layer_luts{};
    std::array<bool, 16> layer_lut_valid{};
    if (!has_explicit_sigma_strips_ && geom_) {
      for (const auto& lg : geom_->layers()) {
        if (lg.layer >= 0 && static_cast<std::size_t>(lg.layer) < 16U) {
          const double pitch = (lg.x_plane.width_mm > 0.0) ? lg.x_plane.width_mm : 1.6;
          layer_luts[static_cast<std::size_t>(lg.layer)] =
              make_eta_lut(diffusion_sigma_mm_ / pitch);
          layer_lut_valid[static_cast<std::size_t>(lg.layer)] = true;
        }
      }
    }

    auto invert_eta = [&](std::int8_t layer, double eta) noexcept -> double {
      const auto& eta_lut =
          (layer >= 0 && static_cast<std::size_t>(layer) < 16U &&
           layer_lut_valid[static_cast<std::size_t>(layer)])
              ? layer_luts[static_cast<std::size_t>(layer)]
              : default_lut;
      if (eta <= eta_lut.front()) return 0.0;
      if (eta >= eta_lut.back()) return 1.0;
      const auto it = std::lower_bound(eta_lut.begin(), eta_lut.end(), eta);
      const std::size_t idx =
          static_cast<std::size_t>(std::max<std::ptrdiff_t>(1, std::distance(eta_lut.begin(), it)));
      const double e0 = eta_lut[idx - 1U];
      const double e1 = eta_lut[idx];
      const double t = (e1 > e0 + 1e-12) ? ((eta - e0) / (e1 - e0)) : 0.0;
      return (static_cast<double>(idx - 1U) + std::clamp(t, 0.0, 1.0)) * 0.01;
    };

    for (auto c : in.rows()) {
      if (hits != nullptr && c.hit_count >= 2U &&
          static_cast<std::size_t>(c.first_hit_idx) + c.hit_count <= rel_pool.size()) {
        // Locate peak strip and its stronger immediate neighbor (s_peak - 1 or s_peak + 1).
        double q_peak = -1.0;
        std::int16_t s_peak = c.seed_strip;
        for (std::uint32_t k = 0U; k < c.hit_count; ++k) {
          const std::uint32_t ridx = rel_pool[c.first_hit_idx + k];
          if (ridx >= hits->size()) continue;
          const auto& h = (*hits)[ridx];
          const double q = (h.charge_fc > 0.0f) ? static_cast<double>(h.charge_fc)
                                                : static_cast<double>(std::max(0.0f, h.signal_adc));
          if (q > q_peak) {
            q_peak = q;
            s_peak = h.strip;
          }
        }
        double q_minus = 0.0;
        double q_plus = 0.0;
        for (std::uint32_t k = 0U; k < c.hit_count; ++k) {
          const std::uint32_t ridx = rel_pool[c.first_hit_idx + k];
          if (ridx >= hits->size()) continue;
          const auto& h = (*hits)[ridx];
          const double q = (h.charge_fc > 0.0f) ? static_cast<double>(h.charge_fc)
                                                : static_cast<double>(std::max(0.0f, h.signal_adc));
          if (h.strip == s_peak - 1) q_minus = q;
          if (h.strip == s_peak + 1) q_plus = q;
        }
        if (q_peak > 0.0 && (q_minus > 0.0 || q_plus > 0.0)) {
          if (q_plus >= q_minus) {
            const double eta = q_plus / (q_peak + q_plus);
            c.centroid_strip =
                static_cast<float>(static_cast<double>(s_peak) + invert_eta(c.layer, eta));
          } else {
            const double eta = q_peak / (q_minus + q_peak);
            c.centroid_strip =
                static_cast<float>(static_cast<double>(s_peak - 1) + invert_eta(c.layer, eta));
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
      c.pos_sigma_mm =
          static_cast<float>(ComputeContinuousSigmaMm(pitch_mm, c.strip_count, c.max_sn));
      out.push_back(c);
      if (ctx.metrics != nullptr && ctx.metrics->mode() == MetricsMode::kPhysicsHist) {
        ctx.metrics->ObservePhysics("cluster_strip_count", static_cast<double>(c.strip_count), 0.0,
                                    32.0, 32U);
      }
    }
    return true;
  }

 private:
  SlotId hits_slot_{kInvalidSlotId};
  SlotId in_slot_{kInvalidSlotId};
  SlotId out_slot_{kInvalidSlotId};
  std::shared_ptr<const muon::conditions::DetectorGeometry> geom_{};
  double diffusion_sigma_mm_{0.42};
  double diffusion_sigma_strips_{0.28};
  bool has_explicit_sigma_strips_{false};
};

// 3. GaussianParabolaCentroidFitter:
//    Three-strip logarithmic Gaussian peak parabola interpolation around the seed strip
//    (falls back smoothly to 2-strip log/COG on 2-strip clusters).
class GaussianParabolaCentroidFitter final : public IStage {
 public:
  StageDescriptor Describe() const override {
    return {
        "GaussianParabolaCentroidFitter",
        NodeKind::kParallelTransform,
        StageConcurrency::kParallel,
        "Plugin 3-strip logarithmic Gaussian parabola peak centroid fitter",
        {
            {"hits", "hits.strip", StripHit::kTypeName, false, false},
            {"clusters_in", "clusters.raw", Cluster1D::kTypeName, true, false},
            {"clusters", "clusters", Cluster1D::kTypeName, true, true},
        },
    };
  }

  bool Configure(const StageConfig& cfg,
                 const ConditionsBundle& conds,
                 const BatchSchema& schema,
                 std::string& error_out) override {
    const auto desc = Describe();
    hits_slot_ = ResolveConfiguredSlot(cfg, desc, "hits", schema, false, error_out);
    in_slot_ = ResolveConfiguredSlot(cfg, desc, "clusters_in", schema, true, error_out);
    out_slot_ = ResolveConfiguredSlot(cfg, desc, "clusters", schema, true, error_out);
    geom_ = conds.geometry;
    return in_slot_ != kInvalidSlotId && out_slot_ != kInvalidSlotId;
  }

  bool Process(BatchFrame& frame,
               StageExecContext& /*ctx*/,
               std::string& /*error_out*/) override {
    const auto& in = frame.ConstColumn<Cluster1D>(in_slot_);
    auto& out = frame.MutableColumn<Cluster1D>(out_slot_);
    out.clear_keep_capacity();
    out.reserve(in.size());
    out.relation_pool() = in.relation_pool();

    const FlatTable<StripHit>* hits =
        (hits_slot_ != kInvalidSlotId && frame.SlotWritten(hits_slot_))
            ? &frame.ConstColumn<StripHit>(hits_slot_)
            : nullptr;
    const auto& rel_pool = in.relation_pool();

    for (auto c : in.rows()) {
      if (hits != nullptr && c.hit_count >= 2U &&
          static_cast<std::size_t>(c.first_hit_idx) + c.hit_count <= rel_pool.size()) {
        double q0 = -1.0;
        std::int16_t s0 = c.seed_strip;
        for (std::uint32_t k = 0U; k < c.hit_count; ++k) {
          const std::uint32_t ridx = rel_pool[c.first_hit_idx + k];
          if (ridx >= hits->size()) continue;
          const auto& h = (*hits)[ridx];
          const double q = (h.charge_fc > 0.0f) ? static_cast<double>(h.charge_fc)
                                                : static_cast<double>(std::max(0.0f, h.signal_adc));
          if (q > q0) {
            q0 = q;
            s0 = h.strip;
          }
        }
        double qm = 0.0, qp = 0.0;
        for (std::uint32_t k = 0U; k < c.hit_count; ++k) {
          const std::uint32_t ridx = rel_pool[c.first_hit_idx + k];
          if (ridx >= hits->size()) continue;
          const auto& h = (*hits)[ridx];
          const double q = (h.charge_fc > 0.0f) ? static_cast<double>(h.charge_fc)
                                                : static_cast<double>(std::max(0.0f, h.signal_adc));
          if (h.strip == s0 - 1) qm = q;
          if (h.strip == s0 + 1) qp = q;
        }
        if (q0 > 0.0 && qm > 0.0 && qp > 0.0 && q0 >= qm && q0 >= qp) {
          const double l0 = std::log(q0);
          const double lm = std::log(qm);
          const double lp = std::log(qp);
          const double denom = 2.0 * l0 - lm - lp;
          if (denom > 1e-6) {
            const double delta = std::clamp(0.5 * (lp - lm) / denom, -0.75, 0.75);
            c.centroid_strip = static_cast<float>(static_cast<double>(s0) + delta);
          }
        } else if (q0 > 0.0 && (qm > 0.0 || qp > 0.0)) {
          if (qp >= qm) {
            c.centroid_strip =
                static_cast<float>(static_cast<double>(s0) + qp / (q0 + qp));
          } else {
            c.centroid_strip =
                static_cast<float>(static_cast<double>(s0) - qm / (q0 + qm));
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
      c.pos_sigma_mm =
          static_cast<float>(ComputeContinuousSigmaMm(pitch_mm, c.strip_count, c.max_sn));
      out.push_back(c);
    }
    return true;
  }

 private:
  SlotId hits_slot_{kInvalidSlotId};
  SlotId in_slot_{kInvalidSlotId};
  SlotId out_slot_{kInvalidSlotId};
  std::shared_ptr<const muon::conditions::DetectorGeometry> geom_{};
};

void RegisterPlugin(StageRegistry& registry) {
  registry.RegisterType<MathiesonPeakClusterFinder>();
  registry.RegisterType<BelauEtaCentroidFitter>();
  registry.RegisterType<GaussianParabolaCentroidFitter>();
}

}  // namespace
}  // namespace muon::plugin::clustering

MUON_DEFINE_PLUGIN_REGISTRAR(muon::plugin::clustering::RegisterPlugin)
