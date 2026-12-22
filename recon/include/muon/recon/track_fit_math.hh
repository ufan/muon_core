#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "muon/conditions/v3/builtin_types.hh"
#include "muon/edm/canonical_tracks.hh"

namespace muon::recon {

inline constexpr double kPi = 3.14159265358979323846;

struct TrackFitOptions {
  std::size_t min_layers_x{3U};
  std::size_t min_layers_y{3U};
  bool allow_single_missing_plane{true};
  double max_rmse_mm{10.0};
  double fiducial_half_width_mm{215.0};
  std::uint8_t frame_id{muon::edm::kTrackFrameDetector};
  bool include_drift_angle_broadening{true};
  // Calibrated Micromegas 5 mm drift-gap longitudinal ionization broadening (mm / unit slope)
  // and multiple Coulomb scattering floor (mm) verified against open-sky LOO pulls.
  double drift_broadening_mm_per_slope{0.58};
  double mcs_sigma_mm{0.15};
  // Optional calibrated chi2(ndf) probability gates (0 = disabled).
  double max_chi2_full_plane{0.0};
  double max_chi2_missing_plane{0.0};
  // Optional effective geometry for per-chamber local fiducial containment and per-chamber
  // drift_gap_mm / mcs_sigma_mm in mixed-variant stacks.
  const muon::conditions::v3::PlanarEffectiveGeometry* geometry{nullptr};
  double mcs_momentum_prior_gev{3.0};
};

// Coupled 4x4 3D line WLS: X(z) = x0 + kx*z, Y(z) = y0 + ky*z
// Incorporates full rotated 2x2 (cov_xx, cov_xy, cov_yy), iterative k^2*cov_zz + Micromegas
// inclined-track drift broadening, and exact 1D directional projections (kSpacePoint1DProjected)
// without dummy-variance leakage or heap allocations. Populates full 4x4 Track covariance.
[[nodiscard]] bool FitCoupled3dTrackFromPoints(
    const muon::edm::SpacePoint* const* pts,
    std::size_t n_pts,
    const TrackFitOptions& opts,
    muon::edm::Track& out) noexcept;

[[nodiscard]] inline bool FitCoupled3dTrackFromPoints(
    const std::vector<const muon::edm::SpacePoint*>& pts,
    const TrackFitOptions& opts,
    muon::edm::Track& out) noexcept {
  return FitCoupled3dTrackFromPoints(pts.data(), pts.size(), opts, out);
}

// Decoupled 2D (independent X(z) & Y(z)) offset-only WLS track fitter used by
// libmuon_track_fit_2d_plugin.so (Decoupled2dLinearTrackFitter / Decoupled2dRansacTrackFitter).
[[nodiscard]] bool FitDecoupled2dTrackFromPoints(
    const muon::edm::SpacePoint* const* pts,
    std::size_t n_pts,
    const TrackFitOptions& opts,
    muon::edm::Track& out) noexcept;

[[nodiscard]] inline bool FitDecoupled2dTrackFromPoints(
    const std::vector<const muon::edm::SpacePoint*>& pts,
    const TrackFitOptions& opts,
    muon::edm::Track& out) noexcept {
  return FitDecoupled2dTrackFromPoints(pts.data(), pts.size(), opts, out);
}

// Default 3D track fitter entry point (coupled 4x4 3D WLS).
[[nodiscard]] inline bool FitWeightedTrackFromPoints(
    const std::vector<const muon::edm::SpacePoint*>& pts,
    const TrackFitOptions& opts,
    muon::edm::Track& out) noexcept {
  return FitCoupled3dTrackFromPoints(pts.data(), pts.size(), opts, out);
}

// Computes exact directional residual distance (mm) from a SpacePoint (2D/3D or 1D projected)
// to a 3D line hypothesis X(z) = x0 + kx*z, Y(z) = y0 + ky*z.
[[nodiscard]] double ComputeSpacePointLineResidualMm(const muon::edm::SpacePoint& sp,
                                                     double x0,
                                                     double kx,
                                                     double y0,
                                                     double ky) noexcept;

// Applies Euler XYZ rotations (deg) to a 3D direction vector (without translation).
void RotateDirectionEulerDeg(const std::array<double, 3>& rot_deg,
                             double& dx,
                             double& dy,
                             double& dz) noexcept;

// Applies Euler XYZ rotations (deg) and translation (mm).
void ApplyEulerRotationAndTranslation(const std::array<double, 3>& rot_deg,
                                      const std::array<double, 3>& origin_mm,
                                      double& x,
                                      double& y,
                                      double& z) noexcept;

// Rotates a symmetric 3x3 covariance matrix by Euler XYZ rotation (deg).
void RotateCovarianceEulerDeg(const std::array<double, 3>& rot_deg,
                              muon::edm::SpacePoint& sp) noexcept;

// Transforms a Track (position, 4*pi direction vector, slopes, and 4x4 covariance) into world/site
// coordinates under Euler XYZ rotation (deg) and translation (mm), supporting horizontal (90 deg)
// and downward (>90 deg) viewing geometries cleanly.
void TransformTrackToWorldFrame(const std::array<double, 3>& rot_deg,
                                const std::array<double, 3>& origin_mm,
                                muon::edm::Track& tr,
                                std::uint8_t target_frame_id = muon::edm::kTrackFrameWorld) noexcept;

// Matrix overloads matching Transform3d (3x3 row-major R + translation in mm).
void ApplyMatrixAndTranslation(const double r[9],
                               const std::array<double, 3>& origin_mm,
                               double& x,
                               double& y,
                               double& z) noexcept;
void RotateCovarianceMatrix(const double r[9], muon::edm::SpacePoint& sp) noexcept;
void TransformTrackMatrixToWorldFrame(
    const double r[9],
    const std::array<double, 3>& origin_mm,
    muon::edm::Track& tr,
    std::uint8_t target_frame_id = muon::edm::kTrackFrameWorld) noexcept;

// Exact v3 PlanarEffectiveChamber geometry helpers matching legacy DetectorGeometry to < 1e-12.
void ChamberRotation3x3(const muon::conditions::v3::PlanarEffectiveChamber& ch,
                         std::array<double, 9>& r_out) noexcept;
void ChamberGlobalToLocalMm(const muon::conditions::v3::PlanarEffectiveChamber& ch,
                            double det_x_mm,
                            double det_y_mm,
                            double& local_x_mm,
                            double& local_y_mm) noexcept;
[[nodiscard]] double ChamberPlaneMeasurementAngleRad(
    const muon::conditions::v3::PlanarEffectiveChamber& ch,
    char axis) noexcept;
[[nodiscard]] double ChamberStripToLocalMm(
    const muon::conditions::v3::PlanarEffectiveChamber& ch,
    char axis,
    double strip) noexcept;
[[nodiscard]] double EffectiveMcsSigmaMm(
    const muon::conditions::v3::PlanarEffectiveChamber& ch,
    double default_mcs_sigma_mm,
    double mcs_momentum_prior_gev = 3.0) noexcept;

}  // namespace muon::recon
