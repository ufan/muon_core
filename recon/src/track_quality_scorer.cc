#include "muon/recon/track_quality_scorer.hh"

#include <algorithm>
#include <cmath>
#include <limits>
#include <mutex>
#include <unordered_map>

#include "muon/edm/ids.hh"
#include "muon/pipeline/stage_registry.hh"

namespace muon::recon {

using namespace muon::edm;

namespace {

double ExpectedNormalIncidenceStrips(double pitch_mm, double drift_gap_mm) noexcept {
  const double sigma_diff = 0.42 * std::sqrt(std::max(1.0, drift_gap_mm) / 5.0);
  const double rho = sigma_diff / std::max(0.05, pitch_mm);
  // At 1.6 mm pitch (rho = 0.2625), n0 = 1.0 (matches trained baseline directly).
  return std::max(1.0, 1.0 + 1.5 * std::max(0.0, rho - 0.30));
}

// Tier-1 Baseline: Standard, predictable, explainable analytical physics & chi2 gate.
class AnalyticBaselineScorer final : public ITrackQualityScorer {
 public:
  [[nodiscard]] std::string_view Name() const noexcept override { return "analytic_baseline"; }
  [[nodiscard]] std::string_view Tier() const noexcept override { return "baseline"; }
  [[nodiscard]] double DefaultThreshold() const noexcept override { return 0.0; }

  [[nodiscard]] TrackQualityDecision Evaluate(
      const TrackQualityFeatures& f,
      double /*threshold_override*/) const noexcept override {
    if (f.is_full_plane) {
      const double chi2_max = CalibratedChi2UpperBound(f.ndf, 1e-3);
      if (f.ndf > 0U && f.chi2 > chi2_max) {
        return {false, 0.0, "FULL_PLANE_CHI2_TAIL"};
      }
      // Reject pure double-pedestal-noise 2D pairs when calibrated charge is present.
      if (f.has_planar_charge_info && f.n_double_noise_2d > 0U) {
        return {false, 0.0, "FULL_PLANE_DOUBLE_NOISE_PAIR"};
      }
      return {true, 1.0, "PASS_FULL_PLANE"};
    }

    // Single-missing-plane rescue track (e.g. 5-of-6 on 3-layer telescope):
    if (f.min_inward_margin_mm < 0.0) {
      return {false, 0.0, "MISSING_PLANE_OUTSIDE_FIDUCIAL"};
    }
    const double chi2_max = CalibratedChi2UpperBound(f.ndf, 1e-2);
    if (f.ndf > 0U && f.chi2 > chi2_max) {
      return {false, 0.0, "MISSING_PLANE_CHI2_TAIL"};
    }
    if (!f.has_planar_charge_info || !f.has_1d_rescue) {
      return {true, 1.0, "PASS_GEOMETRIC_ONLY"};
    }
    // 1. Coherent ASIC burst / noisy-plane veto.
    if (f.plane_mult_1d > 6U || f.ns1 > std::max(8.0, 4.0 * f.ns1_expected)) {
      return {false, 0.0, "MISSING_PLANE_COHERENT_BURST"};
    }
    // 2. 2D anchor gas-avalanche integrity (prevents HV-off noise-noise 2D anchors).
    if (f.qa_sum_min_mpv_norm < 0.80 || f.qa_min_mpv_norm < 0.28 || f.max_asym > 0.78) {
      return {false, 0.0, "MISSING_PLANE_WEAK_2D_ANCHOR"};
    }
    // 3. 1D rescue avalanche ionization gate (multi-strip charge sharing or high-S/N single strip).
    const bool multi_strip_ok =
        (f.ns1 >= 2.0 && f.q1_mpv_norm >= 0.48 && (f.sn1 <= 0.0 || f.sn1 >= 4.8));
    const bool single_strip_ok =
        (f.q1_mpv_norm >= 0.70 && (f.sn1 <= 0.0 || f.sn1 >= 6.8));
    if (!multi_strip_ok && !single_strip_ok) {
      return {false, 0.0, "MISSING_PLANE_WEAK_1D_AVALANCHE"};
    }
    // 4. Cross-layer Landau consistency.
    if (f.q1_to_anchor_ratio < 0.22) {
      return {false, 0.0, "MISSING_PLANE_LANDAU_RATIO_LOW"};
    }
    return {true, 1.0, "PASS_ANALYTIC_BASELINE"};
  }
};

class BoxCutScorer final : public ITrackQualityScorer {
 public:
  [[nodiscard]] std::string_view Name() const noexcept override { return "box_cut"; }
  [[nodiscard]] std::string_view Tier() const noexcept override { return "baseline"; }
  [[nodiscard]] double DefaultThreshold() const noexcept override { return 0.0; }

  [[nodiscard]] TrackQualityDecision Evaluate(
      const TrackQualityFeatures& f,
      double thr) const noexcept override {
    AnalyticBaselineScorer base;
    return base.Evaluate(f, thr);
  }
};

class OffScorer final : public ITrackQualityScorer {
 public:
  [[nodiscard]] std::string_view Name() const noexcept override { return "off"; }
  [[nodiscard]] std::string_view Tier() const noexcept override { return "baseline"; }
  [[nodiscard]] double DefaultThreshold() const noexcept override { return 0.0; }

  [[nodiscard]] TrackQualityDecision Evaluate(
      const TrackQualityFeatures& /*f*/,
      double /*thr*/) const noexcept override {
    return {true, 1.0, "SCORER_OFF"};
  }
};

struct ScorerRegistryState {
  std::mutex mu{};
  std::unordered_map<std::string, TrackQualityScorerRegistry::FactoryFn> factories{};
};

ScorerRegistryState& RegistryState() {
  static ScorerRegistryState st;
  return st;
}

}  // namespace

double CalibratedChi2UpperBound(std::uint32_t ndf, double p_min) noexcept {
  if (ndf == 0U) return 1e9;
  // Exact chi2 upper quantiles for common telescope degrees of freedom (ndf = 1..6),
  // Wilson-Hilferty approximation for ndf > 6.
  if (p_min <= 2e-3) {
    // p = 1e-3
    static constexpr std::array<double, 7> kQ1e3{0.0, 10.83, 13.82, 16.27, 18.47, 20.52, 22.46};
    if (ndf < kQ1e3.size()) return kQ1e3[ndf];
    const double k = static_cast<double>(ndf);
    const double z = 3.09023;
    const double c = 1.0 - 2.0 / (9.0 * k) + z * std::sqrt(2.0 / (9.0 * k));
    return k * c * c * c;
  }
  // p = 1e-2
  static constexpr std::array<double, 7> kQ1e2{0.0, 6.63, 9.21, 11.34, 13.28, 15.09, 16.81};
  if (ndf < kQ1e2.size()) return kQ1e2[ndf];
  const double k = static_cast<double>(ndf);
  const double z = 2.32635;
  const double c = 1.0 - 2.0 / (9.0 * k) + z * std::sqrt(2.0 / (9.0 * k));
  return k * c * c * c;
}

TrackQualityFeatures ExtractTrackQualityFeatures(
    const Track& track,
    const SpacePoint* const* pts,
    std::size_t n_pts,
    const muon::conditions::DetectorGeometry* geom) noexcept {
  TrackQualityFeatures f{};
  f.is_full_plane = (track.quality_flags == 0U);
  f.chi2 = std::max(0.0, track.chi2);
  f.ndf = track.ndf;

  const double sec_theta = std::sqrt(1.0 + track.kx * track.kx + track.ky * track.ky);
  double min_margin = 1e6;
  double qa_min_corr_fc = 1e9;
  double qa_max_corr_fc = 0.0;
  double qa_min_mpv_norm = 1e9;
  double qa_sum_min_mpv_norm = 1e9;
  double qa_mean_min_mpv_norm = 1e9;
  double max_asym = 0.0;
  double ns2d_norm_sum = 0.0;
  std::size_t n_2d_planar = 0U;

  double q1_corr_fc = 0.0;
  double k_proj_1d = 0.0;
  double pitch_1d = 1.6;
  double gap_1d = 5.0;

  for (std::size_t i = 0U; i < n_pts; ++i) {
    const SpacePoint* p = pts[i];
    if (p == nullptr) continue;
    const bool is_planar =
        (p->subdet_kind == static_cast<std::uint8_t>(SubdetKind::kPlanarStrip));
    if (!is_planar) continue;

    double q_mpv = 45.0;
    double pitch = 1.6;
    double gap = 5.0;
    if (geom != nullptr) {
      if (const auto* lg = geom->Layer(p->layer)) {
        if (lg->mpv_charge_fc > 0.0) q_mpv = lg->mpv_charge_fc;
        if (lg->x_plane.width_mm > 0.0) pitch = lg->x_plane.width_mm;
        if (lg->drift_gap_mm > 0.0) gap = lg->drift_gap_mm;
      }
      const double px = track.x0_mm + track.kx * p->z_mm;
      const double py = track.y0_mm + track.ky * p->z_mm;
      double lx = px, ly = py;
      geom->GlobalToLocalMm(p->layer, px, py, lx, ly);
      min_margin = std::min(min_margin, geom->InwardMarginToFiducialBoxMm(p->layer, lx, ly));
    }

    const bool is_1d =
        (p->quality_flags & (kSpacePointSingleAxisX | kSpacePointSingleAxisY |
                             kSpacePoint1DProjected)) != 0U;
    if (is_1d && (p->quality_flags & kSpacePointSingleAxisY) != 0U && geom != nullptr) {
      if (const auto* lg = geom->Layer(p->layer)) {
        if (lg->y_plane.width_mm > 0.0) pitch = lg->y_plane.width_mm;
      }
    }
    const double n0_exp = ExpectedNormalIncidenceStrips(pitch, gap);

    if (is_1d) {
      const bool is_x = (p->quality_flags & kSpacePointSingleAxisY) == 0U;
      const double q = static_cast<double>(is_x ? p->x_charge_fc : p->y_charge_fc);
      const double sn = static_cast<double>(is_x ? p->x_max_sn : p->y_max_sn);
      const double ns = static_cast<double>(is_x ? p->x_cluster_size : p->y_cluster_size);
      if (q > 0.0) f.has_planar_charge_info = true;
      f.has_1d_rescue = true;
      f.q1_fc = q;
      f.q1_mpv_norm = q / q_mpv;
      f.sn1 = sn;
      f.ns1 = ns;
      f.ns1_expected = n0_exp;
      f.plane_mult_1d = std::max<std::uint32_t>(1U, p->plane_cluster_mult);
      q1_corr_fc = (std::max(0.1, q) / sec_theta) * (45.0 / q_mpv);
      const double ca = std::cos(static_cast<double>(p->meas_angle_rad));
      const double sa = std::sin(static_cast<double>(p->meas_angle_rad));
      k_proj_1d = std::fabs(ca * track.kx + sa * track.ky);
      pitch_1d = pitch;
      gap_1d = gap;
    } else {
      const double qx = static_cast<double>(p->x_charge_fc);
      const double qy = static_cast<double>(p->y_charge_fc);
      const double qsum = qx + qy;
      if (qsum > 0.0) f.has_planar_charge_info = true;
      const double qmin = std::min(qx, qy);
      const double asym = (qsum > 1e-6) ? (std::fabs(qx - qy) / qsum) : 0.0;
      max_asym = std::max(max_asym, asym);

      const double qmin_norm = qmin / q_mpv;
      const double qsum_norm = qsum / q_mpv;
      const double qmean_norm = (0.5 * qsum) / q_mpv;
      qa_min_mpv_norm = std::min(qa_min_mpv_norm, qmin_norm);
      qa_sum_min_mpv_norm = std::min(qa_sum_min_mpv_norm, qsum_norm);
      qa_mean_min_mpv_norm = std::min(qa_mean_min_mpv_norm, qmean_norm);

      const double q_anchor_corr = (std::max(0.5, 0.5 * qsum) / sec_theta) * (45.0 / q_mpv);
      qa_min_corr_fc = std::min(qa_min_corr_fc, q_anchor_corr);
      qa_max_corr_fc = std::max(qa_max_corr_fc, q_anchor_corr);

      const std::uint32_t ns_sum =
          static_cast<std::uint32_t>(p->x_cluster_size) + static_cast<std::uint32_t>(p->y_cluster_size);
      ns2d_norm_sum += static_cast<double>(ns_sum) / n0_exp;
      ++n_2d_planar;

      const double max_sn_2d =
          static_cast<double>(std::max(p->x_max_sn, p->y_max_sn));
      if (qsum > 0.0 && qsum_norm < 0.35 && ns_sum <= 2U &&
          (max_sn_2d <= 0.0 || max_sn_2d < 4.5)) {
        ++f.n_double_noise_2d;
      }
    }
  }

  f.min_inward_margin_mm = (min_margin < 1e5) ? min_margin : 100.0;
  f.qa_min_mpv_norm = (n_2d_planar > 0U && qa_min_mpv_norm < 1e8) ? qa_min_mpv_norm : 1.0;
  f.qa_sum_min_mpv_norm =
      (n_2d_planar > 0U && qa_sum_min_mpv_norm < 1e8) ? qa_sum_min_mpv_norm : 2.0;
  f.max_asym = max_asym;
  f.q1_to_anchor_ratio =
      (f.has_1d_rescue && n_2d_planar > 0U && qa_mean_min_mpv_norm > 1e-6)
          ? (f.q1_mpv_norm / qa_mean_min_mpv_norm)
          : 1.0;

  // Populate exact 10D variant-normalized MVA feature vector:
  const double qa_min_c = (n_2d_planar > 0U && qa_min_corr_fc < 1e8) ? qa_min_corr_fc : 45.0;
  const double qa_max_c = (n_2d_planar > 0U && qa_max_corr_fc > 0.0) ? qa_max_corr_fc : qa_min_c;
  const double chi2_ndf = f.chi2 / static_cast<double>(std::max<std::uint32_t>(1U, f.ndf));
  // Normalize 2D anchor strip sum to 2-anchor equivalent so 3-layer & 4-layer stacks share scale.
  const double ns2d_equiv =
      (n_2d_planar > 0U) ? (ns2d_norm_sum * (2.0 / static_cast<double>(n_2d_planar))) : 4.0;
  const double slope_strips = (gap_1d / (pitch_1d * f.ns1_expected)) * 0.576 * k_proj_1d;

  f.mva_features[0] = static_cast<float>(std::log(std::max(0.01, q1_corr_fc) / std::max(0.5, qa_min_c)));
  f.mva_features[1] = static_cast<float>(std::log(std::max(1.0, f.sn1)));
  f.mva_features[2] = static_cast<float>((f.ns1 / f.ns1_expected) - (1.0 + slope_strips));
  f.mva_features[3] = static_cast<float>(std::log(std::max(1.0, static_cast<double>(f.plane_mult_1d))));
  f.mva_features[4] = static_cast<float>(std::log(std::max(0.5, qa_min_c)));
  f.mva_features[5] = static_cast<float>(std::log(std::max(1.0, qa_max_c / std::max(0.5, qa_min_c))));
  f.mva_features[6] = static_cast<float>(max_asym);
  f.mva_features[7] = static_cast<float>(ns2d_equiv / sec_theta);
  f.mva_features[8] = static_cast<float>(std::log1p(std::max(0.0, chi2_ndf)));
  f.mva_features[9] = static_cast<float>(std::max(0.0, 7.6 - f.min_inward_margin_mm));
  return f;
}

TrackQualityScorerRegistry::TrackQualityScorerRegistry() {
  Register("analytic_baseline", []() { return std::make_unique<AnalyticBaselineScorer>(); });
  Register("box_cut", []() { return std::make_unique<BoxCutScorer>(); });
  Register("off", []() { return std::make_unique<OffScorer>(); });
}

TrackQualityScorerRegistry& TrackQualityScorerRegistry::Instance() {
  static TrackQualityScorerRegistry inst;
  return inst;
}

void TrackQualityScorerRegistry::Register(std::string name, FactoryFn factory) {
  auto& st = RegistryState();
  std::lock_guard<std::mutex> lk(st.mu);
  st.factories[std::move(name)] = std::move(factory);
}

std::unique_ptr<ITrackQualityScorer> TrackQualityScorerRegistry::Create(
    std::string_view name) const {
  auto& st = RegistryState();
  {
    std::lock_guard<std::mutex> lk(st.mu);
    const auto it = st.factories.find(std::string(name));
    if (it != st.factories.end()) {
      return it->second();
    }
  }
  if (name == "gbdt_phys" || name == "mlp_phys" || name == "svd_qda") {
    for (const char* cand : {"libmuon_mva_recon_plugin.so",
                             "plugins/mva_recon/libmuon_mva_recon_plugin.so",
                             "../plugins/mva_recon/libmuon_mva_recon_plugin.so"}) {
      std::string perr;
      if (muon::pipeline::StageRegistry::Instance().LoadPlugin(cand, perr)) {
        break;
      }
    }
    std::lock_guard<std::mutex> lk(st.mu);
    const auto it = st.factories.find(std::string(name));
    if (it != st.factories.end()) {
      return it->second();
    }
  }
  return nullptr;
}

std::vector<std::string> TrackQualityScorerRegistry::ListNames() const {
  auto& st = RegistryState();
  std::lock_guard<std::mutex> lk(st.mu);
  std::vector<std::string> out;
  out.reserve(st.factories.size());
  for (const auto& kv : st.factories) {
    out.push_back(kv.first);
  }
  std::sort(out.begin(), out.end());
  return out;
}

}  // namespace muon::recon
