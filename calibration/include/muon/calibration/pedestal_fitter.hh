#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

namespace muon::calibration {

inline constexpr std::uint32_t kAdc24Mask = 0x00FFFFFFU;
inline constexpr std::uint32_t kAdc24SignBit = 0x00800000U;
inline constexpr std::int32_t kAdc24Modulus = 0x01000000;

// Sign-extends a 24-bit unsigned two's-complement ADC word into signed int32:
// [0x000000..0x7FFFFF] -> [0..+8388607], [0x800000..0xFFFFFF] -> [-8388608..-1].
[[nodiscard]] constexpr std::int32_t SignExtendAdc24(std::uint32_t adc_raw) noexcept {
  const std::uint32_t masked = adc_raw & kAdc24Mask;
  return (masked >= kAdc24SignBit)
             ? static_cast<std::int32_t>(masked) - kAdc24Modulus
             : static_cast<std::int32_t>(masked);
}

enum class ChannelQualityFlag : std::uint8_t {
  kGood = 0,
  kUnconnected = 1,
  kNoisyEmi = 2,
  kDeadStuck = 3,
  kPedestalOutOfRange = 4,
  kUnderflowExcess = 5,
  kNonGaussian = 6,
};

enum class PedestalEstimator : std::uint8_t {
  kGuoLm3x3 = 0,
  kClipped3SigmaCorrected = 1,
  kMedianMad = 2,
};

[[nodiscard]] const char* ToString(ChannelQualityFlag flag) noexcept;
[[nodiscard]] bool ParseChannelQualityFlag(std::string_view text,
                                           ChannelQualityFlag& out) noexcept;

[[nodiscard]] const char* ToString(PedestalEstimator estimator) noexcept;
[[nodiscard]] bool ParsePedestalEstimator(std::string_view text,
                                          PedestalEstimator& out) noexcept;

struct ChannelPedestalResult {
  std::uint8_t adm{0};
  std::uint8_t chip{0};
  std::uint8_t ch{0};  // 0-based channel index [0..127]
  std::uint32_t n_samples{0};
  std::uint32_t underflow_count{0};
  double fit_mean{0.0};
  double fit_sigma{0.0};
  double fit_chi2_ndf{0.0};
  double median{0.0};
  double mad_sigma{0.0};
  PedestalEstimator estimator_used{PedestalEstimator::kGuoLm3x3};
  ChannelQualityFlag quality_flag{ChannelQualityFlag::kGood};
  bool possible_open_bond{false};
  bool unexpected_unconnected_noise{false};
};

struct PedestalFitterConfig {
  std::uint32_t min_samples_valid{10};
  std::uint32_t min_samples_histogram{200};
  std::uint32_t min_samples_low_n_chi2{50};
  double min_mad_adc{1.0};
  double pedestal_min_adc{8192.0};
  double pedestal_max_adc{24576.0};
  double max_underflow_fraction{0.05};
  double chi2_ndf_max{10.0};
  double max_sigma_adc{3072.0};
  double hist_half_width_sigma{4.0};
  int min_hist_bins{16};
  int max_hist_bins{64};
  double guo_min_rel_height{0.2};
  int lm_iterations{5};
};

// Zero-dependency C++17 P1 Algo C pedestal fitter (ADR-017 Layer 4):
// Signed-24b nth_element Median/MAD -> adaptive 16-64 bin local histogram (+/-4*sigma_MAD) ->
// Guo 2011 2-pass weighted parabolic log-Gaussian seed (with MAD-seed bimodal valley fallback) ->
// 5-iteration damped 3x3 Levenberg-Marquardt nonlinear least-squares polish + Pearson chi2/ndf.
// Falls back to P2 5-iteration 3-sigma clipped mean/std * 1.0136 when N < 200.
class PedestalFitter {
 public:
  explicit PedestalFitter(PedestalFitterConfig config = {});

  [[nodiscard]] const PedestalFitterConfig& config() const noexcept { return config_; }

  // Fits a single channel from signed 24-bit ADC samples (SignExtendAdc24 already applied).
  [[nodiscard]] ChannelPedestalResult FitChannel(std::uint8_t adm,
                                                 std::uint8_t chip,
                                                 std::uint8_t ch,
                                                 const std::int32_t* samples,
                                                 std::size_t count) const;

  [[nodiscard]] ChannelPedestalResult FitChannel(std::uint8_t adm,
                                                 std::uint8_t chip,
                                                 std::uint8_t ch,
                                                 const std::vector<std::int32_t>& samples) const;

  // Convenience overload accepting raw 24-bit unsigned ADC words (applies SignExtendAdc24).
  [[nodiscard]] ChannelPedestalResult FitChannelRaw24(std::uint8_t adm,
                                                      std::uint8_t chip,
                                                      std::uint8_t ch,
                                                      const std::uint32_t* raw_adc24,
                                                      std::size_t count) const;

 private:
  [[nodiscard]] ChannelQualityFlag ClassifyQuality(const ChannelPedestalResult& res,
                                                   double raw_mad) const noexcept;

  PedestalFitterConfig config_{};
};

}  // namespace muon::calibration
