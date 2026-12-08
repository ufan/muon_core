#include "muon/recon/cosmic_track_aligner.hh"

#include <Eigen/Dense>

#include <algorithm>
#include <cmath>
#include <numeric>
#include <vector>

namespace muon::recon {
namespace {

struct LineFit4D {
  double x0{0.0};
  double kx{0.0};
  double y0{0.0};
  double ky{0.0};
  double rms_tot{0.0};
  double res_x1{0.0};
  double res_y1{0.0};
  bool ok{false};
};

void ApplyLayerCorrection(const AlignmentHitTriplet& raw,
                          const std::array<double, 3>& dx,
                          const std::array<double, 3>& dy,
                          const std::array<double, 3>& dphi,
                          int l,
                          double& x_out,
                          double& y_out) noexcept {
  const double x = raw.x_mm[static_cast<std::size_t>(l)];
  const double y = raw.y_mm[static_cast<std::size_t>(l)];
  const double c = std::cos(dphi[static_cast<std::size_t>(l)]);
  const double s = std::sin(dphi[static_cast<std::size_t>(l)]);
  x_out = c * x - s * y + dx[static_cast<std::size_t>(l)];
  y_out = s * x + c * y + dy[static_cast<std::size_t>(l)];
}

LineFit4D FitSixPlaneTriplet(const AlignmentHitTriplet& raw,
                             const std::array<double, 3>& dx,
                             const std::array<double, 3>& dy,
                             const std::array<double, 3>& dphi) noexcept {
  LineFit4D out{};
  double swx = 0.0, swzx = 0.0, swx_val = 0.0;
  double swy = 0.0, swzy = 0.0, swy_val = 0.0;
  std::array<double, 3> xc{}, yc{};
  for (int l = 0; l < 3; ++l) {
    ApplyLayerCorrection(raw, dx, dy, dphi, l, xc[static_cast<std::size_t>(l)],
                         yc[static_cast<std::size_t>(l)]);
    const double sx = std::max(0.05, raw.sigma_x_mm[static_cast<std::size_t>(l)]);
    const double sy = std::max(0.05, raw.sigma_y_mm[static_cast<std::size_t>(l)]);
    const double wx = 1.0 / (sx * sx);
    const double wy = 1.0 / (sy * sy);
    const double z = raw.z_mm[static_cast<std::size_t>(l)];
    swx += wx;
    swzx += wx * z;
    swx_val += wx * xc[static_cast<std::size_t>(l)];
    swy += wy;
    swzy += wy * z;
    swy_val += wy * yc[static_cast<std::size_t>(l)];
  }
  const double mzx = swzx / swx;
  const double mxc = swx_val / swx;
  const double mzy = swzy / swy;
  const double myc = swy_val / swy;
  double num_x = 0.0, den_x = 0.0, num_y = 0.0, den_y = 0.0;
  for (int l = 0; l < 3; ++l) {
    const double sx = std::max(0.05, raw.sigma_x_mm[static_cast<std::size_t>(l)]);
    const double sy = std::max(0.05, raw.sigma_y_mm[static_cast<std::size_t>(l)]);
    const double wx = 1.0 / (sx * sx);
    const double wy = 1.0 / (sy * sy);
    const double dzx = raw.z_mm[static_cast<std::size_t>(l)] - mzx;
    const double dzy = raw.z_mm[static_cast<std::size_t>(l)] - mzy;
    den_x += wx * dzx * dzx;
    num_x += wx * dzx * (xc[static_cast<std::size_t>(l)] - mxc);
    den_y += wy * dzy * dzy;
    num_y += wy * dzy * (yc[static_cast<std::size_t>(l)] - myc);
  }
  if (den_x <= 1e-6 || den_y <= 1e-6) {
    return out;
  }
  out.kx = num_x / den_x;
  out.x0 = mxc - out.kx * mzx;
  out.ky = num_y / den_y;
  out.y0 = myc - out.ky * mzy;

  double rss = 0.0;
  for (int l = 0; l < 3; ++l) {
    const double z = raw.z_mm[static_cast<std::size_t>(l)];
    const double rx = xc[static_cast<std::size_t>(l)] - (out.x0 + out.kx * z);
    const double ry = yc[static_cast<std::size_t>(l)] - (out.y0 + out.ky * z);
    rss += rx * rx + ry * ry;
    if (l == 1) {
      out.res_x1 = rx;
      out.res_y1 = ry;
    }
  }
  out.rms_tot = std::sqrt(rss / 6.0);
  out.ok = std::isfinite(out.rms_tot);
  return out;
}

}  // namespace

LayerAlignmentResult SolveThreeLayerCosmicAlignment(const std::vector<AlignmentHitTriplet>& triplets,
                                                    std::size_t max_iterations,
                                                    double residual_cut_mm) {
  LayerAlignmentResult res{};
  if (triplets.empty()) {
    return res;
  }

  std::array<double, 3> dx{0.0, 0.0, 0.0};
  std::array<double, 3> dy{0.0, 0.0, 0.0};
  std::array<double, 3> dphi{0.0, 0.0, 0.0};

  auto compute_stats = [&](double& rms_out, double& mean_dx1, double& mean_dy1) -> std::size_t {
    double sq_sum = 0.0;
    double sx1 = 0.0;
    double sy1 = 0.0;
    std::size_t cnt = 0U;
    for (const auto& t : triplets) {
      const auto f = FitSixPlaneTriplet(t, dx, dy, dphi);
      if (!f.ok || f.rms_tot > residual_cut_mm) continue;
      sq_sum += f.rms_tot * f.rms_tot;
      sx1 += f.res_x1;
      sy1 += f.res_y1;
      ++cnt;
    }
    rms_out = (cnt > 0U) ? std::sqrt(sq_sum / static_cast<double>(cnt)) : 0.0;
    mean_dx1 = (cnt > 0U) ? (sx1 / static_cast<double>(cnt)) : 0.0;
    mean_dy1 = (cnt > 0U) ? (sy1 / static_cast<double>(cnt)) : 0.0;
    return cnt;
  };

  double b_rms = 0.0, b_dx1 = 0.0, b_dy1 = 0.0;
  res.tracks_used = compute_stats(b_rms, b_dx1, b_dy1);
  res.rms_residual_before_mm = b_rms;
  res.mean_dx1_before_after_mm[0] = b_dx1;
  res.mean_dy1_before_after_mm[0] = b_dy1;
  if (res.tracks_used < 6U) {
    res.rms_residual_after_mm = b_rms;
    return res;
  }

  // Active alignment unknowns: alpha = [dx_1, dy_1, dphi_1, dphi_2]
  const std::size_t iters = std::max<std::size_t>(1U, max_iterations);
  for (std::size_t it = 0U; it < iters; ++it) {
    Eigen::Matrix4d A_acc = Eigen::Matrix4d::Zero();
    Eigen::Vector4d b_acc = Eigen::Vector4d::Zero();
    std::size_t used = 0U;

    for (const auto& t : triplets) {
      const auto fit = FitSixPlaneTriplet(t, dx, dy, dphi);
      if (!fit.ok || fit.rms_tot > residual_cut_mm) {
        continue;
      }
      Eigen::Matrix<double, 6, 4> G = Eigen::Matrix<double, 6, 4>::Zero();
      Eigen::Matrix<double, 6, 4> L = Eigen::Matrix<double, 6, 4>::Zero();
      Eigen::Matrix<double, 6, 1> W = Eigen::Matrix<double, 6, 1>::Zero();
      Eigen::Matrix<double, 6, 1> r0 = Eigen::Matrix<double, 6, 1>::Zero();

      for (int l = 0; l < 3; ++l) {
        double xc = 0.0, yc = 0.0;
        ApplyLayerCorrection(t, dx, dy, dphi, l, xc, yc);
        const double z = t.z_mm[static_cast<std::size_t>(l)];
        const double sx = std::max(0.05, t.sigma_x_mm[static_cast<std::size_t>(l)]);
        const double sy = std::max(0.05, t.sigma_y_mm[static_cast<std::size_t>(l)]);

        const int row_x = 2 * l;
        const int row_y = 2 * l + 1;
        W(row_x) = 1.0 / (sx * sx);
        W(row_y) = 1.0 / (sy * sy);

        // Residual measured(raw + alignment) - predicted(track)
        // Changing alignment parameters by +delta shifts measurement residual by +L*delta
        // So minimizing || (xc - x_trk) + L*delta_alpha - G*delta_tau ||^2:
        r0(row_x) = (fit.x0 + fit.kx * z) - xc;
        r0(row_y) = (fit.y0 + fit.ky * z) - yc;
        G(row_x, 0) = -1.0;
        G(row_x, 1) = -z;
        G(row_y, 2) = -1.0;
        G(row_y, 3) = -z;

        if (l == 1) {
          L(row_x, 0) = 1.0;
          L(row_y, 1) = 1.0;
          L(row_x, 2) = -t.y_mm[1];
          L(row_y, 2) = t.x_mm[1];
        } else if (l == 2) {
          L(row_x, 3) = -t.y_mm[2];
          L(row_y, 3) = t.x_mm[2];
        }
      }

      const auto WG = W.asDiagonal() * G;
      const auto WL = W.asDiagonal() * L;
      const Eigen::Matrix4d C_tt = G.transpose() * WG + 1e-12 * Eigen::Matrix4d::Identity();
      const Eigen::Matrix4d C_aa = L.transpose() * WL;
      const Eigen::Matrix4d C_at = L.transpose() * WG;
      const Eigen::Vector4d b_t = G.transpose() * (W.asDiagonal() * r0);
      const Eigen::Vector4d b_a = L.transpose() * (W.asDiagonal() * r0);

      const Eigen::Matrix4d C_tt_inv = C_tt.inverse();
      A_acc += C_aa - C_at * C_tt_inv * C_at.transpose();
      b_acc += b_a - C_at * C_tt_inv * b_t;
      ++used;
    }

    if (used < 6U) {
      break;
    }
    // Mild Tikhonov regularization in case rotation leverage is tiny on narrow spots.
    A_acc(0, 0) += 1e-6;
    A_acc(1, 1) += 1e-6;
    A_acc(2, 2) += 1e-3;
    A_acc(3, 3) += 1e-3;
    const Eigen::Vector4d step = A_acc.ldlt().solve(b_acc);
    if (!step.allFinite()) {
      break;
    }
    dx[1] += step(0);
    dy[1] += step(1);
    dphi[1] += step(2);
    dphi[2] += step(3);
    ++res.iterations_run;
    if (std::hypot(step(0), step(1)) < 1e-4 &&
        std::hypot(step(2), step(3)) < 1e-6) {
      break;
    }
  }

  double a_rms = 0.0, a_dx1 = 0.0, a_dy1 = 0.0;
  (void)compute_stats(a_rms, a_dx1, a_dy1);
  res.rms_residual_after_mm = a_rms;
  res.mean_dx1_before_after_mm[1] = a_dx1;
  res.mean_dy1_before_after_mm[1] = a_dy1;
  res.dx_mm = dx;
  res.dy_mm = dy;
  res.dphi_rad = dphi;
  return res;
}

}  // namespace muon::recon
