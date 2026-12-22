#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include <tbb/enumerable_thread_specific.h>

#include "muon/edm/canonical_tracks.hh"
#include "muon/pipeline/stage.hh"
#include "muon/recon/track_quality_scorer.hh"

namespace muon::recon {

// Robust RANSAC + covariance-weighted 3D WLS track fitter supporting planar strips,
// TPC 3D hits, or hybrid SpacePoint3D streams.
class RansacWeightedTrackFitter final : public muon::pipeline::IStage {
 public:
  [[nodiscard]] muon::pipeline::StageDescriptor Describe() const override;

  [[nodiscard]] bool Configure(const muon::pipeline::StageConfig& cfg,
                               const muon::pipeline::ConditionsBundle& conds,
                               const muon::edm::BatchSchema& schema,
                               std::string& error_out) override;

  [[nodiscard]] bool Process(muon::edm::BatchFrame& frame,
                             muon::pipeline::StageExecContext& ctx,
                             std::string& error_out) override;

 private:
  muon::edm::SlotId events_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId sp_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId tracks_slot_{muon::edm::kInvalidSlotId};
  bool has_explicit_min_layers_{false};
  bool has_explicit_fiducial_{false};
  std::size_t min_layers_{3U};
  std::size_t max_iterations_{256U};
  double inlier_threshold_mm_{5.0};
  double max_rmse_mm_{10.0};
  double fiducial_half_width_mm_{215.0};
  double mcs_momentum_prior_gev_{3.0};
  bool allow_single_missing_plane_{true};
  bool exclude_dut_layers_{true};
  std::uint64_t seed_{0x9E3779B97F4A7C15ULL};
  std::unordered_set<std::int32_t> dut_chambers_{};
  std::unordered_set<std::int32_t> disabled_chambers_{};
  struct PrecomputedPt {
    const muon::edm::SpacePoint* ptr{nullptr};
    double x{0.0};
    double y{0.0};
    double z{0.0};
    double ca{0.0};
    double sa{0.0};
    std::uint64_t layer_bit{0ULL};
    int sel_key{0};
    std::int8_t planar_layer{-1};
    std::uint8_t kind{3U};  // 0=2D, 1=1DX, 2=1DY, 3=ignored
    bool is_1d{false};
    bool has_x{false};
    bool has_y{false};
  };

  struct LayerSelection {
    int key{0};
    const PrecomputedPt* best_2d{nullptr};
    double err_2d_sq{1e36};
    const PrecomputedPt* best_1dx{nullptr};
    double err_1dx{1e18};
    const PrecomputedPt* best_1dy{nullptr};
    double err_1dy{1e18};
  };

  struct SeenConsensus {
    std::uint64_t hash{0ULL};
    std::size_t offset{0U};
    std::size_t len{0U};
  };

  struct StagedTrack {
    muon::edm::Track track{};
    TrackWorkingPointDecision dec{};
  };

  struct RansacScratch {
    std::vector<PrecomputedPt> pre_pts{};
    std::vector<const muon::edm::SpacePoint*> anchors{};
    std::vector<std::pair<const muon::edm::SpacePoint*, const muon::edm::SpacePoint*>> pairs{};
    std::vector<const muon::edm::SpacePoint*> consensus{};
    std::vector<LayerSelection> fallback_selections{};
    std::vector<SeenConsensus> seen_consensus{};
    std::vector<const muon::edm::SpacePoint*> seen_pool{};
    std::vector<StagedTrack> staged_tracks{};
  };

  TrackWorkingPointEvaluator wp_eval_{};
  mutable tbb::enumerable_thread_specific<RansacScratch> tls_scratch_{};
};

void RegisterRansacWeightedTrackFitterStage();

}  // namespace muon::recon
