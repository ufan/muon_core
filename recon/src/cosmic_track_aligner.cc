#include "muon/recon/cosmic_track_aligner.hh"
#include "muon/recon/track_fit_math.hh"

#include <Eigen/Dense>

#include <algorithm>
#include <cmath>
#include <limits>
#include <sstream>
#include <vector>

namespace muon::recon {
namespace {

struct SampleLineFit {
  double x0{0.0};
  double kx{0.0};
  double y0{0.0};
  double ky{0.0};
  double rms_tot{0.0};
  bool ok{false};
};

void TransformPoint2D(double x_raw,
                      double y_raw,
                      double dx,
                      double dy,
                      double dphi,
                      double& x_out,
                      double& y_out) noexcept {
  const double c = std::cos(dphi);
  const double s = std::sin(dphi);
  x_out = c * x_raw - s * y_raw + dx;
  y_out = s * x_raw + c * y_raw + dy;
}

SampleLineFit FitSampleTrack(const AlignmentTrackSample& s,
                             const std::vector<double>& dx,
                             const std::vector<double>& dy,
                             const std::vector<double>& dz,
                             const std::vector<double>& dphi,
                             std::size_t n_layers,
                             const std::vector<bool>* is_dut = nullptr) noexcept {
  SampleLineFit out{};
  const std::size_t m = s.layers.size();
  const std::size_t min_fit_layers = (is_dut != nullptr) ? 2U : 3U;
  if (m < min_fit_layers || s.x_mm.size() != m || s.y_mm.size() != m || s.z_mm.size() != m) {
    return out;
  }

  double swx = 0.0, swzx = 0.0, swvx = 0.0;
  double swy = 0.0, swzy = 0.0, swvy = 0.0;
  std::size_t valid = 0U;
  for (std::size_t k = 0U; k < m; ++k) {
    const int l = s.layers[k];
    if (l < 0 || static_cast<std::size_t>(l) >= n_layers) continue;
    if (is_dut != nullptr && (*is_dut)[static_cast<std::size_t>(l)]) continue;
    double xc = 0.0, yc = 0.0;
    TransformPoint2D(s.x_mm[k], s.y_mm[k], dx[static_cast<std::size_t>(l)],
                     dy[static_cast<std::size_t>(l)], dphi[static_cast<std::size_t>(l)], xc, yc);
    const double sx =
        (k < s.sigma_x_mm.size()) ? std::max(0.05, s.sigma_x_mm[k]) : 0.5;
    const double sy =
        (k < s.sigma_y_mm.size()) ? std::max(0.05, s.sigma_y_mm[k]) : 0.5;
    const double wx = 1.0 / (sx * sx);
    const double wy = 1.0 / (sy * sy);
    const double z = s.z_mm[k];
    swx += wx;
    swzx += wx * z;
    swvx += wx * xc;
    swy += wy;
    swzy += wy * z;
    swvy += wy * yc;
    ++valid;
  }
  if (valid < min_fit_layers || swx <= 1e-12 || swy <= 1e-12) {
    return out;
  }

  const double mzx = swzx / swx;
  const double mxc = swvx / swx;
  const double mzy = swzy / swy;
  const double myc = swvy / swy;

  double num_x = 0.0, den_x = 0.0, num_y = 0.0, den_y = 0.0;
  for (std::size_t k = 0U; k < m; ++k) {
    const int l = s.layers[k];
    if (l < 0 || static_cast<std::size_t>(l) >= n_layers) continue;
    if (is_dut != nullptr && (*is_dut)[static_cast<std::size_t>(l)]) continue;
    double xc = 0.0, yc = 0.0;
    TransformPoint2D(s.x_mm[k], s.y_mm[k], dx[static_cast<std::size_t>(l)],
                     dy[static_cast<std::size_t>(l)], dphi[static_cast<std::size_t>(l)], xc, yc);
    const double sx =
        (k < s.sigma_x_mm.size()) ? std::max(0.05, s.sigma_x_mm[k]) : 0.5;
    const double sy =
        (k < s.sigma_y_mm.size()) ? std::max(0.05, s.sigma_y_mm[k]) : 0.5;
    const double wx = 1.0 / (sx * sx);
    const double wy = 1.0 / (sy * sy);
    const double dzx = s.z_mm[k] - mzx;
    const double dzy = s.z_mm[k] - mzy;
    den_x += wx * dzx * dzx;
    num_x += wx * dzx * (xc - mxc);
    den_y += wy * dzy * dzy;
    num_y += wy * dzy * (yc - myc);
  }
  if (den_x <= 1e-6 || den_y <= 1e-6) {
    return out;
  }

  out.kx = num_x / den_x;
  out.x0 = mxc - out.kx * mzx;
  out.ky = num_y / den_y;
  out.y0 = myc - out.ky * mzy;

  double rss = 0.0;
  std::size_t eval_cnt = 0U;
  for (std::size_t k = 0U; k < m; ++k) {
    const int l = s.layers[k];
    if (l < 0 || static_cast<std::size_t>(l) >= n_layers) continue;
    if (is_dut != nullptr && !(*is_dut)[static_cast<std::size_t>(l)]) continue;
    double xc = 0.0, yc = 0.0;
    TransformPoint2D(s.x_mm[k], s.y_mm[k], dx[static_cast<std::size_t>(l)],
                     dy[static_cast<std::size_t>(l)], dphi[static_cast<std::size_t>(l)], xc, yc);
    const double zc = s.z_mm[k] + dz[static_cast<std::size_t>(l)];
    const double rx = xc - (out.x0 + out.kx * zc);
    const double ry = yc - (out.y0 + out.ky * zc);
    rss += rx * rx + ry * ry;
    ++eval_cnt;
  }
  if (eval_cnt == 0U) {
    return out;
  }
  out.rms_tot = std::sqrt(rss / static_cast<double>(2U * eval_cnt));
  out.ok = std::isfinite(out.rms_tot);
  return out;
}

}  // namespace

bool EvaluateAlignmentShadowCanary(CosmicAlignmentSolution& sol,
                                   const ShadowCanaryConfig& cfg) {
  auto& p = sol.payload;
  std::ostringstream reason;
  bool pass = true;

  if (p.tracks_used < cfg.min_tracks) {
    pass = false;
    reason << "insufficient_tracks(" << p.tracks_used << "<" << cfg.min_tracks << ");";
  }
  if (!p.converged) {
    pass = false;
    reason << "solver_not_converged;";
  }
  if (!std::isfinite(p.condition_number) || p.condition_number <= 0.0 ||
      p.condition_number > cfg.max_condition_number) {
    pass = false;
    reason << "ill_conditioned_hessian(" << p.condition_number << ");";
  }
  if (!std::isfinite(p.rms_residual_after_mm) || p.rms_residual_after_mm > cfg.max_rms_after_mm) {
    pass = false;
    reason << "rms_after_exceeds_limit(" << p.rms_residual_after_mm << "mm);";
  }
  if (p.rms_residual_after_mm > p.rms_residual_before_mm + cfg.max_rms_regression_mm) {
    pass = false;
    reason << "rms_regressed(" << p.rms_residual_before_mm << "->" << p.rms_residual_after_mm
           << "mm);";
  }
  for (const auto& le : p.layers) {
    if (std::fabs(le.dx_mm) > cfg.max_abs_shift_mm ||
        std::fabs(le.dy_mm) > cfg.max_abs_shift_mm) {
      pass = false;
      reason << "layer_" << le.layer << "_shift_exceeds_limit;";
      break;
    }
    if (std::fabs(le.dphi_rad) > cfg.max_abs_rot_rad) {
      pass = false;
      reason << "layer_" << le.layer << "_rotation_exceeds_limit;";
      break;
    }
    const bool fully_pinned =
        std::find(p.pinned_translation_layers.begin(), p.pinned_translation_layers.end(),
                  le.layer) != p.pinned_translation_layers.end() &&
        std::find(p.pinned_rotation_layers.begin(), p.pinned_rotation_layers.end(),
                  le.layer) != p.pinned_rotation_layers.end() &&
        p.pinned_translation_layers.size() >= 3U;
    if (!fully_pinned &&
        (std::fabs(le.mean_res_x_after_mm) > cfg.max_abs_layer_mean_after_mm ||
         std::fabs(le.mean_res_y_after_mm) > cfg.max_abs_layer_mean_after_mm)) {
      pass = false;
      reason << "layer_" << le.layer << "_residual_bias_above_limit;";
      break;
    }
  }

  p.shadow_canary_passed = pass;
  p.shadow_canary_reason = pass ? "QUALIFIED_PASS" : reason.str();
  sol.converged = p.converged;
  sol.shadow_canary_passed = pass;
  sol.pinned_translation_layers = p.pinned_translation_layers;
  sol.pinned_rotation_layers = p.pinned_rotation_layers;
  return pass;
}

CosmicAlignmentSolution SolveCosmicLayerAlignment(
    const std::vector<AlignmentTrackSample>& samples,
    const CosmicAlignmentOptions& opts,
    const ShadowCanaryConfig& canary_cfg) {
  CosmicAlignmentSolution sol{};
  const std::size_t n_layers = std::max<std::size_t>(3U, opts.layer_count);
  auto& pay = sol.payload;
  pay.schema_version = 1;
  pay.detector_model = opts.detector_model.empty() ? "shentie" : opts.detector_model;
  pay.geometry_epoch_id = std::max<std::uint64_t>(1U, opts.geometry_epoch_id);
  pay.base_geometry_sha256 = opts.base_geometry_sha256;
  pay.trigger_reason =
      opts.trigger_reason.empty() ? "manual_calibration" : opts.trigger_reason;
  pay.layer_count = static_cast<std::uint32_t>(n_layers);
  pay.pinned_translation_layers = {0, static_cast<std::int32_t>(n_layers - 1U)};
  pay.pinned_rotation_layers = {0};
  pay.layers.resize(n_layers);
  for (std::size_t l = 0U; l < n_layers; ++l) {
    pay.layers[l].layer = static_cast<std::int32_t>(l);
  }

  if (samples.empty()) {
    (void)EvaluateAlignmentShadowCanary(sol, canary_cfg);
    return sol;
  }

  const bool has_v3_geom = (opts.eff_geometry != nullptr);
  std::vector<bool> is_dut(n_layers, false);
  for (std::int32_t dch : opts.dut_chambers) {
    if (dch >= 0 && static_cast<std::size_t>(dch) < n_layers) {
      is_dut[static_cast<std::size_t>(dch)] = true;
    }
  }
  const bool dut_mode = std::any_of(is_dut.begin(), is_dut.end(), [](bool b) { return b; });

  // Filter samples to each tracker layer's undistorted calib_core box (and DUT fiducial box)
  // when geometry is provided, avoiding drift-frame E-field inward pull at chamber edges.
  std::vector<const AlignmentTrackSample*> active_samples;
  active_samples.reserve(samples.size());
  std::vector<double> z_sum_init(n_layers, 0.0);
  std::vector<std::size_t> z_cnt_init(n_layers, 0U);
  for (const auto& s : samples) {
    bool in_core = true;
    if (opts.restrict_to_calib_core && has_v3_geom) {
      for (std::size_t k = 0U; k < s.layers.size(); ++k) {
        const int l = s.layers[k];
        if (l < 0 || static_cast<std::size_t>(l) >= n_layers) continue;
        double lx = s.x_mm[k];
        double ly = s.y_mm[k];
        bool ok_box = true;
        if (const auto* ch = opts.eff_geometry->FindChamber(l)) {
          ChamberGlobalToLocalMm(*ch, s.x_mm[k], s.y_mm[k], lx, ly);
          ok_box = is_dut[static_cast<std::size_t>(l)]
                       ? ch->apertures.fiducial.Contains(lx, ly)
                       : ch->apertures.calib_core.Contains(lx, ly);
        }
        if (!ok_box) {
          in_core = false;
          break;
        }
      }
    }
    if (!in_core) continue;
    active_samples.push_back(&s);
    for (std::size_t k = 0U; k < s.layers.size(); ++k) {
      const int l = s.layers[k];
      if (l >= 0 && static_cast<std::size_t>(l) < n_layers && k < s.z_mm.size()) {
        z_sum_init[static_cast<std::size_t>(l)] += s.z_mm[k];
        ++z_cnt_init[static_cast<std::size_t>(l)];
      }
    }
  }
  if (active_samples.empty()) {
    (void)EvaluateAlignmentShadowCanary(sol, canary_cfg);
    return sol;
  }

  // Pin physical outer Z-extremum layers (maximizing lever arm even when layer indices are
  // non-monotonic in Z, e.g. mixed testbenches like 150test/fullsys).
  std::vector<double> layer_z_est(n_layers, 0.0);
  bool have_all_z = true;
  for (std::size_t l = 0U; l < n_layers; ++l) {
    if (z_cnt_init[l] > 0U) {
      layer_z_est[l] = z_sum_init[l] / static_cast<double>(z_cnt_init[l]);
    } else if (has_v3_geom && opts.eff_geometry->FindChamber(static_cast<std::int32_t>(l))) {
      layer_z_est[l] = opts.eff_geometry->FindChamber(static_cast<std::int32_t>(l))->z_center_mm;
    } else {
      have_all_z = false;
    }
  }
  std::size_t pin_a = 0U;
  std::size_t pin_b = n_layers - 1U;
  std::vector<int> param_base(n_layers, -1);
  int next_p = 0;
  int pin_b_rot_idx = -1;
  if (dut_mode) {
    // DUT Pose Alignment mode: pin ALL tracker layers in translation & rotation so DUT layer(s)
    // solve 4-DOF [dx_l, dy_l, dz_l, dphi_l] strictly from unbiased extrapolated reference tracks.
    pay.pinned_translation_layers.clear();
    pay.pinned_rotation_layers.clear();
    for (std::size_t l = 0U; l < n_layers; ++l) {
      if (is_dut[l]) {
        param_base[l] = next_p;
        next_p += 4;
      } else {
        pay.pinned_translation_layers.push_back(static_cast<std::int32_t>(l));
        pay.pinned_rotation_layers.push_back(static_cast<std::int32_t>(l));
      }
    }
  } else {
    if (have_all_z) {
      std::size_t idx_max = 0U;
      std::size_t idx_min = 0U;
      for (std::size_t l = 1U; l < n_layers; ++l) {
        if (layer_z_est[l] > layer_z_est[idx_max]) idx_max = l;
        if (layer_z_est[l] < layer_z_est[idx_min]) idx_min = l;
      }
      if (idx_max != idx_min) {
        pin_a = idx_max;
        pin_b = idx_min;
      }
    }
    pay.pinned_translation_layers = {static_cast<std::int32_t>(pin_a),
                                     static_cast<std::int32_t>(pin_b)};
    pay.pinned_rotation_layers = {static_cast<std::int32_t>(pin_a)};

    // Map active parameters cleanly:
    //   free layers (l != pin_a && l != pin_b): 3 params [dx_l, dy_l, dphi_l]
    //   pin_b:                                  1 param  [dphi_{pin_b}]
    //   pin_a:                                  0 params (fully pinned gauge reference)
    for (std::size_t l = 0U; l < n_layers; ++l) {
      if (l == pin_a || l == pin_b) continue;
      param_base[l] = next_p;
      next_p += 3;
    }
    pin_b_rot_idx = next_p;
    next_p += 1;
  }
  const int n_params = next_p;
  if (n_params <= 0) {
    (void)EvaluateAlignmentShadowCanary(sol, canary_cfg);
    return sol;
  }

  std::vector<double> dx(n_layers, 0.0);
  std::vector<double> dy(n_layers, 0.0);
  std::vector<double> dz(n_layers, 0.0);
  std::vector<double> dphi(n_layers, 0.0);
  std::vector<double> layer_z_mean(n_layers, 0.0);
  std::vector<std::size_t> layer_z_cnt(n_layers, 0U);

  const double final_cut = std::max(0.5, opts.final_residual_cut_mm);
  const double init_cut = std::max(final_cut, opts.initial_residual_cut_mm);

  auto compute_residual_stats = [&](double cut_mm,
                                    double& rms_out,
                                    std::vector<double>& mean_rx_out,
                                    std::vector<double>& mean_ry_out,
                                    double& radial_sag_out) -> std::size_t {
    mean_rx_out.assign(n_layers, 0.0);
    mean_ry_out.assign(n_layers, 0.0);
    std::vector<std::vector<double>> rx_vals(n_layers), ry_vals(n_layers);
    double sq_sum = 0.0;
    std::size_t used = 0U;
    double rad_num = 0.0;
    double rad_den = 0.0;

    for (const auto* sp : active_samples) {
      const auto& s = *sp;
      const auto f = FitSampleTrack(s, dx, dy, dz, dphi, n_layers, dut_mode ? &is_dut : nullptr);
      if (!f.ok || f.rms_tot > cut_mm) continue;
      sq_sum += f.rms_tot * f.rms_tot;
      ++used;
      for (std::size_t k = 0U; k < s.layers.size(); ++k) {
        const int l = s.layers[k];
        if (l < 0 || static_cast<std::size_t>(l) >= n_layers) continue;
        const auto lu = static_cast<std::size_t>(l);
        double xc = 0.0, yc = 0.0;
        TransformPoint2D(s.x_mm[k], s.y_mm[k], dx[lu], dy[lu], dphi[lu], xc, yc);
        const double zc = s.z_mm[k] + dz[lu];
        const double px = f.x0 + f.kx * zc;
        const double py = f.y0 + f.ky * zc;
        const double rx = xc - px;
        const double ry = yc - py;
        rx_vals[lu].push_back(rx);
        ry_vals[lu].push_back(ry);
        if (lu != pin_a && lu != pin_b) {
          // Radial magnification correlation probing axial delta_z offset: r_vec . k_vec
          rad_num += rx * f.kx + ry * f.ky;
          rad_den += f.kx * f.kx + f.ky * f.ky;
        }
        layer_z_mean[lu] += s.z_mm[k];
        ++layer_z_cnt[lu];
      }
    }
    rms_out = (used > 0U) ? std::sqrt(sq_sum / static_cast<double>(used)) : 0.0;
    auto vec_median = [](std::vector<double>& v) -> double {
      if (v.empty()) return 0.0;
      const std::size_t mid = v.size() / 2U;
      std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(mid), v.end());
      return v[mid];
    };
    for (std::size_t l = 0U; l < n_layers; ++l) {
      if (!rx_vals[l].empty()) {
        mean_rx_out[l] = vec_median(rx_vals[l]);
        mean_ry_out[l] = vec_median(ry_vals[l]);
      }
    }
    radial_sag_out = (rad_den > 1e-6) ? (rad_num / rad_den) : 0.0;
    return used;
  };

  std::vector<double> mean_rx_before, mean_ry_before;
  double before_rms = 0.0;
  double dummy_sag = 0.0;
  std::size_t init_used =
      compute_residual_stats(init_cut, before_rms, mean_rx_before, mean_ry_before, dummy_sag);
  pay.tracks_used = init_used;
  pay.rms_residual_before_mm = before_rms;
  for (std::size_t l = 0U; l < n_layers; ++l) {
    pay.layers[l].mean_res_x_before_mm = mean_rx_before[l];
    pay.layers[l].mean_res_y_before_mm = mean_ry_before[l];
  }
  if (init_used < 6U) {
    pay.rms_residual_after_mm = before_rms;
    (void)EvaluateAlignmentShadowCanary(sol, canary_cfg);
    return sol;
  }

  const std::size_t max_iters = std::max<std::size_t>(1U, opts.max_iterations);
  const double huber_k = std::max(1.0, opts.huber_k_sigma);

  Eigen::MatrixXd last_A_unreg = Eigen::MatrixXd::Zero(n_params, n_params);
  Eigen::MatrixXd last_A_reg = Eigen::MatrixXd::Identity(n_params, n_params);
  bool converged = false;

  for (std::size_t it = 0U; it < max_iters; ++it) {
    // Geometric annealing from init_cut -> final_cut across first 4 iterations.
    const double anneal_frac = std::min(1.0, static_cast<double>(it) / 3.0);
    const double cut_it =
        init_cut * std::pow(final_cut / init_cut, anneal_frac);

    Eigen::MatrixXd A_acc = Eigen::MatrixXd::Zero(n_params, n_params);
    Eigen::VectorXd b_acc = Eigen::VectorXd::Zero(n_params);
    std::size_t used_it = 0U;

    for (const auto* sp : active_samples) {
      const auto& s = *sp;
      const auto fit = FitSampleTrack(s, dx, dy, dz, dphi, n_layers, dut_mode ? &is_dut : nullptr);
      if (!fit.ok || fit.rms_tot > cut_it) {
        continue;
      }

      const int m_rows = static_cast<int>(2U * s.layers.size());
      Eigen::MatrixXd G = Eigen::MatrixXd::Zero(m_rows, 4);
      Eigen::MatrixXd L = Eigen::MatrixXd::Zero(m_rows, n_params);
      Eigen::VectorXd W = Eigen::VectorXd::Zero(m_rows);
      Eigen::VectorXd r0 = Eigen::VectorXd::Zero(m_rows);

      for (std::size_t k = 0U; k < s.layers.size(); ++k) {
        const int l = s.layers[k];
        if (l < 0 || static_cast<std::size_t>(l) >= n_layers) continue;
        const auto lu = static_cast<std::size_t>(l);
        if (dut_mode && !is_dut[lu]) continue;
        const double x_raw = s.x_mm[k];
        const double y_raw = s.y_mm[k];
        const double z = s.z_mm[k] + dz[lu];
        const double c = std::cos(dphi[lu]);
        const double sn = std::sin(dphi[lu]);
        const double xc = c * x_raw - sn * y_raw + dx[lu];
        const double yc = sn * x_raw + c * y_raw + dy[lu];

        const double sx =
            (k < s.sigma_x_mm.size()) ? std::max(0.05, s.sigma_x_mm[k]) : 0.5;
        const double sy =
            (k < s.sigma_y_mm.size()) ? std::max(0.05, s.sigma_y_mm[k]) : 0.5;

        const int row_x = static_cast<int>(2U * k);
        const int row_y = row_x + 1;
        const double rx = (fit.x0 + fit.kx * z) - xc;
        const double ry = (fit.y0 + fit.ky * z) - yc;

        // Huber IRLS down-weighting for global convex convergence across multi-mm shifts.
        const double ux = std::fabs(rx) / sx;
        const double uy = std::fabs(ry) / sy;
        const double hwx = (ux > huber_k) ? (huber_k / ux) : 1.0;
        const double hwy = (uy > huber_k) ? (huber_k / uy) : 1.0;

        W(row_x) = hwx / (sx * sx);
        W(row_y) = hwy / (sy * sy);
        r0(row_x) = rx;
        r0(row_y) = ry;

        G(row_x, 0) = -1.0;
        G(row_x, 1) = -z;
        G(row_y, 2) = -1.0;
        G(row_y, 3) = -z;

        // Exact rotated derivative wrt dphi_l:
        // d(xc)/d(dphi_l) = -sin(dphi)*x_raw - cos(dphi)*y_raw
        // d(yc)/d(dphi_l) =  cos(dphi)*x_raw - sin(dphi)*y_raw
        const double dxc_dphi = -sn * x_raw - c * y_raw;
        const double dyc_dphi = c * x_raw - sn * y_raw;

        if (param_base[lu] >= 0) {
          const int base = param_base[lu];
          L(row_x, base + 0) = 1.0;
          L(row_y, base + 1) = 1.0;
          if (dut_mode) {
            // 4-DOF DUT parameters: [dx, dy, dz, dphi]
            // d(xc - (x0 + kx*(z+dz)))/d(dz) = -kx, d(yc - (y0 + ky*(z+dz)))/d(dz) = -ky
            L(row_x, base + 2) = -fit.kx;
            L(row_y, base + 2) = -fit.ky;
            L(row_x, base + 3) = dxc_dphi;
            L(row_y, base + 3) = dyc_dphi;
          } else {
            L(row_x, base + 2) = dxc_dphi;
            L(row_y, base + 2) = dyc_dphi;
          }
        } else if (pin_b_rot_idx >= 0 && lu == pin_b) {
          L(row_x, pin_b_rot_idx) = dxc_dphi;
          L(row_y, pin_b_rot_idx) = dyc_dphi;
        }
      }

      const Eigen::MatrixXd WL = W.asDiagonal() * L;
      const Eigen::MatrixXd C_aa = L.transpose() * WL;
      const Eigen::VectorXd b_a = L.transpose() * (W.asDiagonal() * r0);
      if (dut_mode) {
        // Tracker layers are pinned; DUT alignment minimizes unbiased extrapolated residuals.
        A_acc.noalias() += C_aa;
        b_acc.noalias() += b_a;
      } else {
        const Eigen::MatrixXd WG = W.asDiagonal() * G;
        const Eigen::Matrix4d C_tt = G.transpose() * WG + 1e-12 * Eigen::Matrix4d::Identity();
        const Eigen::MatrixXd C_at = L.transpose() * WG;
        const Eigen::Vector4d b_t = G.transpose() * (W.asDiagonal() * r0);

        const Eigen::Matrix4d C_tt_inv = C_tt.inverse();
        A_acc.noalias() += C_aa - C_at * C_tt_inv * C_at.transpose();
        b_acc.noalias() += b_a - C_at * C_tt_inv * b_t;
      }
      ++used_it;
    }

    if (used_it < 6U) {
      break;
    }
    last_A_unreg = 0.5 * (A_acc + A_acc.transpose());
    Eigen::MatrixXd A_reg = last_A_unreg;
    for (std::size_t l = 0U; l < n_layers; ++l) {
      if (param_base[l] < 0) continue;
      const int base = param_base[l];
      A_reg(base + 0, base + 0) += 1e-6;
      A_reg(base + 1, base + 1) += 1e-6;
      if (dut_mode) {
        A_reg(base + 2, base + 2) += 1e-6;
        A_reg(base + 3, base + 3) += 1e-3;
      } else {
        A_reg(base + 2, base + 2) += 1e-3;
      }
    }
    if (pin_b_rot_idx >= 0) {
      // Weak-mode twist prior: vertical cosmic rays only weakly constrain relative outer-plane
      // twist O(alpha * k * dz^2); mild prior prevents asymmetric delta-ray tails from exciting
      // spurious twist that couples into interior dx/dy when beam illumination is off-center.
      A_reg(pin_b_rot_idx, pin_b_rot_idx) += 1.0e4;
    }
    last_A_reg = A_reg;

    const Eigen::VectorXd step = A_reg.ldlt().solve(b_acc);
    if (!step.allFinite()) {
      break;
    }

    double max_shift_step = 0.0;
    double max_rot_step = 0.0;
    for (std::size_t l = 0U; l < n_layers; ++l) {
      if (param_base[l] < 0) continue;
      const int base = param_base[l];
      dx[l] += step(base + 0);
      dy[l] += step(base + 1);
      if (dut_mode) {
        dz[l] += step(base + 2);
        dphi[l] += step(base + 3);
        max_shift_step =
            std::max({max_shift_step, std::hypot(step(base + 0), step(base + 1)),
                      std::fabs(step(base + 2))});
        max_rot_step = std::max(max_rot_step, std::fabs(step(base + 3)));
      } else {
        dphi[l] += step(base + 2);
        max_shift_step = std::max(max_shift_step, std::hypot(step(base + 0), step(base + 1)));
        max_rot_step = std::max(max_rot_step, std::fabs(step(base + 2)));
      }
    }
    if (pin_b_rot_idx >= 0) {
      dphi[pin_b] += step(pin_b_rot_idx);
      max_rot_step = std::max(max_rot_step, std::fabs(step(pin_b_rot_idx)));
    }

    ++pay.iterations_run;
    pay.tracks_used = used_it;
    if (it >= 3U && max_shift_step < 1e-4 && max_rot_step < 1e-6) {
      converged = true;
      break;
    }
    if (it + 1U == max_iters && max_shift_step < 5e-3 && max_rot_step < 5e-5) {
      converged = true;
    }
  }

  // Core-median translation polish (non-DUT tracker mode): Huber IRLS has non-zero tail influence
  // on asymmetric delta-ray / crosstalk distributions; 3 micro-steps zero out the exact per-layer
  // median residual on unpinned interior layers so median studentized pulls are unbiased.
  if (!dut_mode && converged && active_samples.size() >= 30U) {
    auto median_of = [](std::vector<double>& v) -> double {
      if (v.empty()) return 0.0;
      const std::size_t mid = v.size() / 2U;
      std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(mid), v.end());
      return v[mid];
    };
    const double gain = static_cast<double>(n_layers) / static_cast<double>(n_layers - 1U);
    std::vector<std::vector<double>> rx_by_l(n_layers), ry_by_l(n_layers);
    for (int mp = 0; mp < 3; ++mp) {
      for (std::size_t l = 0U; l < n_layers; ++l) {
        rx_by_l[l].clear();
        ry_by_l[l].clear();
      }
      for (const auto* sp : active_samples) {
        const auto& s = *sp;
        const auto f = FitSampleTrack(s, dx, dy, dz, dphi, n_layers, nullptr);
        if (!f.ok || f.rms_tot > final_cut) continue;
        for (std::size_t k = 0U; k < s.layers.size(); ++k) {
          const int l = s.layers[k];
          if (l < 0 || static_cast<std::size_t>(l) >= n_layers) continue;
          const auto lu = static_cast<std::size_t>(l);
          if (param_base[lu] < 0) continue;
          double xc = 0.0, yc = 0.0;
          TransformPoint2D(s.x_mm[k], s.y_mm[k], dx[lu], dy[lu], dphi[lu], xc, yc);
          const double zc = s.z_mm[k] + dz[lu];
          rx_by_l[lu].push_back(xc - (f.x0 + f.kx * zc));
          ry_by_l[lu].push_back(yc - (f.y0 + f.ky * zc));
        }
      }
      double max_med = 0.0;
      for (std::size_t l = 0U; l < n_layers; ++l) {
        if (param_base[l] < 0 || rx_by_l[l].size() < 20U) continue;
        const double mx = median_of(rx_by_l[l]);
        const double my = median_of(ry_by_l[l]);
        dx[l] -= gain * mx;
        dy[l] -= gain * my;
        max_med = std::max({max_med, std::fabs(mx), std::fabs(my)});
      }
      if (max_med < 1e-3) break;
    }
  }

  // Recompute before/after stats at identical final_cut so RMS comparison is apples-to-apples.
  {
    std::vector<double> zero_v(n_layers, 0.0);
    std::swap(dx, zero_v);
    std::vector<double> zero_y(n_layers, 0.0);
    std::swap(dy, zero_y);
    std::vector<double> zero_z(n_layers, 0.0);
    std::swap(dz, zero_z);
    std::vector<double> zero_p(n_layers, 0.0);
    std::swap(dphi, zero_p);
    double b_rms_matched = 0.0;
    double b_sag = 0.0;
    std::vector<double> b_rx, b_ry;
    const std::size_t b_cnt =
        compute_residual_stats(final_cut, b_rms_matched, b_rx, b_ry, b_sag);
    if (b_cnt >= 6U) {
      pay.rms_residual_before_mm = b_rms_matched;
      for (std::size_t l = 0U; l < n_layers; ++l) {
        pay.layers[l].mean_res_x_before_mm = b_rx[l];
        pay.layers[l].mean_res_y_before_mm = b_ry[l];
      }
    }
    std::swap(dx, zero_v);
    std::swap(dy, zero_y);
    std::swap(dz, zero_z);
    std::swap(dphi, zero_p);
  }

  std::vector<double> mean_rx_after, mean_ry_after;
  double after_rms = 0.0;
  double z_sag_mm = 0.0;
  pay.tracks_used =
      compute_residual_stats(final_cut, after_rms, mean_rx_after, mean_ry_after, z_sag_mm);
  pay.rms_residual_after_mm = after_rms;
  pay.converged = converged;
  pay.z_sag_slope_mm = z_sag_mm;

  // Eigenvalue condition number & parameter covariance matrix Sigma_alpha = A_reg^{-1}.
  Eigen::SelfAdjointEigenSolver<Eigen::MatrixXd> eig(last_A_unreg);
  if (eig.info() == Eigen::Success && eig.eigenvalues().size() == n_params) {
    const double l_min = eig.eigenvalues()(0);
    const double l_max = eig.eigenvalues()(n_params - 1);
    pay.condition_number =
        (l_min > 1e-12 && l_max > 0.0) ? (l_max / l_min) : 1.0e12;
  } else {
    pay.condition_number = 1.0e12;
  }

  const Eigen::MatrixXd cov =
      last_A_reg.ldlt().solve(Eigen::MatrixXd::Identity(n_params, n_params));
  if (cov.allFinite()) {
    pay.covariance_row_major.resize(static_cast<std::size_t>(n_params * n_params));
    for (int r = 0; r < n_params; ++r) {
      for (int c = 0; c < n_params; ++c) {
        pay.covariance_row_major[static_cast<std::size_t>(r * n_params + c)] = cov(r, c);
      }
    }
    for (std::size_t l = 0U; l < n_layers; ++l) {
      if (param_base[l] < 0) continue;
      const int base = param_base[l];
      pay.layers[l].sigma_dx_mm = std::sqrt(std::max(0.0, cov(base + 0, base + 0)));
      pay.layers[l].sigma_dy_mm = std::sqrt(std::max(0.0, cov(base + 1, base + 1)));
      const int rot_off = dut_mode ? 3 : 2;
      pay.layers[l].sigma_dphi_rad = std::sqrt(std::max(0.0, cov(base + rot_off, base + rot_off)));
    }
    if (pin_b_rot_idx >= 0) {
      pay.layers[pin_b].sigma_dphi_rad =
          std::sqrt(std::max(0.0, cov(pin_b_rot_idx, pin_b_rot_idx)));
    }
  }

  sol.alignment.chambers.resize(n_layers);
  for (std::size_t l = 0U; l < n_layers; ++l) {
    pay.layers[l].dx_mm = dx[l];
    pay.layers[l].dy_mm = dy[l];
    pay.layers[l].dz_mm = dz[l];
    pay.layers[l].dphi_rad = dphi[l];
    pay.layers[l].mean_res_x_after_mm = mean_rx_after[l];
    pay.layers[l].mean_res_y_after_mm = mean_ry_after[l];

    auto& vc = sol.alignment.chambers[l];
    vc.chamber_id = static_cast<std::int32_t>(l);
    vc.dx_mm = dx[l];
    vc.dy_mm = dy[l];
    vc.dz_mm = dz[l];
    vc.dphi_z_rad = dphi[l];
    vc.sigma_dx_mm = pay.layers[l].sigma_dx_mm;
    vc.sigma_dy_mm = pay.layers[l].sigma_dy_mm;
    vc.sigma_dphi_z_rad = pay.layers[l].sigma_dphi_rad;
  }

  if (!dut_mode && layer_z_cnt[pin_a] > 0U && layer_z_cnt[pin_b] > 0U) {
    const double z0 = layer_z_mean[pin_a] / static_cast<double>(layer_z_cnt[pin_a]);
    const double zn = layer_z_mean[pin_b] / static_cast<double>(layer_z_cnt[pin_b]);
    const double dz_m = std::fabs(z0 - zn) * 1.0e-3;
    if (dz_m > 1e-3) {
      pay.twist_weak_mode_mrad_per_m = (dphi[pin_b] * 1000.0) / dz_m;
    }
  }

  sol.ok = (pay.tracks_used >= 6U);
  sol.converged = pay.converged;
  sol.pinned_translation_layers = pay.pinned_translation_layers;
  sol.pinned_rotation_layers = pay.pinned_rotation_layers;
  (void)EvaluateAlignmentShadowCanary(sol, canary_cfg);
  return sol;
}

LayerAlignmentResult SolveThreeLayerCosmicAlignment(
    const std::vector<AlignmentHitTriplet>& triplets,
    std::size_t max_iterations,
    double residual_cut_mm) {
  LayerAlignmentResult out{};
  if (triplets.empty()) {
    return out;
  }
  std::vector<AlignmentTrackSample> samples;
  samples.reserve(triplets.size());
  for (const auto& t : triplets) {
    AlignmentTrackSample s;
    s.layers = {0, 1, 2};
    s.x_mm.assign(t.x_mm.begin(), t.x_mm.end());
    s.y_mm.assign(t.y_mm.begin(), t.y_mm.end());
    s.z_mm.assign(t.z_mm.begin(), t.z_mm.end());
    s.sigma_x_mm.assign(t.sigma_x_mm.begin(), t.sigma_x_mm.end());
    s.sigma_y_mm.assign(t.sigma_y_mm.begin(), t.sigma_y_mm.end());
    samples.push_back(std::move(s));
  }

  CosmicAlignmentOptions opts;
  opts.layer_count = 3U;
  opts.max_iterations = max_iterations;
  opts.initial_residual_cut_mm = std::max(residual_cut_mm, 50.0);
  opts.final_residual_cut_mm = residual_cut_mm;

  const auto sol = SolveCosmicLayerAlignment(samples, opts);
  const auto& p = sol.payload;
  out.tracks_used = static_cast<std::size_t>(p.tracks_used);
  out.iterations_run = p.iterations_run;
  out.converged = p.converged;
  out.shadow_canary_passed = p.shadow_canary_passed;
  out.condition_number = p.condition_number;
  out.rms_residual_before_mm = p.rms_residual_before_mm;
  out.rms_residual_after_mm = p.rms_residual_after_mm;
  if (p.layers.size() >= 3U) {
    out.mean_dx1_before_after_mm[0] = p.layers[1].mean_res_x_before_mm;
    out.mean_dx1_before_after_mm[1] = p.layers[1].mean_res_x_after_mm;
    out.mean_dy1_before_after_mm[0] = p.layers[1].mean_res_y_before_mm;
    out.mean_dy1_before_after_mm[1] = p.layers[1].mean_res_y_after_mm;
    for (std::size_t l = 0U; l < 3U; ++l) {
      out.dx_mm[l] = p.layers[l].dx_mm;
      out.dy_mm[l] = p.layers[l].dy_mm;
      out.dphi_rad[l] = p.layers[l].dphi_rad;
    }
  }
  return out;
}

}  // namespace muon::recon
