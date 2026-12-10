#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <string_view>

#include "muon/pipeline/stage_registry.hh"
#include "muon/recon/track_quality_scorer.hh"
#include "mva_weights_generated.hh"

namespace muon::plugins::mva {

namespace {

using muon::recon::CalibratedChi2UpperBound;
using muon::recon::ITrackQualityScorer;
using muon::recon::TrackQualityDecision;
using muon::recon::TrackQualityFeatures;
using muon::recon::TrackQualityScorerRegistry;

TrackQualityDecision EvaluateCommonFullPlane(const TrackQualityFeatures& f) noexcept {
  const double chi2_max = CalibratedChi2UpperBound(f.ndf, 1e-3);
  if (f.ndf > 0U && f.chi2 > chi2_max) {
    return {false, 0.0, "FULL_PLANE_CHI2_TAIL"};
  }
  if (f.has_planar_charge_info && f.n_double_noise_2d > 0U) {
    return {false, 0.0, "FULL_PLANE_DOUBLE_NOISE_PAIR"};
  }
  return {true, 1.0, "PASS_FULL_PLANE"};
}

class GbdtPhysScorer final : public ITrackQualityScorer {
 public:
  [[nodiscard]] std::string_view Name() const noexcept override { return "gbdt_phys"; }
  [[nodiscard]] std::string_view Tier() const noexcept override { return "advanced_mva"; }
  [[nodiscard]] double DefaultThreshold() const noexcept override {
    return static_cast<double>(kGbdtDefaultThreshold);
  }

  [[nodiscard]] TrackQualityDecision Evaluate(
      const TrackQualityFeatures& f,
      double threshold_override) const noexcept override {
    if (f.is_full_plane) return EvaluateCommonFullPlane(f);
    if (f.min_inward_margin_mm < 0.0) return {false, -10.0, "MISSING_PLANE_OUTSIDE_FIDUCIAL"};
    if (f.ndf > 0U && f.chi2 > CalibratedChi2UpperBound(f.ndf, 1e-2)) {
      return {false, -10.0, "MISSING_PLANE_CHI2_TAIL"};
    }
    if (f.plane_mult_1d > 8U) return {false, -10.0, "MISSING_PLANE_COHERENT_BURST"};
    if (!f.has_planar_charge_info || !f.has_1d_rescue) return {true, 1.0, "PASS_GEOMETRIC_ONLY"};

    double score = static_cast<double>(kGbdtBaseScore);
    for (const std::int16_t root : kGbdtRoots) {
      std::int16_t idx = root;
      while (idx >= 0 && static_cast<std::size_t>(idx) < kGbdtNodes.size()) {
        const auto& n = kGbdtNodes[static_cast<std::size_t>(idx)];
        if (n.feat < 0) {
          score += static_cast<double>(kGbdtLr) * static_cast<double>(n.leaf_val);
          break;
        }
        const float v = f.mva_features[static_cast<std::size_t>(n.feat)];
        idx = (v <= n.threshold) ? n.left : n.right;
      }
    }
    const double thr = std::isfinite(threshold_override) ? threshold_override : DefaultThreshold();
    return {score >= thr, score, (score >= thr) ? "PASS_MVA_GBDT" : "REJECT_MVA_GBDT"};
  }
};

class MlpPhysScorer final : public ITrackQualityScorer {
 public:
  [[nodiscard]] std::string_view Name() const noexcept override { return "mlp_phys"; }
  [[nodiscard]] std::string_view Tier() const noexcept override { return "advanced_mva"; }
  [[nodiscard]] double DefaultThreshold() const noexcept override {
    return static_cast<double>(kMlpDefaultThreshold);
  }

  [[nodiscard]] TrackQualityDecision Evaluate(
      const TrackQualityFeatures& f,
      double threshold_override) const noexcept override {
    if (f.is_full_plane) return EvaluateCommonFullPlane(f);
    if (f.min_inward_margin_mm < 0.0) return {false, -10.0, "MISSING_PLANE_OUTSIDE_FIDUCIAL"};
    if (f.ndf > 0U && f.chi2 > CalibratedChi2UpperBound(f.ndf, 1e-2)) {
      return {false, -10.0, "MISSING_PLANE_CHI2_TAIL"};
    }
    if (f.plane_mult_1d > 8U) return {false, -10.0, "MISSING_PLANE_COHERENT_BURST"};
    if (!f.has_planar_charge_info || !f.has_1d_rescue) return {true, 1.0, "PASS_GEOMETRIC_ONLY"};

    std::array<double, 10> z{};
    for (std::size_t i = 0U; i < 10U; ++i) {
      z[i] = (static_cast<double>(f.mva_features[i]) - static_cast<double>(kMlpMean[i])) /
             static_cast<double>(kMlpStd[i]);
    }
    std::array<double, 24> a1{};
    for (std::size_t j = 0U; j < 24U; ++j) {
      double s = static_cast<double>(kMlpB1[j]);
      for (std::size_t i = 0U; i < 10U; ++i) {
        s += z[i] * static_cast<double>(kMlpW1[i * 24U + j]);
      }
      a1[j] = (s > 0.0) ? s : 0.0;
    }
    std::array<double, 12> a2{};
    for (std::size_t j = 0U; j < 12U; ++j) {
      double s = static_cast<double>(kMlpB2[j]);
      for (std::size_t i = 0U; i < 24U; ++i) {
        s += a1[i] * static_cast<double>(kMlpW2[i * 12U + j]);
      }
      a2[j] = (s > 0.0) ? s : 0.0;
    }
    double logit = static_cast<double>(kMlpB3);
    for (std::size_t i = 0U; i < 12U; ++i) {
      logit += a2[i] * static_cast<double>(kMlpW3[i]);
    }
    const double thr = std::isfinite(threshold_override) ? threshold_override : DefaultThreshold();
    return {logit >= thr, logit, (logit >= thr) ? "PASS_MVA_MLP" : "REJECT_MVA_MLP"};
  }
};

class SvdQdaScorer final : public ITrackQualityScorer {
 public:
  [[nodiscard]] std::string_view Name() const noexcept override { return "svd_qda"; }
  [[nodiscard]] std::string_view Tier() const noexcept override { return "advanced_mva"; }
  [[nodiscard]] double DefaultThreshold() const noexcept override {
    return static_cast<double>(kQdaDefaultThreshold);
  }

  [[nodiscard]] TrackQualityDecision Evaluate(
      const TrackQualityFeatures& f,
      double threshold_override) const noexcept override {
    if (f.is_full_plane) return EvaluateCommonFullPlane(f);
    if (f.min_inward_margin_mm < 0.0) return {false, -10.0, "MISSING_PLANE_OUTSIDE_FIDUCIAL"};
    if (f.ndf > 0U && f.chi2 > CalibratedChi2UpperBound(f.ndf, 1e-2)) {
      return {false, -10.0, "MISSING_PLANE_CHI2_TAIL"};
    }
    if (f.plane_mult_1d > 8U) return {false, -10.0, "MISSING_PLANE_COHERENT_BURST"};
    if (!f.has_planar_charge_info || !f.has_1d_rescue) return {true, 1.0, "PASS_GEOMETRIC_ONLY"};

    std::array<double, 10> z{};
    for (std::size_t i = 0U; i < 10U; ++i) {
      z[i] = (static_cast<double>(f.mva_features[i]) - static_cast<double>(kQdaStdMean[i])) /
             static_cast<double>(kQdaStdScale[i]);
    }
    double q1 = 0.0;
    double q0 = 0.0;
    for (std::size_t i = 0U; i < 10U; ++i) {
      const double d1i = z[i] - static_cast<double>(kQdaMuSig[i]);
      const double d0i = z[i] - static_cast<double>(kQdaMuBkg[i]);
      for (std::size_t j = 0U; j < 10U; ++j) {
        q1 += d1i * static_cast<double>(kQdaInvSig[i * 10U + j]) *
              (z[j] - static_cast<double>(kQdaMuSig[j]));
        q0 += d0i * static_cast<double>(kQdaInvBkg[i * 10U + j]) *
              (z[j] - static_cast<double>(kQdaMuBkg[j]));
      }
    }
    const double score = 0.5 * (q0 - q1 + static_cast<double>(kQdaLogDetDiff));
    const double thr = std::isfinite(threshold_override) ? threshold_override : DefaultThreshold();
    return {score >= thr, score, (score >= thr) ? "PASS_MVA_QDA" : "REJECT_MVA_QDA"};
  }
};

}  // namespace

void RegisterMvaPlugin(muon::pipeline::StageRegistry& /*registry*/) {
  auto& reg = muon::recon::TrackQualityScorerRegistry::Instance();
  reg.Register("gbdt_phys",
               []() { return std::make_unique<muon::plugins::mva::GbdtPhysScorer>(); });
  reg.Register("mlp_phys",
               []() { return std::make_unique<muon::plugins::mva::MlpPhysScorer>(); });
  reg.Register("svd_qda",
               []() { return std::make_unique<muon::plugins::mva::SvdQdaScorer>(); });
}

}  // namespace muon::plugins::mva

MUON_DEFINE_PLUGIN_REGISTRAR(muon::plugins::mva::RegisterMvaPlugin)
