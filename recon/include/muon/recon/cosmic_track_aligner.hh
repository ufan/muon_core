#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "muon/edm/canonical_tracks.hh"

namespace muon::recon {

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
  double rms_residual_before_mm{0.0};
  double rms_residual_after_mm{0.0};
  std::array<double, 3> mean_dx1_before_after_mm{0.0, 0.0, 0.0};
  std::array<double, 3> mean_dy1_before_after_mm{0.0, 0.0, 0.0};
  std::array<double, 3> dx_mm{0.0, 0.0, 0.0};
  std::array<double, 3> dy_mm{0.0, 0.0, 0.0};
  std::array<double, 3> dphi_rad{0.0, 0.0, 0.0};
};

/**
 * Iterative Eigen3 Millipede-style 3-layer (6-plane) internal alignment solver.
 * Pins outer translational gauge L0 (dx0=dy0=dphi0=0) and L2 (dx2=dy2=0),
 * eliminating per-track trajectory parameters analytically via Schur complement
 * to recover (dx_1, dy_1, dphi_1, dphi_2) in bounded O(1) memory.
 */
[[nodiscard]] LayerAlignmentResult SolveThreeLayerCosmicAlignment(
    const std::vector<AlignmentHitTriplet>& triplets,
    std::size_t max_iterations = 8U,
    double residual_cut_mm = 6.0);

}  // namespace muon::recon
