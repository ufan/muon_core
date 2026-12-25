#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "muon/conditions/v3/builtin_types.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/pipeline/stage.hh"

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
    const muon::conditions::v3::PlanarEffectiveGeometry* geom) noexcept;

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

// User-selectable Tier-1 / Tier-2 deployment policies:
//  - Policy 1 (`kDualWorkingPoints`: "dual_working_points" | "dual"):
//      Evaluates Tier-1 (`analytic_baseline`) and Tier-2 (`gbdt_phys`) in parallel in one pass,
//      stamps working-point bitmasks (`kTrackPassTier1Tight`, `kTrackPassTier2Mva`,
//      `kTrackPassStabilityGuard`) onto `Track::quality_flags`, and enables dual-category online
//      StateBus publishing (`pipeline/tracks/tight` + `pipeline/tracks/mva`).
//  - Policy 2 (`kSingleScorer` with "analytic_baseline"):
//      Conservative, explainable Tier-1 analytical baseline only.
//  - Policy 3 (`kGuardedMva`: "gbdt_phys_guarded" | "mlp_phys_guarded" | "svd_qda_guarded"):
//      Single-stream Tier-2 MVA protected by per-event combinatorial occupancy and open-loop
//      sliding-window `six_plane_fraction` hysteresis fallback to `analytic_baseline`.
enum class TrackWorkingPointPolicy : std::uint8_t {
  kSingleScorer = 0,
  kGuardedMva = 1,
  kDualWorkingPoints = 2,
};

struct EventOccupancyContext {
  std::size_t min_layers{3U};
  std::uint32_t max_plane_mult{1U};
  std::size_t n_2d_anchors{0U};
};

struct TrackWorkingPointConfig {
  std::string policy_or_scorer{"analytic_baseline"};
  std::string mva_scorer{"gbdt_phys"};
  double scorer_threshold{std::numeric_limits<double>::quiet_NaN()};
  std::uint32_t guard_max_1d_plane_mult{6U};
  std::uint32_t guard_max_event_plane_mult{16U};
  std::size_t guard_max_2d_anchors_per_layer{16U};
  double guard_min_six_plane_fraction{0.75};
  double guard_recover_six_plane_fraction{0.78};
  std::size_t guard_window_tracks{128U};
  std::size_t guard_min_window_tracks{20U};
};

struct TrackWorkingPointDecision {
  bool candidate_accepted{false};  // Accepted prior to batch-level sliding guard check
  bool passes_tier1{false};
  bool passes_tier2{false};
  bool passes_event_occupancy{true};
  std::uint8_t base_quality_flags{0U};
  double score{0.0};
  const char* reason{"REJECT"};
};

class TrackWorkingPointEvaluator {
 public:
  TrackWorkingPointEvaluator() = default;

  [[nodiscard]] bool Configure(const TrackWorkingPointConfig& cfg, std::string& error_out);
  [[nodiscard]] bool ConfigureFromStage(const muon::pipeline::StageConfig& cfg,
                                        const muon::pipeline::ConditionsBundle& conds,
                                        std::string& error_out);

  [[nodiscard]] TrackWorkingPointPolicy policy() const noexcept { return policy_; }
  [[nodiscard]] const std::string& policy_name() const noexcept { return cfg_.policy_or_scorer; }
  [[nodiscard]] bool evaluates_mva() const noexcept { return mva_scorer_ != nullptr; }

  [[nodiscard]] TrackWorkingPointDecision EvaluateCandidate(
      const muon::edm::Track& track,
      const muon::edm::SpacePoint* const* pts,
      std::size_t n_pts,
      const muon::conditions::v3::PlanarEffectiveGeometry* geom,
      const EventOccupancyContext& ev_occ) const noexcept;

  [[nodiscard]] bool UpdateAndCheckRegimeGuard(std::uint64_t batch_mva_full,
                                               std::uint64_t batch_mva_total) const;

  [[nodiscard]] bool FinalizeTrack(muon::edm::Track& track,
                                   const TrackWorkingPointDecision& dec,
                                   bool regime_guard_ok) const noexcept;

  [[nodiscard]] double LastOpenLoopSixPlaneFraction() const noexcept;
  [[nodiscard]] bool IsGuardTripped() const noexcept;
  void ResetGuardState() noexcept;

 private:
  struct BatchMvaWindowSample {
    std::uint64_t full{0U};
    std::uint64_t total{0U};
  };

  TrackWorkingPointConfig cfg_{};
  TrackWorkingPointPolicy policy_{TrackWorkingPointPolicy::kSingleScorer};
  bool single_is_off_{false};
  bool single_is_mva_{false};
  std::unique_ptr<ITrackQualityScorer> tier1_scorer_{};
  std::unique_ptr<ITrackQualityScorer> mva_scorer_{};

  mutable std::mutex guard_mu_{};
  mutable std::deque<BatchMvaWindowSample> mva_window_{};
  mutable std::uint64_t win_full_sum_{0U};
  mutable std::uint64_t win_total_sum_{0U};
  mutable bool guard_tripped_{false};
  mutable double last_open_loop_6p_frac_{1.0};
};

}  // namespace muon::recon
