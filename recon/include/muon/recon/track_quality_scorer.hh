#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "muon/conditions/detector_geometry.hh"
#include "muon/edm/canonical_tracks.hh"

namespace muon::recon {

// Dimensionless, variant-normalized combinatorial track-cluster-spacepoint feature vector.
// Feature indices 0..9 match the Tier-2 MVA input space exactly while raw physical summaries
// drive Tier-1 predictable, human-explainable analytical cuts (`analytic_baseline`).
struct TrackQualityFeatures {
  bool is_full_plane{true};
  bool has_planar_charge_info{false};
  bool has_1d_rescue{false};
  double chi2{0.0};
  std::uint32_t ndf{0U};

  // Raw & MPV-normalized physical summaries for explainable Tier-1 cuts:
  double q1_fc{0.0};
  double q1_mpv_norm{0.0};     // q1_fc / Q_mpv_l
  double sn1{0.0};
  double ns1{0.0};
  double ns1_expected{1.0};
  std::uint32_t plane_mult_1d{1U};
  double qa_min_mpv_norm{0.0}; // min over 2D anchors of min(Qx, Qy) / Q_mpv_l
  double qa_sum_min_mpv_norm{0.0};
  double max_asym{0.0};
  double q1_to_anchor_ratio{1.0};
  double min_inward_margin_mm{100.0};
  std::size_t n_double_noise_2d{0U};

  // 10D dimensionless variant-normalized feature vector for Tier-2 MVA scorers:
  // [0] ln_q_ratio, [1] ln_sn1, [2] ns_excess, [3] ln_pm1, [4] ln_qamin,
  // [5] ln_qa_bal,  [6] asym,   [7] ns2d_corr, [8] ln_chi2, [9] edge_pen_mm
  std::array<float, 10> mva_features{};
};

struct TrackQualityDecision {
  bool accepted{true};
  double score{1.0};
  const char* reason{"PASS"};
};

// Extracts variant-normalized combinatorial features from a fitted track and its inlier SpacePoints.
[[nodiscard]] TrackQualityFeatures ExtractTrackQualityFeatures(
    const muon::edm::Track& track,
    const muon::edm::SpacePoint* const* pts,
    std::size_t n_pts,
    const muon::conditions::DetectorGeometry* geom) noexcept;

// Computes calibrated upper chi2 threshold for `ndf` degrees of freedom at tail probability `p_min`
// (p_min = 1e-3 for full-plane tracks, 1e-2 for single-missing-plane rescue tracks).
[[nodiscard]] double CalibratedChi2UpperBound(std::uint32_t ndf, double p_min) noexcept;

// Strategy interface for Tier-1 analytical baseline & Tier-2 MVA track quality scorers.
class ITrackQualityScorer {
 public:
  virtual ~ITrackQualityScorer() = default;
  [[nodiscard]] virtual std::string_view Name() const noexcept = 0;
  [[nodiscard]] virtual std::string_view Tier() const noexcept = 0;  // "baseline" | "advanced_mva"
  [[nodiscard]] virtual double DefaultThreshold() const noexcept = 0;
  [[nodiscard]] virtual TrackQualityDecision Evaluate(
      const TrackQualityFeatures& feat,
      double threshold_override) const noexcept = 0;
};

// Thread-safe registry for built-in Tier-1 scorers and dynamically loaded Tier-2 MVA plugins.
class TrackQualityScorerRegistry {
 public:
  using FactoryFn = std::function<std::unique_ptr<ITrackQualityScorer>()>;

  [[nodiscard]] static TrackQualityScorerRegistry& Instance();

  void Register(std::string name, FactoryFn factory);
  [[nodiscard]] std::unique_ptr<ITrackQualityScorer> Create(std::string_view name) const;
  [[nodiscard]] std::vector<std::string> ListNames() const;

 private:
  TrackQualityScorerRegistry();
};

}  // namespace muon::recon
