#include "muon/recon/track_quality_scorer.hh"
#include "muon/recon/track_fit_math.hh"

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
    const muon::conditions::v3::PlanarEffectiveGeometry* geom) noexcept {
  TrackQualityFeatures f{};
  f.is_full_plane = IsTrackFullPlane(track.quality_flags);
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
      if (const auto* ch = geom->FindChamber(p->layer)) {
        if (const auto* vx = ch->FindView("X"); vx != nullptr && vx->pitch_mm > 0.0) {
          pitch = vx->pitch_mm;
        }
        if (ch->drift_gap_mm > 0.0) {
          gap = ch->drift_gap_mm;
        }
        const double px = track.x0_mm + track.kx * p->z_mm;
        const double py = track.y0_mm + track.ky * p->z_mm;
        double lx = px, ly = py;
        ChamberGlobalToLocalMm(*ch, px, py, lx, ly);
        min_margin = std::min(min_margin, ch->apertures.fiducial.InwardMarginMm(lx, ly));
      }
    }

    const bool is_1d =
        (p->quality_flags & (kSpacePointSingleAxisX | kSpacePointSingleAxisY |
                             kSpacePoint1DProjected)) != 0U;
    if (is_1d && (p->quality_flags & kSpacePointSingleAxisY) != 0U && geom != nullptr) {
      if (const auto* ch = geom->FindChamber(p->layer)) {
        if (const auto* vy = ch->FindView("Y"); vy != nullptr && vy->pitch_mm > 0.0) {
          pitch = vy->pitch_mm;
        }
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
      if (qsum > 0.0 && qsum_norm < 0.22 && ns_sum <= 2U &&
          (max_sn_2d <= 0.0 || max_sn_2d < 3.8)) {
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
  if (name == "gbdt_phys" || name == "mlp_phys" || name == "svd_qda" ||
      name == "gbdt_phys_guarded" || name == "mlp_phys_guarded" || name == "svd_qda_guarded" ||
      name == "guarded_mva" || name == "dual_working_points" || name == "dual") {
    for (const char* cand : {"libmuon_mva_recon_plugin.so",
                             "plugins/mva_recon/libmuon_mva_recon_plugin.so",
                             "../plugins/mva_recon/libmuon_mva_recon_plugin.so"}) {
      std::string perr;
      if (muon::pipeline::StageRegistry::Instance().LoadPlugin(cand, perr)) {
        break;
      }
    }
    if (name == "gbdt_phys_guarded" || name == "guarded_mva" ||
        name == "mlp_phys_guarded" || name == "svd_qda_guarded") {
      std::string base_name = "gbdt_phys";
      if (name == "mlp_phys_guarded") base_name = "mlp_phys";
      if (name == "svd_qda_guarded") base_name = "svd_qda";
      std::unique_ptr<ITrackQualityScorer> mva;
      {
        std::lock_guard<std::mutex> lk(st.mu);
        const auto it = st.factories.find(base_name);
        if (it != st.factories.end()) mva = it->second();
      }
      if (!mva) return nullptr;
      class GuardedFeatureScorer final : public ITrackQualityScorer {
       public:
        GuardedFeatureScorer(std::string nm, std::unique_ptr<ITrackQualityScorer> inner)
            : name_(std::move(nm)), mva_(std::move(inner)) {}
        [[nodiscard]] std::string_view Name() const noexcept override { return name_; }
        [[nodiscard]] std::string_view Tier() const noexcept override { return "guarded_mva"; }
        [[nodiscard]] double DefaultThreshold() const noexcept override {
          return mva_->DefaultThreshold();
        }
        [[nodiscard]] TrackQualityDecision Evaluate(
            const TrackQualityFeatures& f,
            double thr) const noexcept override {
          AnalyticBaselineScorer base;
          const auto t1 = base.Evaluate(f, 0.0);
          if (t1.accepted) return t1;
          if (!f.is_full_plane && f.plane_mult_1d > 6U) {
            return {false, -10.0, "GUARD_HIGH_1D_PLANE_OCCUPANCY"};
          }
          return mva_->Evaluate(f, thr);
        }

       private:
        std::string name_;
        std::unique_ptr<ITrackQualityScorer> mva_;
      };
      return std::make_unique<GuardedFeatureScorer>(std::string(name), std::move(mva));
    }
    if (name == "dual_working_points" || name == "dual") {
      std::unique_ptr<ITrackQualityScorer> mva;
      {
        std::lock_guard<std::mutex> lk(st.mu);
        const auto it = st.factories.find("gbdt_phys");
        if (it != st.factories.end()) mva = it->second();
      }
      if (!mva) return nullptr;
      class DualUnionScorer final : public ITrackQualityScorer {
       public:
        DualUnionScorer(std::string nm, std::unique_ptr<ITrackQualityScorer> inner)
            : name_(std::move(nm)), mva_(std::move(inner)) {}
        [[nodiscard]] std::string_view Name() const noexcept override { return name_; }
        [[nodiscard]] std::string_view Tier() const noexcept override {
          return "dual_working_points";
        }
        [[nodiscard]] double DefaultThreshold() const noexcept override {
          return mva_->DefaultThreshold();
        }
        [[nodiscard]] TrackQualityDecision Evaluate(
            const TrackQualityFeatures& f,
            double thr) const noexcept override {
          AnalyticBaselineScorer base;
          const auto t1 = base.Evaluate(f, 0.0);
          const auto t2 = mva_->Evaluate(f, thr);
          if (t1.accepted) return t1;
          return t2;
        }

       private:
        std::string name_;
        std::unique_ptr<ITrackQualityScorer> mva_;
      };
      return std::make_unique<DualUnionScorer>(std::string(name), std::move(mva));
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
  out.reserve(st.factories.size() + 3U);
  for (const auto& kv : st.factories) {
    out.push_back(kv.first);
  }
  out.emplace_back("dual_working_points");
  out.emplace_back("gbdt_phys_guarded");
  std::sort(out.begin(), out.end());
  out.erase(std::unique(out.begin(), out.end()), out.end());
  return out;
}

bool TrackWorkingPointEvaluator::Configure(const TrackWorkingPointConfig& cfg,
                                           std::string& error_out) {
  cfg_ = cfg;
  ResetGuardState();
  tier1_scorer_.reset();
  mva_scorer_.reset();
  single_is_off_ = false;
  single_is_mva_ = false;

  const std::string& p = cfg_.policy_or_scorer;
  if (p == "dual_working_points" || p == "dual") {
    policy_ = TrackWorkingPointPolicy::kDualWorkingPoints;
    tier1_scorer_ = TrackQualityScorerRegistry::Instance().Create("analytic_baseline");
    const std::string mva_name = cfg_.mva_scorer.empty() ? std::string("gbdt_phys") : cfg_.mva_scorer;
    mva_scorer_ = TrackQualityScorerRegistry::Instance().Create(mva_name);
    if (!tier1_scorer_ || !mva_scorer_) {
      error_out = "unknown MVA scorer '" + mva_name +
                  "' for dual_working_points (requires libmuon_mva_recon_plugin.so)";
      return false;
    }
    return true;
  }

  if (p == "gbdt_phys_guarded" || p == "mlp_phys_guarded" || p == "svd_qda_guarded" ||
      p == "guarded_mva") {
    policy_ = TrackWorkingPointPolicy::kGuardedMva;
    tier1_scorer_ = TrackQualityScorerRegistry::Instance().Create("analytic_baseline");
    std::string mva_name = cfg_.mva_scorer.empty() ? std::string("gbdt_phys") : cfg_.mva_scorer;
    if (p == "gbdt_phys_guarded") mva_name = "gbdt_phys";
    if (p == "mlp_phys_guarded") mva_name = "mlp_phys";
    if (p == "svd_qda_guarded") mva_name = "svd_qda";
    mva_scorer_ = TrackQualityScorerRegistry::Instance().Create(mva_name);
    if (!tier1_scorer_ || !mva_scorer_) {
      error_out = "unknown MVA scorer '" + mva_name +
                  "' for guarded MVA policy '" + p + "'";
      return false;
    }
    return true;
  }

  policy_ = TrackWorkingPointPolicy::kSingleScorer;
  if (p == "off") {
    single_is_off_ = true;
    tier1_scorer_ = TrackQualityScorerRegistry::Instance().Create("off");
    return tier1_scorer_ != nullptr;
  }
  if (p == "analytic_baseline" || p == "box_cut") {
    tier1_scorer_ = TrackQualityScorerRegistry::Instance().Create(p);
    if (!tier1_scorer_) {
      error_out = "unknown Tier-1 quality_scorer '" + p + "'";
      return false;
    }
    return true;
  }

  // Standalone MVA or custom registered plugin scorer: also instantiate AnalyticBaselineScorer so
  // working-point bitmasks (`kTrackPassTier1Tight` vs `kTrackPassTier2Mva`) stay self-describing.
  tier1_scorer_ = TrackQualityScorerRegistry::Instance().Create("analytic_baseline");
  mva_scorer_ = TrackQualityScorerRegistry::Instance().Create(p);
  if (!mva_scorer_) {
    error_out = "unknown quality_scorer '" + p +
                "' (load libmuon_mva_recon_plugin.so for gbdt_phys/mlp_phys/svd_qda)";
    return false;
  }
  single_is_mva_ = true;
  return true;
}

bool TrackWorkingPointEvaluator::ConfigureFromStage(
    const muon::pipeline::StageConfig& cfg,
    const muon::pipeline::ConditionsBundle& conds,
    std::string& error_out) {
  TrackWorkingPointConfig wcfg{};
  std::string default_scorer =
      (conds.tuning.scorer_mode.empty() || conds.tuning.scorer_mode == "two_tier")
          ? std::string("analytic_baseline")
          : conds.tuning.scorer_mode;
  if (cfg.params.Has("tier2_policy")) {
    default_scorer = cfg.params.GetString("tier2_policy", default_scorer);
  }
  wcfg.policy_or_scorer = cfg.params.GetString("quality_scorer", default_scorer);
  wcfg.mva_scorer = cfg.params.GetString("mva_scorer", "gbdt_phys");
  wcfg.scorer_threshold = std::numeric_limits<double>::quiet_NaN();
  if (cfg.params.Has("quality_scorer_threshold")) {
    wcfg.scorer_threshold = cfg.params.GetDouble("quality_scorer_threshold", 0.0);
  } else if (wcfg.policy_or_scorer != "two_tier" && wcfg.policy_or_scorer != "analytic_baseline" &&
             wcfg.policy_or_scorer != "dual_working_points" && wcfg.policy_or_scorer != "dual" &&
             std::isfinite(conds.tuning.scorer_threshold) &&
             conds.tuning.scorer_threshold != 0.5) {
    wcfg.scorer_threshold = conds.tuning.scorer_threshold;
  }
  wcfg.guard_max_1d_plane_mult = static_cast<std::uint32_t>(
      std::max<std::int64_t>(1, cfg.params.GetInt("guard_max_1d_plane_mult", 6)));
  wcfg.guard_max_event_plane_mult = static_cast<std::uint32_t>(
      std::max<std::int64_t>(1, cfg.params.GetInt("guard_max_event_plane_mult", 16)));
  wcfg.guard_max_2d_anchors_per_layer = static_cast<std::size_t>(
      std::max<std::int64_t>(2, cfg.params.GetInt("guard_max_2d_anchors_per_layer", 16)));
  wcfg.guard_min_six_plane_fraction =
      cfg.params.GetDouble("guard_min_six_plane_fraction", 0.75);
  wcfg.guard_recover_six_plane_fraction = std::max(
      wcfg.guard_min_six_plane_fraction,
      cfg.params.GetDouble("guard_recover_six_plane_fraction", 0.78));
  wcfg.guard_window_tracks = static_cast<std::size_t>(
      std::max<std::int64_t>(16, cfg.params.GetInt("guard_window_tracks", 128)));
  wcfg.guard_min_window_tracks = static_cast<std::size_t>(
      std::max<std::int64_t>(6, cfg.params.GetInt("guard_min_window_tracks", 20)));
  return Configure(wcfg, error_out);
}

TrackWorkingPointDecision TrackWorkingPointEvaluator::EvaluateCandidate(
    const Track& track,
    const SpacePoint* const* pts,
    std::size_t n_pts,
    const muon::conditions::v3::PlanarEffectiveGeometry* geom,
    const EventOccupancyContext& ev_occ) const noexcept {
  TrackWorkingPointDecision out{};
  out.base_quality_flags = static_cast<std::uint8_t>(track.quality_flags & kTrackMissingPlane);

  if (single_is_off_) {
    out.candidate_accepted = true;
    out.passes_tier1 = true;
    out.passes_tier2 = true;
    out.passes_event_occupancy = true;
    out.score = 1.0;
    out.reason = "SCORER_OFF";
    return out;
  }

  const TrackQualityFeatures feat = ExtractTrackQualityFeatures(track, pts, n_pts, geom);

  // Gate A: Per-event combinatorial occupancy guard (full-plane 6-of-6 tracks always pass;
  // single-missing-plane 5-of-6 rescue candidates require bounded 1D plane and event occupancy).
  const std::size_t max_2d_anchors =
      cfg_.guard_max_2d_anchors_per_layer * std::max<std::size_t>(2U, ev_occ.min_layers);
  out.passes_event_occupancy =
      feat.is_full_plane ||
      (feat.plane_mult_1d <= cfg_.guard_max_1d_plane_mult &&
       ev_occ.max_plane_mult <= cfg_.guard_max_event_plane_mult &&
       ev_occ.n_2d_anchors <= max_2d_anchors);

  const TrackQualityDecision d1 =
      tier1_scorer_ ? tier1_scorer_->Evaluate(feat, 0.0) : TrackQualityDecision{};
  out.passes_tier1 = d1.accepted;
  if (out.passes_tier1) {
    out.base_quality_flags =
        static_cast<std::uint8_t>(out.base_quality_flags | kTrackPassTier1Tight);
  }

  if (mva_scorer_) {
    const TrackQualityDecision d2 = mva_scorer_->Evaluate(feat, cfg_.scorer_threshold);
    out.passes_tier2 = d2.accepted;
    out.score = d2.score;
    out.reason = d2.reason;
    if (out.passes_tier2) {
      out.base_quality_flags =
          static_cast<std::uint8_t>(out.base_quality_flags | kTrackPassTier2Mva);
    }
  } else {
    // Policy 2 ("analytic_baseline" / "box_cut"): Tier-1 only; every Tier-1 track also belongs to
    // the inclusive MVA superset on full-plane tracks, while we keep kTrackPassTier2Mva unset so
    // downstream telemetry knows only Tier-1 was evaluated.
    out.passes_tier2 = false;
    out.score = d1.score;
    out.reason = d1.reason;
  }

  switch (policy_) {
    case TrackWorkingPointPolicy::kSingleScorer:
      out.candidate_accepted = single_is_mva_ ? out.passes_tier2 : out.passes_tier1;
      break;
    case TrackWorkingPointPolicy::kGuardedMva:
      // Candidate enters batch staging if it passes Tier-1 OR passes (Tier-2 && event occupancy);
      // batch-level sliding regime guard is checked in FinalizeTrack().
      out.candidate_accepted =
          out.passes_tier1 || (out.passes_tier2 && out.passes_event_occupancy);
      break;
    case TrackWorkingPointPolicy::kDualWorkingPoints:
      out.candidate_accepted = out.passes_tier1 || out.passes_tier2;
      break;
  }
  return out;
}

bool TrackWorkingPointEvaluator::UpdateAndCheckRegimeGuard(
    std::uint64_t batch_mva_full,
    std::uint64_t batch_mva_total) const {
  if (!mva_scorer_) {
    return true;
  }
  std::lock_guard<std::mutex> lk(guard_mu_);
  if (batch_mva_total > 0U) {
    mva_window_.push_back(BatchMvaWindowSample{batch_mva_full, batch_mva_total});
    win_full_sum_ += batch_mva_full;
    win_total_sum_ += batch_mva_total;
    while (mva_window_.size() > 1U &&
           (win_total_sum_ - mva_window_.front().total) >= cfg_.guard_window_tracks) {
      win_full_sum_ -= mva_window_.front().full;
      win_total_sum_ -= mva_window_.front().total;
      mva_window_.pop_front();
    }
  }
  if (win_total_sum_ > 0U) {
    last_open_loop_6p_frac_ =
        static_cast<double>(win_full_sum_) / static_cast<double>(win_total_sum_);
  }

  if (win_total_sum_ >= cfg_.guard_min_window_tracks) {
    if (!guard_tripped_) {
      if (last_open_loop_6p_frac_ < cfg_.guard_min_six_plane_fraction) {
        guard_tripped_ = true;
      }
    } else {
      if (last_open_loop_6p_frac_ >= cfg_.guard_recover_six_plane_fraction) {
        guard_tripped_ = false;
      }
    }
  } else if (win_total_sum_ >= 6U) {
    // Immediate first-batch protection against sudden noise/shaker storms before full window fills.
    const double startup_floor = std::max(0.50, cfg_.guard_min_six_plane_fraction - 0.03);
    if (last_open_loop_6p_frac_ < startup_floor) {
      guard_tripped_ = true;
    }
  }
  return !guard_tripped_;
}

bool TrackWorkingPointEvaluator::FinalizeTrack(Track& track,
                                               const TrackWorkingPointDecision& dec,
                                               bool regime_guard_ok) const noexcept {
  if (single_is_off_) {
    track.quality_flags = dec.base_quality_flags;
    return dec.candidate_accepted;
  }
  const bool is_full = IsTrackFullPlane(dec.base_quality_flags);
  const bool pass_guard = dec.passes_event_occupancy && (is_full || regime_guard_ok);
  std::uint8_t qf = dec.base_quality_flags;
  if (pass_guard) {
    qf = static_cast<std::uint8_t>(qf | kTrackPassStabilityGuard);
  }
  track.quality_flags = qf;

  switch (policy_) {
    case TrackWorkingPointPolicy::kSingleScorer:
      return single_is_mva_ ? dec.passes_tier2 : dec.passes_tier1;
    case TrackWorkingPointPolicy::kGuardedMva:
      return dec.passes_tier1 || (dec.passes_tier2 && pass_guard);
    case TrackWorkingPointPolicy::kDualWorkingPoints:
      return dec.passes_tier1 || dec.passes_tier2;
  }
  return false;
}

double TrackWorkingPointEvaluator::LastOpenLoopSixPlaneFraction() const noexcept {
  std::lock_guard<std::mutex> lk(guard_mu_);
  return last_open_loop_6p_frac_;
}

bool TrackWorkingPointEvaluator::IsGuardTripped() const noexcept {
  std::lock_guard<std::mutex> lk(guard_mu_);
  return guard_tripped_;
}

void TrackWorkingPointEvaluator::ResetGuardState() noexcept {
  std::lock_guard<std::mutex> lk(guard_mu_);
  mva_window_.clear();
  win_full_sum_ = 0U;
  win_total_sum_ = 0U;
  guard_tripped_ = false;
  last_open_loop_6p_frac_ = 1.0;
}

}  // namespace muon::recon
