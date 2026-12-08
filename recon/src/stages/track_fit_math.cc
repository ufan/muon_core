#include "stages/track_fit_math.hh"

#include <algorithm>
#include <cmath>
#include <limits>
#include <set>

namespace muon::recon {

using namespace muon::edm;

namespace {

bool Fit1DWeighted(const std::vector<std::tuple<double, double, double>>& samples,
                   double& c0_out,
                   double& slope_out,
                   double& cov_c0_slope_out,
                   double& rmse_out,
                   double& chi2_out,
                   double& r2_out) noexcept {
  if (samples.size() < 2U) {
    return false;
  }
  double sw = 0.0;
  double swz = 0.0;
  double swx = 0.0;
  for (const auto& [z, v, w] : samples) {
    sw += w;
    swz += w * z;
    swx += w * v;
  }
  if (sw <= 1e-12) {
    return false;
  }
  const double mz = swz / sw;
  const double mx = swx / sw;

  double swzz = 0.0;
  double swzx = 0.0;
  double swxx = 0.0;
  for (const auto& [z, v, w] : samples) {
    const double dz = z - mz;
    const double dx = v - mx;
    swzz += w * dz * dz;
    swzx += w * dz * dx;
    swxx += w * dx * dx;
  }
  if (swzz <= 1e-9) {
    return false;
  }

  slope_out = swzx / swzz;
  c0_out = mx - slope_out * mz;
  cov_c0_slope_out = -mz / swzz;

  double unweighted_rss = 0.0;
  double weighted_chi2 = 0.0;
  double weighted_rss = 0.0;
  for (const auto& [z, v, w] : samples) {
    const double err = v - (c0_out + slope_out * z);
    const double e2 = err * err;
    unweighted_rss += e2;
    weighted_chi2 += w * e2;
    weighted_rss += w * e2;
  }
  rmse_out = std::sqrt(unweighted_rss / static_cast<double>(samples.size()));
  chi2_out = weighted_chi2;
  r2_out = (swxx > 1e-12) ? std::max(0.0, 1.0 - weighted_rss / swxx) : 1.0;
  return true;
}

}  // namespace

bool FitWeightedTrackFromPoints(const std::vector<const SpacePoint*>& pts,
                                const TrackFitOptions& opts,
                                Track& out) noexcept {
  if (pts.size() < 2U) {
    return false;
  }

  std::vector<std::tuple<double, double, double>> x_samples;
  std::vector<std::tuple<double, double, double>> y_samples;
  x_samples.reserve(pts.size());
  y_samples.reserve(pts.size());

  std::set<std::int8_t> layers_x;
  std::set<std::int8_t> layers_y;

  for (const SpacePoint* p : pts) {
    if (p == nullptr) {
      continue;
    }
    const bool has_x = (p->quality_flags & kSpacePointSingleAxisY) == 0U && p->cov_xx < 1e4f;
    const bool has_y = (p->quality_flags & kSpacePointSingleAxisX) == 0U && p->cov_yy < 1e4f;
    if (has_x) {
      const double vx = (p->cov_xx > 1e-4f) ? static_cast<double>(p->cov_xx) : 1.0;
      x_samples.emplace_back(p->z_mm, p->x_mm, 1.0 / vx);
      layers_x.insert(p->layer);
    }
    if (has_y) {
      const double vy = (p->cov_yy > 1e-4f) ? static_cast<double>(p->cov_yy) : 1.0;
      y_samples.emplace_back(p->z_mm, p->y_mm, 1.0 / vy);
      layers_y.insert(p->layer);
    }
  }

  const std::size_t nx = layers_x.size();
  const std::size_t ny = layers_y.size();
  const bool full_pass = (nx >= opts.min_layers_x && ny >= opts.min_layers_y);
  const bool single_missing_ok =
      opts.allow_single_missing_plane && opts.min_layers_x >= 3U && opts.min_layers_y >= 3U &&
      ((nx >= opts.min_layers_x && ny >= opts.min_layers_y - 1U) ||
       (ny >= opts.min_layers_y && nx >= opts.min_layers_x - 1U));
  if (!full_pass && !single_missing_ok) {
    return false;
  }

  double x0 = 0.0, kx = 0.0, cov_x0_kx = 0.0, rmse_x = 0.0, chi2_x = 0.0, r2_x = 1.0;
  double y0 = 0.0, ky = 0.0, cov_y0_ky = 0.0, rmse_y = 0.0, chi2_y = 0.0, r2_y = 1.0;
  if (!Fit1DWeighted(x_samples, x0, kx, cov_x0_kx, rmse_x, chi2_x, r2_x) ||
      !Fit1DWeighted(y_samples, y0, ky, cov_y0_ky, rmse_y, chi2_y, r2_y)) {
    return false;
  }

  const double rmse_tot = std::hypot(rmse_x, rmse_y);
  if (opts.max_rmse_mm > 0.0 && rmse_tot > opts.max_rmse_mm) {
    return false;
  }
  if (!full_pass && single_missing_ok && opts.fiducial_half_width_mm > 0.0) {
    // Reject unphysical 5-of-6 ghost slopes (ndf=0 on the 2-hit axis) whose projected
    // intersection leaves the active detector envelope on any traversed layer.
    for (const SpacePoint* p : pts) {
      if (p == nullptr) continue;
      const double px = x0 + kx * p->z_mm;
      const double py = y0 + ky * p->z_mm;
      if (!std::isfinite(px) || !std::isfinite(py) ||
          std::fabs(px) > opts.fiducial_half_width_mm ||
          std::fabs(py) > opts.fiducial_half_width_mm) {
        return false;
      }
    }
  }

  out = Track{};
  out.event_key = pts[0]->event_key;
  out.trigger_id = pts[0]->trigger_id;
  out.t0_ns = pts[0]->time_ns;
  out.ref_z_mm = 0.0;
  out.x0_mm = x0;
  out.y0_mm = y0;
  out.kx = kx;
  out.ky = ky;
  const double norm = std::sqrt(kx * kx + ky * ky + 1.0);
  out.dir_x = static_cast<float>(kx / norm);
  out.dir_y = static_cast<float>(ky / norm);
  out.dir_z = static_cast<float>(1.0 / norm);
  out.cov_x0_kx = cov_x0_kx;
  out.cov_y0_ky = cov_y0_ky;
  out.rmse_x_mm = rmse_x;
  out.rmse_y_mm = rmse_y;
  out.r2_x = r2_x;
  out.r2_y = r2_y;
  out.chi2 = chi2_x + chi2_y;
  const std::size_t n_meas = x_samples.size() + y_samples.size();
  out.ndf = static_cast<std::uint16_t>((n_meas > 4U) ? (n_meas - 4U) : 1U);
  out.theta_deg = std::atan(std::hypot(kx, ky)) * (180.0 / kPi);
  out.phi_deg = std::atan2(ky, kx) * (180.0 / kPi);
  out.n_spacepoints = static_cast<std::uint16_t>(pts.size());
  out.n_layers_x = static_cast<std::uint16_t>(nx);
  out.n_layers_y = static_cast<std::uint16_t>(ny);
  out.quality_flags = full_pass ? 0U : 1U;
  out.frame_id = opts.frame_id;
  return true;
}

void ApplyEulerRotationAndTranslation(const std::array<double, 3>& rot_deg,
                                      const std::array<double, 3>& origin_mm,
                                      double& x,
                                      double& y,
                                      double& z) noexcept {
  const double to_rad = kPi / 180.0;
  if (rot_deg[0] != 0.0) {
    const double a = rot_deg[0] * to_rad;
    const double c = std::cos(a), s = std::sin(a);
    const double ny = c * y - s * z;
    const double nz = s * y + c * z;
    y = ny;
    z = nz;
  }
  if (rot_deg[1] != 0.0) {
    const double a = rot_deg[1] * to_rad;
    const double c = std::cos(a), s = std::sin(a);
    const double nx = c * x + s * z;
    const double nz = -s * x + c * z;
    x = nx;
    z = nz;
  }
  if (rot_deg[2] != 0.0) {
    const double a = rot_deg[2] * to_rad;
    const double c = std::cos(a), s = std::sin(a);
    const double nx = c * x - s * y;
    const double ny = s * x + c * y;
    x = nx;
    y = ny;
  }
  x += origin_mm[0];
  y += origin_mm[1];
  z += origin_mm[2];
}

void RotateCovarianceEulerDeg(const std::array<double, 3>& rot_deg,
                              SpacePoint& sp) noexcept {
  if (rot_deg[0] == 0.0 && rot_deg[1] == 0.0 && rot_deg[2] == 0.0) {
    return;
  }
  std::array<double, 3> ex{1.0, 0.0, 0.0};
  std::array<double, 3> ey{0.0, 1.0, 0.0};
  std::array<double, 3> ez{0.0, 0.0, 1.0};
  const std::array<double, 3> zero{0.0, 0.0, 0.0};
  ApplyEulerRotationAndTranslation(rot_deg, zero, ex[0], ex[1], ex[2]);
  ApplyEulerRotationAndTranslation(rot_deg, zero, ey[0], ey[1], ey[2]);
  ApplyEulerRotationAndTranslation(rot_deg, zero, ez[0], ez[1], ez[2]);
  const double R[3][3] = {
      {ex[0], ey[0], ez[0]},
      {ex[1], ey[1], ez[1]},
      {ex[2], ey[2], ez[2]},
  };
  const double S[3][3] = {
      {sp.cov_xx, sp.cov_xy, sp.cov_xz},
      {sp.cov_xy, sp.cov_yy, sp.cov_yz},
      {sp.cov_xz, sp.cov_yz, sp.cov_zz},
  };
  double T[3][3]{};
  double Out[3][3]{};
  for (int i = 0; i < 3; ++i) {
    for (int j = 0; j < 3; ++j) {
      for (int k = 0; k < 3; ++k) {
        T[i][j] += R[i][k] * S[k][j];
      }
    }
  }
  for (int i = 0; i < 3; ++i) {
    for (int j = 0; j < 3; ++j) {
      for (int k = 0; k < 3; ++k) {
        Out[i][j] += T[i][k] * R[j][k];
      }
    }
  }
  sp.cov_xx = static_cast<float>(Out[0][0]);
  sp.cov_xy = static_cast<float>(Out[0][1]);
  sp.cov_xz = static_cast<float>(Out[0][2]);
  sp.cov_yy = static_cast<float>(Out[1][1]);
  sp.cov_yz = static_cast<float>(Out[1][2]);
  sp.cov_zz = static_cast<float>(Out[2][2]);
}

}  // namespace muon::recon
