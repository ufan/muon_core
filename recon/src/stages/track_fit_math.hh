#pragma once

#include <array>
#include <cstddef>
#include <vector>

#include "muon/edm/canonical_tracks.hh"

namespace muon::recon {

inline constexpr double kPi = 3.14159265358979323846;

struct TrackFitOptions {
  std::size_t min_layers_x{3U};
  std::size_t min_layers_y{3U};
  bool allow_single_missing_plane{true};
  double max_rmse_mm{10.0};
  double fiducial_half_width_mm{210.0};
  std::uint8_t frame_id{muon::edm::kTrackFrameDetector};
};

// Weighted least-squares 3D line fit X(z) = x0 + kx*z, Y(z) = y0 + ky*z
// using inverse-variance weights from SpacePoint3D cov_xx/cov_yy and respecting
// single-axis flags (kSpacePointSingleAxisX / kSpacePointSingleAxisY) for 5-of-6 rescue.
[[nodiscard]] bool FitWeightedTrackFromPoints(
    const std::vector<const muon::edm::SpacePoint*>& pts,
    const TrackFitOptions& opts,
    muon::edm::Track& out) noexcept;

// Applies Euler XYZ rotations (deg) and translation (mm).
void ApplyEulerRotationAndTranslation(const std::array<double, 3>& rot_deg,
                                      const std::array<double, 3>& origin_mm,
                                      double& x,
                                      double& y,
                                      double& z) noexcept;

// Rotates a symmetric 3x3 covariance matrix by Euler XYZ rotation (deg).
void RotateCovarianceEulerDeg(const std::array<double, 3>& rot_deg,
                              muon::edm::SpacePoint& sp) noexcept;

}  // namespace muon::recon
