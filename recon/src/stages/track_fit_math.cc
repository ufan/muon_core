#include "muon/recon/track_fit_math.hh"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string_view>

#include "muon/edm/ids.hh"

namespace muon::recon {

using namespace muon::edm;

namespace {

constexpr double kHalfPi = 0.5 * kPi;

std::size_t Popcount64(std::uint64_t mask) noexcept {
#if defined(__GNUC__) || defined(__clang__)
  return static_cast<std::size_t>(__builtin_popcountll(mask));
#else
  std::size_t c = 0U;
  while (mask != 0ULL) {
    c += static_cast<std::size_t>(mask & 1ULL);
    mask >>= 1U;
  }
  return c;
#endif
}

std::uint64_t LayerBitFor(const SpacePoint& p) noexcept {
  // Reserve bits 0..15 for planar strip layers and map TPC drift Z-rows into bits 16..63 so
  // hybrid planar + TPC configurations never collide in layer bitmasks.
  if (p.subdet_kind == static_cast<std::uint8_t>(SubdetKind::kTpcPad)) {
    const std::int64_t raw = static_cast<std::int64_t>(std::llround(p.z_mm / 4.0));
    const std::uint64_t bucket = static_cast<std::uint64_t>((raw % 48LL + 48LL) % 48LL);
    return 1ULL << (16U + static_cast<unsigned>(bucket));
  }
  if (p.layer >= 0 && p.layer < 16) {
    return 1ULL << static_cast<unsigned>(p.layer);
  }
  return 1ULL << 63U;
}

void LayerBroadeningTerms(const SpacePoint& p,
                          const TrackFitOptions& opts,
                          bool enable_drift,
                          double& drift_var_per_k2_out,
                          double& mcs_var_out) noexcept {
  const bool is_planar =
      (p.subdet_kind == static_cast<std::uint8_t>(SubdetKind::kPlanarStrip));
  double c_drift = opts.drift_broadening_mm_per_slope;
  double s_mcs = opts.mcs_sigma_mm;
  if (opts.geometry != nullptr) {
    if (const auto* ch = opts.geometry->FindChamber(p.layer)) {
      if (ch->drift_broadening_mm_per_slope > 0.0) {
        c_drift = ch->drift_broadening_mm_per_slope;
      } else if (ch->drift_gap_mm > 0.0) {
        c_drift = 0.116 * ch->drift_gap_mm;
      }
      s_mcs = EffectiveMcsSigmaMm(*ch, opts.mcs_sigma_mm, opts.mcs_momentum_prior_gev);
    }
  }
  drift_var_per_k2_out = (enable_drift && opts.include_drift_angle_broadening && is_planar)
                             ? (c_drift * c_drift)
                             : 0.0;
  mcs_var_out = is_planar ? (s_mcs * s_mcs) : 0.0;
}

bool CheckMissingPlaneFiducial(const SpacePoint* const* pts,
                               std::size_t n_pts,
                               double x0,
                               double kx,
                               double y0,
                               double ky,
                               const TrackFitOptions& opts) noexcept {
  if (opts.geometry != nullptr) {
    for (std::size_t i = 0U; i < n_pts; ++i) {
      const SpacePoint* p = pts[i];
      if (p == nullptr) continue;
      if (p->subdet_kind != static_cast<std::uint8_t>(SubdetKind::kPlanarStrip)) continue;
      const double px = x0 + kx * p->z_mm;
      const double py = y0 + ky * p->z_mm;
      if (!std::isfinite(px) || !std::isfinite(py)) return false;
      if (const auto* ch = opts.geometry->FindChamber(p->layer)) {
        double lx = px;
        double ly = py;
        ChamberGlobalToLocalMm(*ch, px, py, lx, ly);
        if (!ch->apertures.fiducial.Contains(lx, ly)) {
          return false;
        }
      } else if (opts.fiducial_half_width_mm > 0.0 &&
                 (std::fabs(px) > opts.fiducial_half_width_mm ||
                  std::fabs(py) > opts.fiducial_half_width_mm)) {
        return false;
      }
    }
    return true;
  }
  if (opts.fiducial_half_width_mm > 0.0) {
    for (std::size_t i = 0U; i < n_pts; ++i) {
      const SpacePoint* p = pts[i];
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
  return true;
}

bool CheckLayerRequirements(std::size_t nx,
                            std::size_t ny,
                            const TrackFitOptions& opts,
                            bool& full_pass_out,
                            bool& single_missing_ok_out) noexcept {
  full_pass_out = (nx >= opts.min_layers_x && ny >= opts.min_layers_y);
  single_missing_ok_out =
      opts.allow_single_missing_plane && opts.min_layers_x >= 3U && opts.min_layers_y >= 3U &&
      ((nx >= opts.min_layers_x && ny >= opts.min_layers_y - 1U) ||
       (ny >= opts.min_layers_y && nx >= opts.min_layers_x - 1U));
  return full_pass_out || single_missing_ok_out;
}

// Solves A * x = b and computes A_inv = A^{-1} for a 4x4 symmetric positive-definite system
// via Gauss-Jordan elimination with partial pivoting on stack arrays.
bool SolveAndInvert4x4(const double a_in[4][4],
                       const double b_in[4],
                       double x_out[4],
                       double inv_out[4][4]) noexcept {
  double aug[4][9]{};
  for (int r = 0; r < 4; ++r) {
    for (int c = 0; c < 4; ++c) {
      aug[r][c] = a_in[r][c];
      aug[r][4 + c] = (r == c) ? 1.0 : 0.0;
    }
    aug[r][8] = b_in[r];
  }

  for (int col = 0; col < 4; ++col) {
    int piv = col;
    double max_abs = std::fabs(aug[col][col]);
    for (int r = col + 1; r < 4; ++r) {
      const double v = std::fabs(aug[r][col]);
      if (v > max_abs) {
        max_abs = v;
        piv = r;
      }
    }
    if (!std::isfinite(max_abs) || max_abs <= 1e-13) {
      return false;
    }
    if (piv != col) {
      for (int c = col; c < 9; ++c) {
        std::swap(aug[col][c], aug[piv][c]);
      }
    }
    const double inv_diag = 1.0 / aug[col][col];
    for (int c = col; c < 9; ++c) {
      aug[col][c] *= inv_diag;
    }
    for (int r = 0; r < 4; ++r) {
      if (r == col) continue;
      const double factor = aug[r][col];
      if (factor == 0.0) continue;
      for (int c = col; c < 9; ++c) {
        aug[r][c] -= factor * aug[col][c];
      }
    }
  }

  for (int r = 0; r < 4; ++r) {
    if (!std::isfinite(aug[r][8])) {
      return false;
    }
    x_out[r] = aug[r][8];
    for (int c = 0; c < 4; ++c) {
      if (!std::isfinite(aug[r][4 + c])) {
        return false;
      }
      inv_out[r][c] = aug[r][4 + c];
    }
  }
  return true;
}

bool Is1DMeasurement(const SpacePoint& p, double& alpha_out, double& sigma_out) noexcept {
  const bool single_x = (p.quality_flags & kSpacePointSingleAxisX) != 0U;
  const bool single_y = (p.quality_flags & kSpacePointSingleAxisY) != 0U;
  const bool proj_1d = (p.quality_flags & kSpacePoint1DProjected) != 0U;
  if (!proj_1d && !single_x && !single_y && p.cov_xx < 1e4f && p.cov_yy < 1e4f) {
    return false;
  }
  if (proj_1d) {
    alpha_out = static_cast<double>(p.meas_angle_rad);
    sigma_out = (p.meas_sigma_mm > 1e-3f) ? static_cast<double>(p.meas_sigma_mm) : 0.46;
    return true;
  }
  if (single_x || (p.cov_xx < 1e4f && p.cov_yy >= 1e4f)) {
    alpha_out = 0.0;
    sigma_out = std::sqrt(std::max(1e-4, static_cast<double>(p.cov_xx)));
    return true;
  }
  if (single_y || (p.cov_yy < 1e4f && p.cov_xx >= 1e4f)) {
    alpha_out = kHalfPi;
    sigma_out = std::sqrt(std::max(1e-4, static_cast<double>(p.cov_yy)));
    return true;
  }
  return false;
}

void BuildRotationMatrix3x3(const std::array<double, 3>& rot_deg, double R[3][3]) noexcept {
  std::array<double, 3> ex{1.0, 0.0, 0.0};
  std::array<double, 3> ey{0.0, 1.0, 0.0};
  std::array<double, 3> ez{0.0, 0.0, 1.0};
  const std::array<double, 3> zero{0.0, 0.0, 0.0};
  ApplyEulerRotationAndTranslation(rot_deg, zero, ex[0], ex[1], ex[2]);
  ApplyEulerRotationAndTranslation(rot_deg, zero, ey[0], ey[1], ey[2]);
  ApplyEulerRotationAndTranslation(rot_deg, zero, ez[0], ez[1], ez[2]);
  for (int r = 0; r < 3; ++r) {
    R[r][0] = ex[static_cast<std::size_t>(r)];
    R[r][1] = ey[static_cast<std::size_t>(r)];
    R[r][2] = ez[static_cast<std::size_t>(r)];
  }
}

}  // namespace

double ComputeSpacePointLineResidualMm(const SpacePoint& sp,
                                       double x0,
                                       double kx,
                                       double y0,
                                       double ky) noexcept {
  const double px = x0 + kx * sp.z_mm;
  const double py = y0 + ky * sp.z_mm;
  double alpha = 0.0;
  double sig = 0.46;
  if (Is1DMeasurement(sp, alpha, sig)) {
    const double ca = std::cos(alpha);
    const double sa = std::sin(alpha);
    return std::fabs(ca * (sp.x_mm - px) + sa * (sp.y_mm - py));
  }
  return std::hypot(sp.x_mm - px, sp.y_mm - py);
}

bool FitCoupled3dTrackFromPoints(const SpacePoint* const* pts,
                                 std::size_t n_pts,
                                 const TrackFitOptions& opts,
                                 Track& out) noexcept {
  if (pts == nullptr || n_pts < 2U) {
    return false;
  }

  std::uint64_t layers_x_mask = 0ULL;
  std::uint64_t layers_y_mask = 0ULL;
  double z_sum = 0.0;
  std::size_t valid_pts = 0U;
  const SpacePoint* first_pt = nullptr;

  for (std::size_t i = 0U; i < n_pts; ++i) {
    const SpacePoint* p = pts[i];
    if (p == nullptr) continue;
    double alpha = 0.0;
    double sig = 0.0;
    if (Is1DMeasurement(*p, alpha, sig)) {
      const double ca = std::fabs(std::cos(alpha));
      const double sa = std::fabs(std::sin(alpha));
      const std::uint64_t bit = LayerBitFor(*p);
      if (ca >= 0.5) layers_x_mask |= bit;
      if (sa >= 0.5) layers_y_mask |= bit;
    } else {
      const std::uint64_t bit = LayerBitFor(*p);
      if (p->cov_xx < 1e4f) layers_x_mask |= bit;
      if (p->cov_yy < 1e4f) layers_y_mask |= bit;
    }
    if (first_pt == nullptr) first_pt = p;
    z_sum += p->z_mm;
    ++valid_pts;
  }
  if (valid_pts < 2U || first_pt == nullptr) {
    return false;
  }

  const std::size_t nx = Popcount64(layers_x_mask);
  const std::size_t ny = Popcount64(layers_y_mask);
  bool full_pass = false;
  bool single_missing_ok = false;
  if (!CheckLayerRequirements(nx, ny, opts, full_pass, single_missing_ok)) {
    return false;
  }

  // Center Z around z_bar during 4x4 solve for optimal conditioning, then shift back to ref_z = 0.
  const double z_bar = z_sum / static_cast<double>(valid_pts);

  double tau[4] = {0.0, 0.0, 0.0, 0.0};  // [x_bar, kx, y_bar, ky]
  double cov_bar[4][4]{};
  std::size_t n_scalar_meas = 0U;

  // 2-pass iterative WLS: pass 0 uses nominal cov_xx/xy/yy; pass 1 adds slope-coupled
  // k^2*cov_zz and Micromegas 5 mm drift-gap inclined-track broadening (0.18 * k)^2 mm^2.
  for (int pass = 0; pass < 2; ++pass) {
    double M[4][4]{};
    double rhs[4]{};
    n_scalar_meas = 0U;
    const double kx_prev = (pass == 0) ? 0.0 : tau[1];
    const double ky_prev = (pass == 0) ? 0.0 : tau[3];

    for (std::size_t i = 0U; i < n_pts; ++i) {
      const SpacePoint* p = pts[i];
      if (p == nullptr) continue;
      const double dz = p->z_mm - z_bar;
      const double v_zz = std::max(0.0, static_cast<double>(p->cov_zz));
      double drift_coeff = 0.0;
      double mcs_var = 0.0;
      LayerBroadeningTerms(*p, opts, pass > 0, drift_coeff, mcs_var);

      double alpha = 0.0;
      double sig_1d = 0.46;
      if (Is1DMeasurement(*p, alpha, sig_1d)) {
        const double ca = std::cos(alpha);
        const double sa = std::sin(alpha);
        const double k_proj = ca * kx_prev + sa * ky_prev;
        const double var_u =
            std::max(1e-4, sig_1d * sig_1d + mcs_var + k_proj * k_proj * (v_zz + drift_coeff));
        const double wu = 1.0 / var_u;
        const double um = ca * p->x_mm + sa * p->y_mm;
        const double h[4] = {ca, ca * dz, sa, sa * dz};
        for (int r = 0; r < 4; ++r) {
          rhs[r] += wu * um * h[r];
          for (int c = 0; c < 4; ++c) {
            M[r][c] += wu * h[r] * h[c];
          }
        }
        ++n_scalar_meas;
      } else {
        double cxx = std::max(1e-4, static_cast<double>(p->cov_xx) + mcs_var);
        double cyy = std::max(1e-4, static_cast<double>(p->cov_yy) + mcs_var);
        double cxy = static_cast<double>(p->cov_xy);
        if (pass > 0) {
          const double cxz = static_cast<double>(p->cov_xz);
          const double cyz = static_cast<double>(p->cov_yz);
          cxx += kx_prev * kx_prev * (v_zz + drift_coeff) - 2.0 * kx_prev * cxz;
          cyy += ky_prev * ky_prev * (v_zz + drift_coeff) - 2.0 * ky_prev * cyz;
          cxy += kx_prev * ky_prev * v_zz - kx_prev * cyz - ky_prev * cxz;
          cxx = std::max(1e-4, cxx);
          cyy = std::max(1e-4, cyy);
        }
        double det = cxx * cyy - cxy * cxy;
        if (det <= 1e-9 * cxx * cyy) {
          cxy = 0.0;
          det = cxx * cyy;
        }
        const double inv_det = 1.0 / det;
        const double wxx = cyy * inv_det;
        const double wyy = cxx * inv_det;
        const double wxy = -cxy * inv_det;

        // Accumulate 2x4 block: h_x = [1, dz, 0, 0], h_y = [0, 0, 1, dz]
        const double dz2 = dz * dz;
        M[0][0] += wxx;
        M[0][1] += wxx * dz;
        M[1][0] += wxx * dz;
        M[1][1] += wxx * dz2;

        M[2][2] += wyy;
        M[2][3] += wyy * dz;
        M[3][2] += wyy * dz;
        M[3][3] += wyy * dz2;

        M[0][2] += wxy;
        M[0][3] += wxy * dz;
        M[1][2] += wxy * dz;
        M[1][3] += wxy * dz2;
        M[2][0] += wxy;
        M[3][0] += wxy * dz;
        M[2][1] += wxy * dz;
        M[3][1] += wxy * dz2;

        const double fx = wxx * p->x_mm + wxy * p->y_mm;
        const double fy = wxy * p->x_mm + wyy * p->y_mm;
        rhs[0] += fx;
        rhs[1] += fx * dz;
        rhs[2] += fy;
        rhs[3] += fy * dz;
        n_scalar_meas += 2U;
      }
    }

    if (n_scalar_meas < 4U) {
      return false;
    }
    if (!SolveAndInvert4x4(M, rhs, tau, cov_bar)) {
      return false;
    }
  }

  const double kx = tau[1];
  const double ky = tau[3];
  const double x0 = tau[0] - kx * z_bar;
  const double y0 = tau[2] - ky * z_bar;

  // Propagate 4x4 covariance from z_bar back to ref_z = 0:
  // [x0, kx, y0, ky]^T = J_shift * [x_bar, kx, y_bar, ky]^T
  // where x0 = x_bar - z_bar * kx, y0 = y_bar - z_bar * ky.
  double J[4][4] = {
      {1.0, -z_bar, 0.0, 0.0},
      {0.0, 1.0, 0.0, 0.0},
      {0.0, 0.0, 1.0, -z_bar},
      {0.0, 0.0, 0.0, 1.0},
  };
  double JC[4][4]{};
  double cov0[4][4]{};
  for (int r = 0; r < 4; ++r) {
    for (int c = 0; c < 4; ++c) {
      for (int k = 0; k < 4; ++k) {
        JC[r][c] += J[r][k] * cov_bar[k][c];
      }
    }
  }
  for (int r = 0; r < 4; ++r) {
    for (int c = 0; c < 4; ++c) {
      for (int k = 0; k < 4; ++k) {
        cov0[r][c] += JC[r][k] * J[c][k];
      }
    }
  }

  // Evaluate exact chi2, projection-decomposed RMSE (x, y), and R^2.
  double rss_x = 0.0;
  double rss_y = 0.0;
  double cnt_x = 0.0;
  double cnt_y = 0.0;
  double w_x_sum = 0.0, wx_mean_num = 0.0;
  double w_y_sum = 0.0, wy_mean_num = 0.0;
  double chi2 = 0.0;

  for (std::size_t i = 0U; i < n_pts; ++i) {
    const SpacePoint* p = pts[i];
    if (p == nullptr) continue;
    const double px = x0 + kx * p->z_mm;
    const double py = y0 + ky * p->z_mm;
    const double v_zz = std::max(0.0, static_cast<double>(p->cov_zz));
    double drift_coeff = 0.0;
    double mcs_var = 0.0;
    LayerBroadeningTerms(*p, opts, true, drift_coeff, mcs_var);

    double alpha = 0.0;
    double sig_1d = 0.46;
    if (Is1DMeasurement(*p, alpha, sig_1d)) {
      const double ca = std::cos(alpha);
      const double sa = std::sin(alpha);
      const double ru = (ca * p->x_mm + sa * p->y_mm) - (ca * px + sa * py);
      const double k_proj = ca * kx + sa * ky;
      const double var_u =
          std::max(1e-4, sig_1d * sig_1d + mcs_var + k_proj * k_proj * (v_zz + drift_coeff));
      chi2 += (ru * ru) / var_u;
      if (std::fabs(ca) >= std::fabs(sa)) {
        rss_x += ru * ru;
        cnt_x += 1.0;
        const double w = 1.0 / var_u;
        w_x_sum += w;
        wx_mean_num += w * (ca * p->x_mm + sa * p->y_mm);
      } else {
        rss_y += ru * ru;
        cnt_y += 1.0;
        const double w = 1.0 / var_u;
        w_y_sum += w;
        wy_mean_num += w * (ca * p->x_mm + sa * p->y_mm);
      }
    } else {
      const double rx = p->x_mm - px;
      const double ry = p->y_mm - py;
      rss_x += rx * rx;
      rss_y += ry * ry;
      cnt_x += 1.0;
      cnt_y += 1.0;

      const double cxz = static_cast<double>(p->cov_xz);
      const double cyz = static_cast<double>(p->cov_yz);
      const double cxx = std::max(
          1e-4, static_cast<double>(p->cov_xx) + mcs_var + kx * kx * (v_zz + drift_coeff) -
                    2.0 * kx * cxz);
      const double cyy = std::max(
          1e-4, static_cast<double>(p->cov_yy) + mcs_var + ky * ky * (v_zz + drift_coeff) -
                    2.0 * ky * cyz);
      double cxy = static_cast<double>(p->cov_xy) + kx * ky * v_zz - kx * cyz - ky * cxz;
      double det = cxx * cyy - cxy * cxy;
      if (det <= 1e-9 * cxx * cyy) {
        cxy = 0.0;
        det = cxx * cyy;
      }
      const double inv_det = 1.0 / det;
      chi2 += (cyy * rx * rx - 2.0 * cxy * rx * ry + cxx * ry * ry) * inv_det;
      w_x_sum += 1.0 / cxx;
      wx_mean_num += p->x_mm / cxx;
      w_y_sum += 1.0 / cyy;
      wy_mean_num += p->y_mm / cyy;
    }
  }

  const double rmse_x = (cnt_x > 0.0) ? std::sqrt(rss_x / cnt_x) : 0.0;
  const double rmse_y = (cnt_y > 0.0) ? std::sqrt(rss_y / cnt_y) : 0.0;
  const double rmse_tot = std::hypot(rmse_x, rmse_y);
  if (!std::isfinite(rmse_tot) || (opts.max_rmse_mm > 0.0 && rmse_tot > opts.max_rmse_mm)) {
    return false;
  }
  if (full_pass && opts.max_chi2_full_plane > 0.0 && chi2 > opts.max_chi2_full_plane) {
    return false;
  }
  if (!full_pass && single_missing_ok && opts.max_chi2_missing_plane > 0.0 &&
      chi2 > opts.max_chi2_missing_plane) {
    return false;
  }

  if (!full_pass && single_missing_ok &&
      !CheckMissingPlaneFiducial(pts, n_pts, x0, kx, y0, ky, opts)) {
    return false;
  }

  double tss_x = 0.0, wrss_x = 0.0;
  double tss_y = 0.0, wrss_y = 0.0;
  const double mx = (w_x_sum > 0.0) ? (wx_mean_num / w_x_sum) : 0.0;
  const double my = (w_y_sum > 0.0) ? (wy_mean_num / w_y_sum) : 0.0;
  for (std::size_t i = 0U; i < n_pts; ++i) {
    const SpacePoint* p = pts[i];
    if (p == nullptr) continue;
    double alpha = 0.0, sig_1d = 0.46;
    if (!Is1DMeasurement(*p, alpha, sig_1d)) {
      const double wx = 1.0 / std::max(1e-4, static_cast<double>(p->cov_xx));
      const double wy = 1.0 / std::max(1e-4, static_cast<double>(p->cov_yy));
      const double rx = p->x_mm - (x0 + kx * p->z_mm);
      const double ry = p->y_mm - (y0 + ky * p->z_mm);
      wrss_x += wx * rx * rx;
      tss_x += wx * (p->x_mm - mx) * (p->x_mm - mx);
      wrss_y += wy * ry * ry;
      tss_y += wy * (p->y_mm - my) * (p->y_mm - my);
    }
  }

  out = Track{};
  out.event_key = first_pt->event_key;
  out.trigger_id = first_pt->trigger_id;
  out.t0_ns = first_pt->time_ns;
  out.ref_z_mm = 0.0;
  out.x0_mm = x0;
  out.y0_mm = y0;
  out.kx = kx;
  out.ky = ky;
  const double norm = std::sqrt(kx * kx + ky * ky + 1.0);
  out.dir_x = static_cast<float>(kx / norm);
  out.dir_y = static_cast<float>(ky / norm);
  out.dir_z = static_cast<float>(1.0 / norm);
  out.cov_x0_x0 = std::max(0.0, cov0[0][0]);
  out.cov_kx_kx = std::max(0.0, cov0[1][1]);
  out.cov_y0_y0 = std::max(0.0, cov0[2][2]);
  out.cov_ky_ky = std::max(0.0, cov0[3][3]);
  out.cov_x0_kx = cov0[0][1];
  out.cov_y0_ky = cov0[2][3];
  out.cov_x0_y0 = static_cast<float>(cov0[0][2]);
  out.cov_kx_ky = static_cast<float>(cov0[1][3]);
  out.cov_x0_ky = static_cast<float>(cov0[0][3]);
  out.cov_y0_kx = static_cast<float>(cov0[2][1]);
  out.rmse_x_mm = rmse_x;
  out.rmse_y_mm = rmse_y;
  out.r2_x = (tss_x > 1e-12) ? std::max(0.0, 1.0 - wrss_x / tss_x) : 1.0;
  out.r2_y = (tss_y > 1e-12) ? std::max(0.0, 1.0 - wrss_y / tss_y) : 1.0;
  out.chi2 = chi2;
  out.ndf = static_cast<std::uint16_t>((n_scalar_meas > 4U) ? (n_scalar_meas - 4U) : 1U);
  out.theta_deg = std::atan(std::hypot(kx, ky)) * (180.0 / kPi);
  out.phi_deg = std::atan2(ky, kx) * (180.0 / kPi);
  out.n_spacepoints = static_cast<std::uint16_t>(valid_pts);
  out.n_layers_x = static_cast<std::uint16_t>(nx);
  out.n_layers_y = static_cast<std::uint16_t>(ny);
  out.quality_flags = full_pass ? kTrackQualityFullPlane : kTrackMissingPlane;
  out.frame_id = opts.frame_id;
  return true;
}

bool FitDecoupled2dTrackFromPoints(const SpacePoint* const* pts,
                                   std::size_t n_pts,
                                   const TrackFitOptions& opts,
                                   Track& out) noexcept {
  if (pts == nullptr || n_pts < 2U) {
    return false;
  }

  std::uint64_t layers_x_mask = 0ULL;
  std::uint64_t layers_y_mask = 0ULL;
  double sw_x = 0.0, swz_x = 0.0, swv_x = 0.0;
  double sw_y = 0.0, swz_y = 0.0, swv_y = 0.0;
  std::size_t cnt_x = 0U, cnt_y = 0U, valid_pts = 0U;
  const SpacePoint* first_pt = nullptr;

  auto point_has_x = [](const SpacePoint& p) noexcept -> bool {
    if ((p.quality_flags & kSpacePointSingleAxisY) != 0U) return false;
    if ((p.quality_flags & kSpacePoint1DProjected) != 0U) {
      return (p.quality_flags & kSpacePointSingleAxisX) != 0U;
    }
    return p.cov_xx < 1e4f;
  };
  auto point_has_y = [](const SpacePoint& p) noexcept -> bool {
    if ((p.quality_flags & kSpacePointSingleAxisX) != 0U) return false;
    if ((p.quality_flags & kSpacePoint1DProjected) != 0U) {
      return (p.quality_flags & kSpacePointSingleAxisY) != 0U;
    }
    return p.cov_yy < 1e4f;
  };
  auto eff_vx_for = [&](const SpacePoint& p, double slope_x, bool use_drift) noexcept -> double {
    double dv = 0.0, mv = 0.0;
    LayerBroadeningTerms(p, opts, use_drift, dv, mv);
    const double base_v = ((p.quality_flags & kSpacePoint1DProjected) != 0U && p.meas_sigma_mm > 0.0f)
                              ? (static_cast<double>(p.meas_sigma_mm) * static_cast<double>(p.meas_sigma_mm))
                              : ((p.cov_xx > 1e-4f) ? static_cast<double>(p.cov_xx) : 1.0);
    const double v = base_v + mv + slope_x * slope_x * (static_cast<double>(p.cov_zz) + dv);
    return std::max(1e-4, v);
  };
  auto eff_vy_for = [&](const SpacePoint& p, double slope_y, bool use_drift) noexcept -> double {
    double dv = 0.0, mv = 0.0;
    LayerBroadeningTerms(p, opts, use_drift, dv, mv);
    const double base_v = ((p.quality_flags & kSpacePoint1DProjected) != 0U && p.meas_sigma_mm > 0.0f)
                              ? (static_cast<double>(p.meas_sigma_mm) * static_cast<double>(p.meas_sigma_mm))
                              : ((p.cov_yy > 1e-4f) ? static_cast<double>(p.cov_yy) : 1.0);
    const double v = base_v + mv + slope_y * slope_y * (static_cast<double>(p.cov_zz) + dv);
    return std::max(1e-4, v);
  };

  for (std::size_t i = 0U; i < n_pts; ++i) {
    const SpacePoint* p = pts[i];
    if (p == nullptr) continue;
    if (first_pt == nullptr) first_pt = p;
    ++valid_pts;
    const bool has_x = point_has_x(*p);
    const bool has_y = point_has_y(*p);
    const std::uint64_t bit = LayerBitFor(*p);
    if (has_x) {
      const double w = 1.0 / eff_vx_for(*p, 0.0, false);
      sw_x += w;
      swz_x += w * p->z_mm;
      swv_x += w * p->x_mm;
      layers_x_mask |= bit;
      ++cnt_x;
    }
    if (has_y) {
      const double w = 1.0 / eff_vy_for(*p, 0.0, false);
      sw_y += w;
      swz_y += w * p->z_mm;
      swv_y += w * p->y_mm;
      layers_y_mask |= bit;
      ++cnt_y;
    }
  }

  if (cnt_x < 2U || cnt_y < 2U || sw_x <= 1e-12 || sw_y <= 1e-12 || first_pt == nullptr) {
    return false;
  }

  const std::size_t nx = Popcount64(layers_x_mask);
  const std::size_t ny = Popcount64(layers_y_mask);
  bool full_pass = false;
  bool single_missing_ok = false;
  if (!CheckLayerRequirements(nx, ny, opts, full_pass, single_missing_ok)) {
    return false;
  }

  double mzx = swz_x / sw_x;
  double mx = swv_x / sw_x;
  double mzy = swz_y / sw_y;
  double my = swv_y / sw_y;

  double swzz_x = 0.0, swzx_x = 0.0, swxx_x = 0.0;
  double swzz_y = 0.0, swzy_y = 0.0, swyy_y = 0.0;
  for (std::size_t i = 0U; i < n_pts; ++i) {
    const SpacePoint* p = pts[i];
    if (p == nullptr) continue;
    if (point_has_x(*p)) {
      const double w = 1.0 / eff_vx_for(*p, 0.0, false);
      const double dz = p->z_mm - mzx;
      const double dx = p->x_mm - mx;
      swzz_x += w * dz * dz;
      swzx_x += w * dz * dx;
      swxx_x += w * dx * dx;
    }
    if (point_has_y(*p)) {
      const double w = 1.0 / eff_vy_for(*p, 0.0, false);
      const double dz = p->z_mm - mzy;
      const double dy = p->y_mm - my;
      swzz_y += w * dz * dz;
      swzy_y += w * dz * dy;
      swyy_y += w * dy * dy;
    }
  }
  if (swzz_x <= 1e-9 || swzz_y <= 1e-9) {
    return false;
  }

  double kx = swzx_x / swzz_x;
  double x0 = mx - kx * mzx;
  double ky = swzy_y / swzz_y;
  double y0 = my - ky * mzy;

  // Pass 2: refine weights with drift-angle + cov_zz slope broadening.
  if (opts.include_drift_angle_broadening) {
    sw_x = swz_x = swv_x = sw_y = swz_y = swv_y = 0.0;
    for (std::size_t i = 0U; i < n_pts; ++i) {
      const SpacePoint* p = pts[i];
      if (p == nullptr) continue;
      if (point_has_x(*p)) {
        const double w = 1.0 / eff_vx_for(*p, kx, true);
        sw_x += w;
        swz_x += w * p->z_mm;
        swv_x += w * p->x_mm;
      }
      if (point_has_y(*p)) {
        const double w = 1.0 / eff_vy_for(*p, ky, true);
        sw_y += w;
        swz_y += w * p->z_mm;
        swv_y += w * p->y_mm;
      }
    }
    if (sw_x > 1e-12 && sw_y > 1e-12) {
      mzx = swz_x / sw_x;
      mx = swv_x / sw_x;
      mzy = swz_y / sw_y;
      my = swv_y / sw_y;
      swzz_x = swzx_x = swxx_x = swzz_y = swzy_y = swyy_y = 0.0;
      for (std::size_t i = 0U; i < n_pts; ++i) {
        const SpacePoint* p = pts[i];
        if (p == nullptr) continue;
        if (point_has_x(*p)) {
          const double w = 1.0 / eff_vx_for(*p, kx, true);
          const double dz = p->z_mm - mzx;
          const double dx = p->x_mm - mx;
          swzz_x += w * dz * dz;
          swzx_x += w * dz * dx;
          swxx_x += w * dx * dx;
        }
        if (point_has_y(*p)) {
          const double w = 1.0 / eff_vy_for(*p, ky, true);
          const double dz = p->z_mm - mzy;
          const double dy = p->y_mm - my;
          swzz_y += w * dz * dz;
          swzy_y += w * dz * dy;
          swyy_y += w * dy * dy;
        }
      }
      if (swzz_x > 1e-9 && swzz_y > 1e-9) {
        kx = swzx_x / swzz_x;
        x0 = mx - kx * mzx;
        ky = swzy_y / swzz_y;
        y0 = my - ky * mzy;
      }
    }
  }

  double rss_x = 0.0, chi2_x = 0.0;
  double rss_y = 0.0, chi2_y = 0.0;
  for (std::size_t i = 0U; i < n_pts; ++i) {
    const SpacePoint* p = pts[i];
    if (p == nullptr) continue;
    if (point_has_x(*p)) {
      const double w = 1.0 / eff_vx_for(*p, kx, true);
      const double ex = p->x_mm - (x0 + kx * p->z_mm);
      rss_x += ex * ex;
      chi2_x += w * ex * ex;
    }
    if (point_has_y(*p)) {
      const double w = 1.0 / eff_vy_for(*p, ky, true);
      const double ey = p->y_mm - (y0 + ky * p->z_mm);
      rss_y += ey * ey;
      chi2_y += w * ey * ey;
    }
  }

  const double rmse_x = std::sqrt(rss_x / static_cast<double>(cnt_x));
  const double rmse_y = std::sqrt(rss_y / static_cast<double>(cnt_y));
  const double rmse_tot = std::hypot(rmse_x, rmse_y);
  if (opts.max_rmse_mm > 0.0 && rmse_tot > opts.max_rmse_mm) {
    return false;
  }
  if (full_pass && opts.max_chi2_full_plane > 0.0 && (chi2_x + chi2_y) > opts.max_chi2_full_plane) {
    return false;
  }
  if (!full_pass && single_missing_ok && opts.max_chi2_missing_plane > 0.0 &&
      (chi2_x + chi2_y) > opts.max_chi2_missing_plane) {
    return false;
  }
  if (!full_pass && single_missing_ok &&
      !CheckMissingPlaneFiducial(pts, n_pts, x0, kx, y0, ky, opts)) {
    return false;
  }

  out = Track{};
  out.event_key = first_pt->event_key;
  out.trigger_id = first_pt->trigger_id;
  out.t0_ns = first_pt->time_ns;
  out.ref_z_mm = 0.0;
  out.x0_mm = x0;
  out.y0_mm = y0;
  out.kx = kx;
  out.ky = ky;
  const double norm = std::sqrt(kx * kx + ky * ky + 1.0);
  out.dir_x = static_cast<float>(kx / norm);
  out.dir_y = static_cast<float>(ky / norm);
  out.dir_z = static_cast<float>(1.0 / norm);
  out.cov_kx_kx = 1.0 / swzz_x;
  out.cov_x0_x0 = (1.0 / sw_x) + (mzx * mzx) / swzz_x;
  out.cov_x0_kx = -mzx / swzz_x;
  out.cov_ky_ky = 1.0 / swzz_y;
  out.cov_y0_y0 = (1.0 / sw_y) + (mzy * mzy) / swzz_y;
  out.cov_y0_ky = -mzy / swzz_y;
  out.rmse_x_mm = rmse_x;
  out.rmse_y_mm = rmse_y;
  out.r2_x = (swxx_x > 1e-12) ? std::max(0.0, 1.0 - chi2_x / swxx_x) : 1.0;
  out.r2_y = (swyy_y > 1e-12) ? std::max(0.0, 1.0 - chi2_y / swyy_y) : 1.0;
  out.chi2 = chi2_x + chi2_y;
  const std::size_t n_meas = cnt_x + cnt_y;
  out.ndf = static_cast<std::uint16_t>((n_meas > 4U) ? (n_meas - 4U) : 1U);
  out.theta_deg = std::atan(std::hypot(kx, ky)) * (180.0 / kPi);
  out.phi_deg = std::atan2(ky, kx) * (180.0 / kPi);
  out.n_spacepoints = static_cast<std::uint16_t>(valid_pts);
  out.n_layers_x = static_cast<std::uint16_t>(nx);
  out.n_layers_y = static_cast<std::uint16_t>(ny);
  out.quality_flags = full_pass ? kTrackQualityFullPlane : kTrackMissingPlane;
  out.frame_id = opts.frame_id;
  return true;
}

void RotateDirectionEulerDeg(const std::array<double, 3>& rot_deg,
                             double& dx,
                             double& dy,
                             double& dz) noexcept {
  const std::array<double, 3> zero{0.0, 0.0, 0.0};
  ApplyEulerRotationAndTranslation(rot_deg, zero, dx, dy, dz);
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
  double R[3][3]{};
  BuildRotationMatrix3x3(rot_deg, R);
  const double r_flat[9] = {
      R[0][0], R[0][1], R[0][2],
      R[1][0], R[1][1], R[1][2],
      R[2][0], R[2][1], R[2][2],
  };
  RotateCovarianceMatrix(r_flat, sp);
}

void ApplyMatrixAndTranslation(const double r[9],
                               const std::array<double, 3>& origin_mm,
                               double& x,
                               double& y,
                               double& z) noexcept {
  const double nx = r[0] * x + r[1] * y + r[2] * z + origin_mm[0];
  const double ny = r[3] * x + r[4] * y + r[5] * z + origin_mm[1];
  const double nz = r[6] * x + r[7] * y + r[8] * z + origin_mm[2];
  x = nx;
  y = ny;
  z = nz;
}

void RotateCovarianceMatrix(const double r[9], SpacePoint& sp) noexcept {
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
        T[i][j] += r[i * 3 + k] * S[k][j];
      }
    }
  }
  for (int i = 0; i < 3; ++i) {
    for (int j = 0; j < 3; ++j) {
      for (int k = 0; k < 3; ++k) {
        Out[i][j] += T[i][k] * r[j * 3 + k];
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

void TransformTrackWithMatrixImpl(const double R[3][3],
                                  const std::array<double, 3>& origin_mm,
                                  Track& tr,
                                  std::uint8_t target_frame_id,
                                  bool non_identity_rot) noexcept {
  double dx = static_cast<double>(tr.dir_x);
  double dy = static_cast<double>(tr.dir_y);
  double dz = static_cast<double>(tr.dir_z);
  const double existing_norm = std::sqrt(dx * dx + dy * dy + dz * dz);
  if (existing_norm <= 1e-6) {
    const double n0 = std::sqrt(tr.kx * tr.kx + tr.ky * tr.ky + 1.0);
    dx = tr.kx / n0;
    dy = tr.ky / n0;
    dz = 1.0 / n0;
  } else {
    dx /= existing_norm;
    dy /= existing_norm;
    dz /= existing_norm;
  }

  const double r_flat[9] = {
      R[0][0], R[0][1], R[0][2],
      R[1][0], R[1][1], R[1][2],
      R[2][0], R[2][1], R[2][2],
  };
  double ax = tr.x0_mm;
  double ay = tr.y0_mm;
  double az = tr.ref_z_mm;
  ApplyMatrixAndTranslation(r_flat, origin_mm, ax, ay, az);
  const std::array<double, 3> zero{0.0, 0.0, 0.0};
  ApplyMatrixAndTranslation(r_flat, zero, dx, dy, dz);

  const double dnorm = std::sqrt(dx * dx + dy * dy + dz * dz);
  if (dnorm > 1e-12) {
    dx /= dnorm;
    dy /= dnorm;
    dz /= dnorm;
  }
  tr.dir_x = static_cast<float>(dx);
  tr.dir_y = static_cast<float>(dy);
  tr.dir_z = static_cast<float>(dz);

  tr.theta_deg = std::acos(std::clamp(dz, -1.0, 1.0)) * (180.0 / kPi);
  tr.phi_deg = std::atan2(dy, dx) * (180.0 / kPi);

  if (std::fabs(dz) > 1e-4) {
    const double new_kx = dx / dz;
    const double new_ky = dy / dz;
    const bool project_to_z0 = (std::fabs(az / dz) < 1.0e5);
    const double new_ref_z = project_to_z0 ? 0.0 : az;
    const double new_x0 = project_to_z0 ? (ax - new_kx * az) : ax;
    const double new_y0 = project_to_z0 ? (ay - new_ky * az) : ay;

    if (non_identity_rot || new_ref_z != tr.ref_z_mm) {
      const double u_x = R[0][0] * tr.kx + R[0][1] * tr.ky + R[0][2];
      const double u_y = R[1][0] * tr.kx + R[1][1] * tr.ky + R[1][2];
      const double u_z = R[2][0] * tr.kx + R[2][1] * tr.ky + R[2][2];
      if (std::fabs(u_z) > 1e-4) {
        const double inv_uz = 1.0 / u_z;
        const double inv_uz2 = inv_uz * inv_uz;
        const double dkx_dkx = (R[0][0] * u_z - u_x * R[2][0]) * inv_uz2;
        const double dkx_dky = (R[0][1] * u_z - u_x * R[2][1]) * inv_uz2;
        const double dky_dkx = (R[1][0] * u_z - u_y * R[2][0]) * inv_uz2;
        const double dky_dky = (R[1][1] * u_z - u_y * R[2][1]) * inv_uz2;

        const double z_shift = project_to_z0 ? az : 0.0;
        double J[4][4]{};
        J[0][0] = R[0][0] - (project_to_z0 ? new_kx * R[2][0] : 0.0);
        J[0][1] = -z_shift * dkx_dkx;
        J[0][2] = R[0][1] - (project_to_z0 ? new_kx * R[2][1] : 0.0);
        J[0][3] = -z_shift * dkx_dky;
        J[1][1] = dkx_dkx;
        J[1][3] = dkx_dky;
        J[2][0] = R[1][0] - (project_to_z0 ? new_ky * R[2][0] : 0.0);
        J[2][1] = -z_shift * dky_dkx;
        J[2][2] = R[1][1] - (project_to_z0 ? new_ky * R[2][1] : 0.0);
        J[2][3] = -z_shift * dky_dky;
        J[3][1] = dky_dkx;
        J[3][3] = dky_dky;

        const double C_in[4][4] = {
            {tr.cov_x0_x0, tr.cov_x0_kx, tr.cov_x0_y0, tr.cov_x0_ky},
            {tr.cov_x0_kx, tr.cov_kx_kx, tr.cov_y0_kx, tr.cov_kx_ky},
            {tr.cov_x0_y0, tr.cov_y0_kx, tr.cov_y0_y0, tr.cov_y0_ky},
            {tr.cov_x0_ky, tr.cov_kx_ky, tr.cov_y0_ky, tr.cov_ky_ky},
        };
        double JC[4][4]{};
        double C_out[4][4]{};
        for (int r = 0; r < 4; ++r) {
          for (int c = 0; c < 4; ++c) {
            for (int k = 0; k < 4; ++k) {
              JC[r][c] += J[r][k] * C_in[k][c];
            }
          }
        }
        for (int r = 0; r < 4; ++r) {
          for (int c = 0; c < 4; ++c) {
            for (int k = 0; k < 4; ++k) {
              C_out[r][c] += JC[r][k] * J[c][k];
            }
          }
        }
        tr.cov_x0_x0 = std::max(0.0, C_out[0][0]);
        tr.cov_kx_kx = std::max(0.0, C_out[1][1]);
        tr.cov_y0_y0 = std::max(0.0, C_out[2][2]);
        tr.cov_ky_ky = std::max(0.0, C_out[3][3]);
        tr.cov_x0_kx = C_out[0][1];
        tr.cov_y0_ky = C_out[2][3];
        tr.cov_x0_y0 = static_cast<float>(C_out[0][2]);
        tr.cov_kx_ky = static_cast<float>(C_out[1][3]);
        tr.cov_x0_ky = static_cast<float>(C_out[0][3]);
        tr.cov_y0_kx = static_cast<float>(C_out[2][1]);
      }
    }

    tr.kx = new_kx;
    tr.ky = new_ky;
    tr.x0_mm = new_x0;
    tr.y0_mm = new_y0;
    tr.ref_z_mm = new_ref_z;
  } else {
    tr.x0_mm = ax;
    tr.y0_mm = ay;
    tr.ref_z_mm = az;
    const double signed_eps = (dz < 0.0) ? -1e-4 : 1e-4;
    tr.kx = dx / signed_eps;
    tr.ky = dy / signed_eps;
  }
  tr.frame_id = target_frame_id;
}

void TransformTrackMatrixToWorldFrame(const double r[9],
                                      const std::array<double, 3>& origin_mm,
                                      Track& tr,
                                      std::uint8_t target_frame_id) noexcept {
  const double R[3][3] = {
      {r[0], r[1], r[2]},
      {r[3], r[4], r[5]},
      {r[6], r[7], r[8]},
  };
  const bool non_id =
      (std::fabs(r[0] - 1.0) > 1e-12 || std::fabs(r[4] - 1.0) > 1e-12 ||
       std::fabs(r[8] - 1.0) > 1e-12 || std::fabs(r[1]) > 1e-12 || std::fabs(r[2]) > 1e-12 ||
       std::fabs(r[3]) > 1e-12 || std::fabs(r[5]) > 1e-12 || std::fabs(r[6]) > 1e-12 ||
       std::fabs(r[7]) > 1e-12);
  TransformTrackWithMatrixImpl(R, origin_mm, tr, target_frame_id, non_id);
}

void TransformTrackToWorldFrame(const std::array<double, 3>& rot_deg,
                                const std::array<double, 3>& origin_mm,
                                Track& tr,
                                std::uint8_t target_frame_id) noexcept {
  double R[3][3]{};
  BuildRotationMatrix3x3(rot_deg, R);
  const bool non_id = (rot_deg[0] != 0.0 || rot_deg[1] != 0.0 || rot_deg[2] != 0.0);
  TransformTrackWithMatrixImpl(R, origin_mm, tr, target_frame_id, non_id);
}

void ChamberRotation3x3(const muon::conditions::v3::PlanarEffectiveChamber& ch,
                         std::array<double, 9>& r_out) noexcept {
  if (ch.dtheta_x_rad == 0.0 && ch.dtheta_y_rad == 0.0 && ch.dphi_z_rad == 0.0) {
    r_out = {{1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0}};
    return;
  }
  if (ch.dtheta_x_rad == 0.0 && ch.dtheta_y_rad == 0.0) {
    const double c = std::cos(ch.dphi_z_rad);
    const double s = std::sin(ch.dphi_z_rad);
    r_out = {{c, -s, 0.0, s, c, 0.0, 0.0, 0.0, 1.0}};
    return;
  }
  // Compose R = R_z(dphi_z) * R_y(dtheta_y) * R_x(dtheta_x).
  const double cx = std::cos(ch.dtheta_x_rad), sx = std::sin(ch.dtheta_x_rad);
  const double cy = std::cos(ch.dtheta_y_rad), sy = std::sin(ch.dtheta_y_rad);
  const double cz = std::cos(ch.dphi_z_rad), sz = std::sin(ch.dphi_z_rad);
  r_out = {{
      cz * cy,
      cz * sy * sx - sz * cx,
      cz * sy * cx + sz * sx,
      sz * cy,
      sz * sy * sx + cz * cx,
      sz * sy * cx - cz * sx,
      -sy,
      cy * sx,
      cy * cx,
  }};
}

void ChamberGlobalToLocalMm(const muon::conditions::v3::PlanarEffectiveChamber& ch,
                            double det_x_mm,
                            double det_y_mm,
                            double& local_x_mm,
                            double& local_y_mm) noexcept {
  std::array<double, 9> r{};
  ChamberRotation3x3(ch, r);
  const double dx = det_x_mm - ch.dx_mm - r[2] * ch.z_center_mm;
  const double dy = det_y_mm - ch.dy_mm - r[5] * ch.z_center_mm;
  const double det2 = r[0] * r[4] - r[1] * r[3];
  if (std::fabs(det2) > 1e-12) {
    local_x_mm = (r[4] * dx - r[1] * dy) / det2;
    local_y_mm = (-r[3] * dx + r[0] * dy) / det2;
  } else {
    local_x_mm = r[0] * dx + r[3] * dy;
    local_y_mm = r[1] * dx + r[4] * dy;
  }
}

double ChamberPlaneMeasurementAngleRad(const muon::conditions::v3::PlanarEffectiveChamber& ch,
                                       char axis) noexcept {
  std::array<double, 9> r{};
  ChamberRotation3x3(ch, r);
  const bool is_y = (axis == 'Y' || axis == 'y');
  if (is_y) {
    const double nx = -r[3];
    const double ny = r[0];
    return (nx == 0.0 && ny == 0.0) ? (0.5 * kPi) : std::atan2(ny, nx);
  }
  const double nx = r[4];
  const double ny = -r[1];
  return (nx == 0.0 && ny == 0.0) ? 0.0 : std::atan2(ny, nx);
}

double ChamberStripToLocalMm(const muon::conditions::v3::PlanarEffectiveChamber& ch,
                             char axis,
                             double strip) noexcept {
  const char up = static_cast<char>(std::toupper(static_cast<unsigned char>(axis)));
  const char vbuf[2]{up, '\0'};
  const auto* vw = ch.FindView(std::string_view(vbuf, 1U));
  if (vw == nullptr) {
    return strip;
  }
  const double u = vw->StripToLocalCoordMm(strip);
  // Undo chamber alignment dphi_z_rad to obtain nominal chamber-local orientation (cos 0/180 or sin 90/270).
  const double nom_angle_rad = vw->angle_rad - ch.dphi_z_rad;
  if (up == 'Y') {
    return u * std::sin(nom_angle_rad);
  }
  return u * std::cos(nom_angle_rad);
}

double EffectiveMcsSigmaMm(const muon::conditions::v3::PlanarEffectiveChamber& ch,
                           double default_mcs_sigma_mm,
                           double mcs_momentum_prior_gev) noexcept {
  const auto* vx = ch.FindView("X");
  double base_mcs = default_mcs_sigma_mm;
  if (vx != nullptr && std::fabs(vx->pitch_mm - 0.4) < 0.05 && vx->n_channels == 384U &&
      std::fabs(default_mcs_sigma_mm - 0.15) < 1e-6) {
    base_mcs = 0.05;
  }
  if (ch.x_over_x0.has_value() && *ch.x_over_x0 > 0.0 && mcs_momentum_prior_gev > 0.0) {
    return base_mcs * (3.0 / mcs_momentum_prior_gev) * std::sqrt(*ch.x_over_x0 / 0.01);
  }
  return base_mcs;
}

}  // namespace muon::recon
