#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "muon/conditions/v3/builtin_types.hh"
#include "muon/edm/canonical_tracks.hh"

namespace muon::recon {

// Generalized N-layer track hit tuple for internal planar cosmic-ray Millipede alignment.
struct AlignmentTrackSample {
  std::vector<std::int32_t> layers{};
  std::vector<double> x_mm{};
  std::vector<double> y_mm{};
  std::vector<double> z_mm{};
  std::vector<double> sigma_x_mm{};
  std::vector<double> sigma_y_mm{};
};

struct CosmicAlignmentLayerDiag {
  std::int32_t layer{0};
  double dx_mm{0.0};
  double dy_mm{0.0};
  double dz_mm{0.0};
  double dphi_rad{0.0};
  double sigma_dx_mm{0.0};
  double sigma_dy_mm{0.0};
  double sigma_dphi_rad{0.0};
  double mean_res_x_before_mm{0.0};
  double mean_res_y_before_mm{0.0};
  double mean_res_x_after_mm{0.0};
  double mean_res_y_after_mm{0.0};
};

struct CosmicAlignmentDiagnosticsPayload {
  int schema_version{1};
  std::string detector_model{"shentie"};
  std::uint64_t geometry_epoch_id{1U};
  std::string base_geometry_sha256{};
  std::string trigger_reason{"manual_calibration"};
  std::uint32_t layer_count{3U};
  std::uint64_t tracks_used{0U};
  std::uint32_t iterations_run{0U};
  bool converged{false};
  bool shadow_canary_passed{false};
  std::string shadow_canary_reason{};
  double condition_number{0.0};
  double rms_residual_before_mm{0.0};
  double rms_residual_after_mm{0.0};
  double twist_weak_mode_mrad_per_m{0.0};
  double z_sag_slope_mm{0.0};
  std::vector<double> covariance_row_major{};
  std::vector<std::int32_t> pinned_translation_layers{};
  std::vector<std::int32_t> pinned_rotation_layers{};
  std::vector<CosmicAlignmentLayerDiag> layers{};
};

struct CosmicAlignmentOptions {
  std::size_t layer_count{3U};
  std::size_t max_iterations{10U};
  double initial_residual_cut_mm{50.0};
  double final_residual_cut_mm{6.0};
  double huber_k_sigma{2.5};
  std::string detector_model{"shentie"};
  std::string base_geometry_sha256{};
  std::string trigger_reason{"manual_calibration"};
  std::uint64_t geometry_epoch_id{1U};
  const muon::conditions::v3::PlanarEffectiveGeometry* eff_geometry{nullptr};
  std::vector<std::int32_t> dut_chambers{};
  bool restrict_to_calib_core{true};
};

struct ShadowCanaryConfig {
  std::size_t min_tracks{200U};
  double max_condition_number{1.0e8};
  double max_rms_after_mm{2.5};
  double max_abs_layer_mean_after_mm{0.15};
  double max_rms_regression_mm{0.10};
  double max_abs_shift_mm{25.0};
  double max_abs_rot_rad{0.15};
};

struct CosmicAlignmentSolution {
  bool ok{false};
  bool converged{false};
  bool shadow_canary_passed{false};
  std::vector<std::int32_t> pinned_translation_layers{};
  std::vector<std::int32_t> pinned_rotation_layers{};
  muon::conditions::v3::PlanarAlignment alignment{};
  CosmicAlignmentDiagnosticsPayload payload{};
};

// Generalized N-layer (N >= 3, e.g. 3-layer shentie, 4-layer nankeda) Schur-complement
// cosmic-ray internal alignment solver with exact rotated Jacobian, coarse-to-fine residual
// annealing, Huber IRLS outlier down-weighting, full covariance & condition-number diagnostics.
[[nodiscard]] CosmicAlignmentSolution SolveCosmicLayerAlignment(
    const std::vector<AlignmentTrackSample>& samples,
    const CosmicAlignmentOptions& opts = {},
    const ShadowCanaryConfig& canary_cfg = {});

// Evaluates the 6-gate Shadow-Canary Qualification verdict on a solved CosmicAlignmentSolution,
// updating `sol.payload.shadow_canary_passed` and `sol.payload.shadow_canary_reason`.
[[nodiscard]] bool EvaluateAlignmentShadowCanary(
    CosmicAlignmentSolution& sol,
    const ShadowCanaryConfig& cfg = {});

// Backward-compatible 3-layer wrapper structures & entry point.
struct AlignmentHitTriplet {
  std::array<double, 3> x_mm{};
  std::array<double, 3> y_mm{};
  std::array<double, 3> z_mm{};
  std::array<double, 3> sigma_x_mm{0.5, 0.5, 0.5};
  std::array<double, 3> sigma_y_mm{0.5, 0.5, 0.5};
};

struct LayerAlignmentResult {
  std::size_t tracks_used{0U};
  std::size_t iterations_run{0U};
  bool converged{false};
  bool shadow_canary_passed{false};
  double condition_number{0.0};
  double rms_residual_before_mm{0.0};
  double rms_residual_after_mm{0.0};
  std::array<double, 3> mean_dx1_before_after_mm{0.0, 0.0, 0.0};
  std::array<double, 3> mean_dy1_before_after_mm{0.0, 0.0, 0.0};
  std::array<double, 3> dx_mm{0.0, 0.0, 0.0};
  std::array<double, 3> dy_mm{0.0, 0.0, 0.0};
  std::array<double, 3> dphi_rad{0.0, 0.0, 0.0};
};

[[nodiscard]] LayerAlignmentResult SolveThreeLayerCosmicAlignment(
    const std::vector<AlignmentHitTriplet>& triplets,
    std::size_t max_iterations = 10U,
    double residual_cut_mm = 6.0);

}  // namespace muon::recon
