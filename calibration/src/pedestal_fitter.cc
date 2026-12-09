#include "muon/calibration/pedestal_fitter.hh"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace muon::calibration {
namespace {

constexpr double kMadToSigma = 1.4826;
constexpr double kClipped3SigmaConsistencyFactor = 1.0136;

// Solves 3x3 linear system A * x = b using Gaussian elimination with partial pivoting.
[[nodiscard]] bool Solve3x3(double a[3][3], double b[3], double x[3]) noexcept {
  double m[3][4];
  for (int r = 0; r < 3; ++r) {
    for (int c = 0; c < 3; ++c) {
      m[r][c] = a[r][c];
    }
    m[r][3] = b[r];
  }

  for (int col = 0; col < 3; ++col) {
    int pivot_row = col;
    double max_abs = std::abs(m[col][col]);
    for (int r = col + 1; r < 3; ++r) {
      const double cand = std::abs(m[r][col]);
      if (cand > max_abs) {
        max_abs = cand;
        pivot_row = r;
      }
    }
    if (!std::isfinite(max_abs) || max_abs < 1e-18) {
      return false;
    }
    if (pivot_row != col) {
      for (int c = col; c < 4; ++c) {
        std::swap(m[col][c], m[pivot_row][c]);
      }
    }

    const double pivot = m[col][col];
    for (int r = col + 1; r < 3; ++r) {
      const double factor = m[r][col] / pivot;
      m[r][col] = 0.0;
      for (int c = col + 1; c < 4; ++c) {
        m[r][c] -= factor * m[col][c];
      }
    }
  }

  for (int r = 2; r >= 0; --r) {
    double sum = m[r][3];
    for (int c = r + 1; c < 3; ++c) {
      sum -= m[r][c] * x[c];
    }
    const double val = sum / m[r][r];
    if (!std::isfinite(val)) {
      return false;
    }
    x[r] = val;
  }
  return true;
}

[[nodiscard]] double ComputeExactMedian(std::vector<double>& values) {
  const std::size_t n = values.size();
  if (n == 0U) {
    return 0.0;
  }
  const std::size_t mid = n / 2U;
  std::nth_element(values.begin(), values.begin() + static_cast<std::ptrdiff_t>(mid), values.end());
  const double hi = values[mid];
  if ((n & 1U) == 1U) {
    return hi;
  }
  const auto lo_it =
      std::max_element(values.begin(), values.begin() + static_cast<std::ptrdiff_t>(mid));
  return 0.5 * (*lo_it + hi);
}

struct LocalHistogram {
  std::vector<double> x;
  std::vector<double> y;
  double lo{0.0};
  double hi{0.0};
  double dx{1.0};
  double y_max{0.0};
};

[[nodiscard]] LocalHistogram BuildLocalHistogram(const std::int32_t* samples,
                                                 std::size_t count,
                                                 double median,
                                                 double sigma_mad,
                                                 double half_width_sigma,
                                                 int min_bins,
                                                 int max_bins,
                                                 bool force_min_bins = false) {
  LocalHistogram h{};
  const int safe_min = std::max(4, min_bins);
  const int safe_max = std::max(safe_min, max_bins);

  int nbins = safe_min;
  if (!force_min_bins) {
    const int target = static_cast<int>(std::lround(std::sqrt(static_cast<double>(count))));
    nbins = std::clamp(target, safe_min, safe_max);
  }

  double half = std::max(1.0, half_width_sigma * sigma_mad);
  double width = 2.0 * half;
  if (width / static_cast<double>(nbins) < 1.0) {
    if (width >= static_cast<double>(safe_min)) {
      nbins = std::clamp(static_cast<int>(std::floor(width)), safe_min, safe_max);
    } else {
      nbins = safe_min;
      width = static_cast<double>(nbins);
      half = 0.5 * width;
    }
  }

  double dx = width / static_cast<double>(nbins);
  if (dx < 1.0) {
    dx = 1.0;
    width = dx * static_cast<double>(nbins);
    half = 0.5 * width;
  }

  h.lo = median - half;
  h.hi = median + half;
  h.dx = dx;
  h.x.resize(static_cast<std::size_t>(nbins));
  h.y.assign(static_cast<std::size_t>(nbins), 0.0);
  for (int i = 0; i < nbins; ++i) {
    h.x[static_cast<std::size_t>(i)] = h.lo + (static_cast<double>(i) + 0.5) * h.dx;
  }

  const double inv_dx = 1.0 / h.dx;
  for (std::size_t i = 0; i < count; ++i) {
    const double v = static_cast<double>(samples[i]);
    if (v < h.lo || v > h.hi) {
      continue;
    }
    int bin = static_cast<int>(std::floor((v - h.lo) * inv_dx));
    if (bin < 0) {
      continue;
    }
    if (bin >= nbins) {
      if (v <= h.hi) {
        bin = nbins - 1;
      } else {
        continue;
      }
    }
    const std::size_t idx = static_cast<std::size_t>(bin);
    h.y[idx] += 1.0;
    if (h.y[idx] > h.y_max) {
      h.y_max = h.y[idx];
    }
  }

  return h;
}

struct GaussianParams {
  bool ok{false};
  double amp{0.0};
  double mean{0.0};
  double sigma{0.0};
};

// Guo 2011 2-pass weighted parabolic fit to log(y) = a + b*u + c*u^2 over scaled u=(x-m0)/s0.
[[nodiscard]] GaussianParams FitGuo2011TwoPass(const LocalHistogram& h,
                                               double median,
                                               double sigma_mad,
                                               double min_rel_height) {
  GaussianParams out{};
  if (h.y_max <= 0.0 || sigma_mad <= 0.0 || h.x.size() < 3U) {
    return out;
  }

  const double y_thresh = min_rel_height * h.y_max;
  std::vector<double> u_vals;
  std::vector<double> y_vals;
  std::vector<double> ln_y_vals;
  u_vals.reserve(h.x.size());
  y_vals.reserve(h.x.size());
  ln_y_vals.reserve(h.x.size());

  const double inv_s0 = 1.0 / sigma_mad;
  for (std::size_t i = 0; i < h.x.size(); ++i) {
    if (h.y[i] > y_thresh && h.y[i] > 0.0) {
      u_vals.push_back((h.x[i] - median) * inv_s0);
      y_vals.push_back(h.y[i]);
      ln_y_vals.push_back(std::log(h.y[i]));
    }
  }
  if (u_vals.size() < 3U) {
    return out;
  }

  auto solve_weighted_parabola = [&](const std::vector<double>& weights, double coeff[3]) -> bool {
    double a[3][3] = {{0.0, 0.0, 0.0}, {0.0, 0.0, 0.0}, {0.0, 0.0, 0.0}};
    double b[3] = {0.0, 0.0, 0.0};
    for (std::size_t i = 0; i < u_vals.size(); ++i) {
      const double w = weights[i];
      if (!std::isfinite(w) || w <= 0.0) {
        continue;
      }
      const double u1 = u_vals[i];
      const double u2 = u1 * u1;
      const double u3 = u2 * u1;
      const double u4 = u2 * u2;
      const double lny = ln_y_vals[i];
      a[0][0] += w;
      a[0][1] += w * u1;
      a[0][2] += w * u2;
      a[1][2] += w * u3;
      a[2][2] += w * u4;
      b[0] += w * lny;
      b[1] += w * u1 * lny;
      b[2] += w * u2 * lny;
    }
    a[1][0] = a[0][1];
    a[1][1] = a[0][2];
    a[2][0] = a[0][2];
    a[2][1] = a[1][2];
    return Solve3x3(a, b, coeff);
  };

  // Pass 1: w_i = y_i^2.
  std::vector<double> w1(u_vals.size(), 0.0);
  for (std::size_t i = 0; i < u_vals.size(); ++i) {
    w1[i] = y_vals[i] * y_vals[i];
  }
  double coeff[3] = {0.0, 0.0, 0.0};
  if (!solve_weighted_parabola(w1, coeff) || coeff[2] >= -1e-9) {
    return out;
  }

  // Pass 2: w_i = y_hat_i^2 = exp(2 * (a + b*u + c*u^2)).
  std::vector<double> w2(u_vals.size(), 0.0);
  for (std::size_t i = 0; i < u_vals.size(); ++i) {
    const double u = u_vals[i];
    const double poly = std::clamp(coeff[0] + coeff[1] * u + coeff[2] * u * u, -40.0, 40.0);
    const double yhat = std::exp(poly);
    w2[i] = yhat * yhat;
  }
  double coeff2[3] = {0.0, 0.0, 0.0};
  if (solve_weighted_parabola(w2, coeff2) && coeff2[2] < -1e-9) {
    coeff[0] = coeff2[0];
    coeff[1] = coeff2[1];
    coeff[2] = coeff2[2];
  }

  const double a0 = coeff[0];
  const double b0 = coeff[1];
  const double c0 = coeff[2];
  if (!std::isfinite(a0) || !std::isfinite(b0) || !std::isfinite(c0) || c0 >= -1e-9) {
    return out;
  }

  const double u_mu = -b0 / (2.0 * c0);
  const double sigma_u = std::sqrt(-0.5 / c0);
  const double log_amp = a0 - (b0 * b0) / (4.0 * c0);
  if (!std::isfinite(u_mu) || !std::isfinite(sigma_u) || !std::isfinite(log_amp) ||
      log_amp > 50.0 || log_amp < -50.0) {
    return out;
  }

  const double amp = std::exp(log_amp);
  const double mean = median + u_mu * sigma_mad;
  const double sigma = sigma_u * sigma_mad;

  if (!std::isfinite(amp) || !std::isfinite(mean) || !std::isfinite(sigma) || amp <= 0.0 ||
      sigma < 0.1 * sigma_mad || sigma > 10.0 * sigma_mad ||
      std::abs(mean - median) > 4.0 * sigma_mad) {
    return out;
  }

  out.ok = true;
  out.amp = amp;
  out.mean = mean;
  out.sigma = sigma;
  return out;
}

[[nodiscard]] double EvaluateGaussianCost(const LocalHistogram& h,
                                          double amp,
                                          double mean,
                                          double sigma) noexcept {
  const double inv_sig = 1.0 / sigma;
  double cost = 0.0;
  for (std::size_t i = 0; i < h.x.size(); ++i) {
    const double z = (h.x[i] - mean) * inv_sig;
    const double pred = amp * std::exp(-0.5 * z * z);
    const double r = h.y[i] - pred;
    cost += r * r;
  }
  return cost;
}

// Damped 3x3 Levenberg-Marquardt minimizing sum_i (y_i - A*exp(-(x_i-mu)^2/(2*sigma^2)))^2.
void PolishLevenbergMarquardt(const LocalHistogram& h,
                              int max_iterations,
                              double& amp,
                              double& mean,
                              double& sigma) noexcept {
  if (h.x.empty() || amp <= 0.0 || sigma <= 1e-3 || max_iterations <= 0) {
    return;
  }

  double lambda = 1e-3;
  double current_cost = EvaluateGaussianCost(h, amp, mean, sigma);

  for (int iter = 0; iter < max_iterations; ++iter) {
    double h_mat[3][3] = {{0.0, 0.0, 0.0}, {0.0, 0.0, 0.0}, {0.0, 0.0, 0.0}};
    double grad[3] = {0.0, 0.0, 0.0};

    const double inv_sig = 1.0 / sigma;
    for (std::size_t i = 0; i < h.x.size(); ++i) {
      const double z = (h.x[i] - mean) * inv_sig;
      const double g = std::exp(-0.5 * z * z);
      const double f = amp * g;
      const double r = h.y[i] - f;

      const double j0 = g;
      const double j1 = f * z * inv_sig;
      const double j2 = f * z * z * inv_sig;

      h_mat[0][0] += j0 * j0;
      h_mat[0][1] += j0 * j1;
      h_mat[0][2] += j0 * j2;
      h_mat[1][1] += j1 * j1;
      h_mat[1][2] += j1 * j2;
      h_mat[2][2] += j2 * j2;

      grad[0] += j0 * r;
      grad[1] += j1 * r;
      grad[2] += j2 * r;
    }
    h_mat[1][0] = h_mat[0][1];
    h_mat[2][0] = h_mat[0][2];
    h_mat[2][1] = h_mat[1][2];

    bool accepted = false;
    for (int damp_try = 0; damp_try < 4; ++damp_try) {
      double damped[3][3];
      for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
          damped[r][c] = h_mat[r][c];
        }
        damped[r][r] += lambda * std::max(h_mat[r][r], 1e-12);
      }
      double rhs[3] = {grad[0], grad[1], grad[2]};
      double delta[3] = {0.0, 0.0, 0.0};
      if (!Solve3x3(damped, rhs, delta)) {
        lambda = std::min(lambda * 10.0, 1e9);
        continue;
      }

      const double cand_amp = amp + delta[0];
      const double cand_mean = mean + delta[1];
      const double cand_sigma = sigma + delta[2];
      if (!std::isfinite(cand_amp) || !std::isfinite(cand_mean) || !std::isfinite(cand_sigma) ||
          cand_amp <= 0.0 || cand_sigma <= 1e-3) {
        lambda = std::min(lambda * 10.0, 1e9);
        continue;
      }

      const double cand_cost = EvaluateGaussianCost(h, cand_amp, cand_mean, cand_sigma);
      if (std::isfinite(cand_cost) && cand_cost < current_cost) {
        amp = cand_amp;
        mean = cand_mean;
        sigma = cand_sigma;
        current_cost = cand_cost;
        lambda = std::max(lambda * 0.3, 1e-7);
        accepted = true;
        break;
      }
      lambda = std::min(lambda * 10.0, 1e9);
    }

    if (!accepted && lambda >= 1e9) {
      break;
    }
  }
}

[[nodiscard]] double ComputePearsonChi2Ndf(const LocalHistogram& h,
                                           double amp,
                                           double mean,
                                           double sigma,
                                           double min_expected) noexcept {
  if (h.x.empty() || amp <= 0.0 || sigma <= 1e-3 || !std::isfinite(amp) || !std::isfinite(mean) ||
      !std::isfinite(sigma)) {
    return 0.0;
  }

  auto eval = [&](double floor_exp, std::size_t& used_bins) -> double {
    const double inv_sig = 1.0 / sigma;
    double chi2 = 0.0;
    used_bins = 0;
    for (std::size_t i = 0; i < h.x.size(); ++i) {
      const double z = (h.x[i] - mean) * inv_sig;
      const double pred = amp * std::exp(-0.5 * z * z);
      if (pred >= floor_exp) {
        const double diff = h.y[i] - pred;
        chi2 += (diff * diff) / pred;
        ++used_bins;
      }
    }
    return chi2;
  };

  std::size_t used = 0;
  double chi2 = eval(min_expected, used);
  if (used <= 3U && min_expected > 1.0) {
    chi2 = eval(1.0, used);
  }
  if (used == 0U || !std::isfinite(chi2)) {
    return 0.0;
  }
  const double ndf = static_cast<double>(used > 3U ? (used - 3U) : 1U);
  const double ratio = chi2 / ndf;
  return std::isfinite(ratio) ? ratio : 0.0;
}

[[nodiscard]] double EstimateOptimalAmplitude(const LocalHistogram& h,
                                              double mean,
                                              double sigma) noexcept {
  if (h.x.empty() || sigma <= 1e-3) {
    return 0.0;
  }
  const double inv_sig = 1.0 / sigma;
  double num = 0.0;
  double den = 0.0;
  for (std::size_t i = 0; i < h.x.size(); ++i) {
    const double z = (h.x[i] - mean) * inv_sig;
    const double g = std::exp(-0.5 * z * z);
    num += h.y[i] * g;
    den += g * g;
  }
  if (den <= 1e-12 || num <= 0.0) {
    return h.y_max;
  }
  return num / den;
}

}  // namespace

const char* ToString(ChannelQualityFlag flag) noexcept {
  switch (flag) {
    case ChannelQualityFlag::kGood:
      return "good";
    case ChannelQualityFlag::kUnconnected:
      return "unconnected";
    case ChannelQualityFlag::kNoisyEmi:
      return "noisy_emi";
    case ChannelQualityFlag::kDeadStuck:
      return "dead_stuck";
    case ChannelQualityFlag::kPedestalOutOfRange:
      return "pedestal_out_of_range";
    case ChannelQualityFlag::kUnderflowExcess:
      return "underflow_excess";
    case ChannelQualityFlag::kNonGaussian:
      return "non_gaussian";
  }
  return "dead_stuck";
}

bool ParseChannelQualityFlag(std::string_view text, ChannelQualityFlag& out) noexcept {
  if (text == "good") {
    out = ChannelQualityFlag::kGood;
    return true;
  }
  if (text == "unconnected") {
    out = ChannelQualityFlag::kUnconnected;
    return true;
  }
  if (text == "noisy_emi") {
    out = ChannelQualityFlag::kNoisyEmi;
    return true;
  }
  if (text == "dead_stuck") {
    out = ChannelQualityFlag::kDeadStuck;
    return true;
  }
  if (text == "pedestal_out_of_range") {
    out = ChannelQualityFlag::kPedestalOutOfRange;
    return true;
  }
  if (text == "underflow_excess") {
    out = ChannelQualityFlag::kUnderflowExcess;
    return true;
  }
  if (text == "non_gaussian") {
    out = ChannelQualityFlag::kNonGaussian;
    return true;
  }
  return false;
}

const char* ToString(PedestalEstimator estimator) noexcept {
  switch (estimator) {
    case PedestalEstimator::kGuoLm3x3:
      return "guo_lm_3x3";
    case PedestalEstimator::kClipped3SigmaCorrected:
      return "clipped_3sigma_corrected";
    case PedestalEstimator::kMedianMad:
      return "median_mad";
  }
  return "guo_lm_3x3";
}

bool ParsePedestalEstimator(std::string_view text, PedestalEstimator& out) noexcept {
  if (text == "guo_lm_3x3") {
    out = PedestalEstimator::kGuoLm3x3;
    return true;
  }
  if (text == "clipped_3sigma_corrected") {
    out = PedestalEstimator::kClipped3SigmaCorrected;
    return true;
  }
  if (text == "median_mad") {
    out = PedestalEstimator::kMedianMad;
    return true;
  }
  return false;
}

PedestalFitter::PedestalFitter(PedestalFitterConfig config) : config_(config) {}

ChannelQualityFlag PedestalFitter::ClassifyQuality(const ChannelPedestalResult& res,
                                                   double raw_mad) const noexcept {
  if (res.n_samples < config_.min_samples_valid || raw_mad < config_.min_mad_adc ||
      !std::isfinite(res.fit_mean) || !std::isfinite(res.fit_sigma) || res.fit_sigma <= 0.0) {
    return ChannelQualityFlag::kDeadStuck;
  }
  if (res.fit_mean < config_.pedestal_min_adc || res.fit_mean > config_.pedestal_max_adc) {
    return ChannelQualityFlag::kPedestalOutOfRange;
  }
  const double underflow_frac =
      static_cast<double>(res.underflow_count) / static_cast<double>(res.n_samples);
  if (underflow_frac > config_.max_underflow_fraction) {
    return ChannelQualityFlag::kUnderflowExcess;
  }
  if (std::isfinite(res.fit_chi2_ndf) && res.fit_chi2_ndf > config_.chi2_ndf_max) {
    return ChannelQualityFlag::kNonGaussian;
  }
  if (res.fit_sigma > config_.max_sigma_adc) {
    return ChannelQualityFlag::kNoisyEmi;
  }
  return ChannelQualityFlag::kGood;
}

ChannelPedestalResult PedestalFitter::FitChannel(std::uint8_t adm,
                                                 std::uint8_t chip,
                                                 std::uint8_t ch,
                                                 const std::vector<std::int32_t>& samples) const {
  return FitChannel(adm, chip, ch, samples.data(), samples.size());
}

ChannelPedestalResult PedestalFitter::FitChannelRaw24(std::uint8_t adm,
                                                      std::uint8_t chip,
                                                      std::uint8_t ch,
                                                      const std::uint32_t* raw_adc24,
                                                      std::size_t count) const {
  std::vector<std::int32_t> signed_samples;
  signed_samples.reserve(count);
  if (raw_adc24 != nullptr) {
    for (std::size_t i = 0; i < count; ++i) {
      signed_samples.push_back(SignExtendAdc24(raw_adc24[i]));
    }
  }
  return FitChannel(adm, chip, ch, signed_samples.data(), signed_samples.size());
}

ChannelPedestalResult PedestalFitter::FitChannel(std::uint8_t adm,
                                                 std::uint8_t chip,
                                                 std::uint8_t ch,
                                                 const std::int32_t* samples,
                                                 std::size_t count) const {
  ChannelPedestalResult res{};
  res.adm = adm;
  res.chip = chip;
  res.ch = ch;
  res.n_samples = static_cast<std::uint32_t>(count);

  if (samples == nullptr || count == 0U) {
    res.estimator_used = PedestalEstimator::kMedianMad;
    res.quality_flag = ChannelQualityFlag::kDeadStuck;
    return res;
  }

  std::vector<double> buf(count);
  std::uint32_t underflows = 0;
  for (std::size_t i = 0; i < count; ++i) {
    if (samples[i] < 0) {
      ++underflows;
    }
    buf[i] = static_cast<double>(samples[i]);
  }
  res.underflow_count = underflows;

  const double median = ComputeExactMedian(buf);
  res.median = median;

  std::vector<double> deviations(count);
  for (std::size_t i = 0; i < count; ++i) {
    deviations[i] = std::abs(static_cast<double>(samples[i]) - median);
  }
  const double mad = ComputeExactMedian(deviations);
  const double mad_sigma = kMadToSigma * mad;
  res.mad_sigma = std::isfinite(mad_sigma) ? mad_sigma : 0.0;

  // Stuck/dead guardrail: zero NaN/Inf guaranteed.
  if (count < config_.min_samples_valid || mad < config_.min_mad_adc || !std::isfinite(mad_sigma) ||
      mad_sigma <= 0.0) {
    res.fit_mean = std::isfinite(median) ? median : 0.0;
    res.fit_sigma = 0.0;
    res.fit_chi2_ndf = 0.0;
    res.estimator_used = PedestalEstimator::kMedianMad;
    res.quality_flag = ChannelQualityFlag::kDeadStuck;
    return res;
  }

  // Low-N fallback (N < 200): P2 5-iteration 3-sigma clipped mean/std * 1.0136.
  if (count < config_.min_samples_histogram) {
    double mu = median;
    double sig = mad_sigma;
    for (int iter = 0; iter < 5; ++iter) {
      const double lo = mu - 3.0 * sig;
      const double hi = mu + 3.0 * sig;
      double sum = 0.0;
      std::size_t n_in = 0;
      for (std::size_t i = 0; i < count; ++i) {
        const double v = static_cast<double>(samples[i]);
        if (v >= lo && v <= hi) {
          sum += v;
          ++n_in;
        }
      }
      if (n_in < 2U) {
        break;
      }
      const double next_mu = sum / static_cast<double>(n_in);
      double sum_sq = 0.0;
      for (std::size_t i = 0; i < count; ++i) {
        const double v = static_cast<double>(samples[i]);
        if (v >= lo && v <= hi) {
          const double d = v - next_mu;
          sum_sq += d * d;
        }
      }
      const double var = sum_sq / static_cast<double>(n_in - 1U);
      const double next_sig = std::sqrt(std::max(var, 0.0)) * kClipped3SigmaConsistencyFactor;
      if (!std::isfinite(next_mu) || !std::isfinite(next_sig) || next_sig <= 0.0) {
        break;
      }
      mu = next_mu;
      sig = next_sig;
    }

    res.fit_mean = mu;
    res.fit_sigma = sig;
    res.estimator_used = PedestalEstimator::kClipped3SigmaCorrected;
    if (count >= config_.min_samples_low_n_chi2) {
      const LocalHistogram h = BuildLocalHistogram(
          samples, count, median, mad_sigma, config_.hist_half_width_sigma, config_.min_hist_bins,
          config_.min_hist_bins, /*force_min_bins=*/true);
      const double amp = EstimateOptimalAmplitude(h, res.fit_mean, res.fit_sigma);
      res.fit_chi2_ndf = ComputePearsonChi2Ndf(h, amp, res.fit_mean, res.fit_sigma, 1.0);
    } else {
      res.fit_chi2_ndf = 0.0;
    }
    res.quality_flag = ClassifyQuality(res, mad);
    return res;
  }

  // Normal path (N >= 200): P1 Algo C.
  const LocalHistogram hist =
      BuildLocalHistogram(samples, count, median, mad_sigma, config_.hist_half_width_sigma,
                          config_.min_hist_bins, config_.max_hist_bins);

  const GaussianParams guo =
      FitGuo2011TwoPass(hist, median, mad_sigma, config_.guo_min_rel_height);

  double amp = 0.0;
  double mean = median;
  double sigma = mad_sigma;
  if (guo.ok) {
    amp = guo.amp;
    mean = guo.mean;
    sigma = guo.sigma;
  } else {
    // Mandatory valley fallback (e.g. bimodal EMI where central valley produces c >= 0):
    // seed LM directly from (0.8 * y_max, median, sigma_mad) so chi2_ndf is never zeroed.
    amp = (hist.y_max > 0.0) ? (0.8 * hist.y_max) : 1.0;
    mean = median;
    sigma = mad_sigma;
  }

  PolishLevenbergMarquardt(hist, config_.lm_iterations, amp, mean, sigma);

  if (!std::isfinite(amp) || !std::isfinite(mean) || !std::isfinite(sigma) || amp <= 0.0 ||
      sigma <= 0.0) {
    res.fit_mean = median;
    res.fit_sigma = mad_sigma;
    res.fit_chi2_ndf = 0.0;
    res.estimator_used = PedestalEstimator::kMedianMad;
  } else {
    res.fit_mean = mean;
    res.fit_chi2_ndf = ComputePearsonChi2Ndf(hist, amp, mean, sigma, 5.0);
    // Sheppard deconvolution applies only to coarse integer quantization / ultra-narrow sigmas
    // where bin width dx is comparable to sigma (dx > 0.5 * sigma); for normal fine histograms
    // (dx / sigma ~ 0.14 on N >= 200), unweighted peak-weighted LM already suppresses the small
    // bin-integration widening while remaining immune to 5% HV-ON left tails.
    if (hist.dx > 0.5 * sigma) {
      const double bin_integral_var = (hist.dx * hist.dx) / 24.0;
      const double raw_var = sigma * sigma;
      res.fit_sigma = (raw_var > bin_integral_var + 0.25 * raw_var)
                          ? std::sqrt(raw_var - bin_integral_var)
                          : sigma;
    } else {
      res.fit_sigma = sigma;
    }
    res.estimator_used = PedestalEstimator::kGuoLm3x3;
  }

  res.quality_flag = ClassifyQuality(res, mad);
  return res;
}

}  // namespace muon::calibration
