#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "muon/conditions/channel_map.hh"
#include "muon/conditions/conditions_store.hh"
#include "muon/preprocess/decoded_board_frame.hh"
#include "muon/preprocess/preprocess_runner.hh"

namespace muon::preprocess {

enum class ConditionsMode {
  kOnlineCausal = 0,       // Resolves latest causal rev=1 IOV at t_utc_ns
  kOfflineBracketed = 1,   // Linearly interpolates between bracketing before/after 0x0F IOVs
};

enum class SignalPolarity {
  kSymmetricMagnitude = 0,  // |adc_signed - pedestal_mean|
  kPositiveGoing = 1,       // adc_signed - pedestal_mean
  kNegativeGoing = 2,       // pedestal_mean - adc_signed
};

// Matches core/contracts/science/conditions/signal_threshold_config.schema.json (ADR-018).
struct SignalThresholdConfig {
  int schema_version{1};
  double seed_sn_sigma{5.0};
  double neighbor_sn_sigma{3.0};
  double min_seed_charge_adc{64.0};
  bool apply_gas_gain_correction{true};
  ConditionsMode conditions_mode{ConditionsMode::kOnlineCausal};
  SignalPolarity polarity{SignalPolarity::kSymmetricMagnitude};
};

// Matches core/contracts/science/conditions/gas_gain_env.schema.json (ADR-018).
struct GasGainEnvSnapshot {
  double box_temperature_c{25.0};
  double box_humidity_rh{40.0};
  double box_pressure_gauge_kpa{0.0};
  double ambient_baro_kpa{101.325};
  double mean_mesh_voltage_v{880.0};
  double drift_voltage_v{980.0};
  double gain_scale_factor{1.0};
};

// Computes relative Micromegas Townsend gas gain factor G / G_ref from HV mesh voltage,
// internal detector-box temperature (Celsius), and gas-box absolute pressure (kPa).
[[nodiscard]] double ComputeTownsendGainScaleFactor(double box_temperature_c,
                                                    double box_pressure_gauge_kpa,
                                                    double ambient_baro_kpa,
                                                    double mean_mesh_voltage_v,
                                                    double ref_temperature_c = 25.0,
                                                    double ref_abs_pressure_kpa = 101.325,
                                                    double ref_mesh_voltage_v = 880.0) noexcept;

struct CalibratedHit {
  std::uint8_t adm{0};
  std::uint8_t chip{0};
  std::uint8_t ch{0};       // 0..127 (0-based channel index)
  std::int8_t layer{-1};
  char axis{'-'};
  std::int16_t strip{-1};
  std::int32_t adc_signed{0};
  double pedestal_mean_adc{16384.0};
  double pedestal_sigma_adc{10.0};
  double raw_delta_adc{0.0};
  double gain_scale_factor{1.0};
  double calibrated_charge_adc{0.0};
  double signal_to_noise{0.0};
  bool is_seed{false};      // true = passed seed_sn_sigma; false = adjacent neighbor strip
};

struct CalibratedBoardFrame {
  std::string run_id{};
  std::uint8_t source_index{0};
  std::uint64_t event_key{0};
  std::uint64_t unwrapped_device_ticks{0};
  std::int64_t event_time_utc_ns{0};
  ConditionsMode conditions_mode{ConditionsMode::kOnlineCausal};
  std::string pedestal_before_sha256{};
  std::string pedestal_after_sha256{};
  std::string gas_gain_sha256{};
  double gain_scale_factor{1.0};
  bool pedestal_fallback{false};  // true = no pedestal IOV resolved; static defaults used
  std::uint32_t raw_hit_count{0};
  std::vector<CalibratedHit> selected_hits{};
};

struct HitCalibratorOptions {
  SignalThresholdConfig thresholds{};
  std::string pedestal_subsystem{"pedestal"};
  std::string pedestal_tag{"default"};
  std::string gas_gain_subsystem{"gas_gain_env"};
  std::string gas_gain_tag{"default"};
  double default_pedestal_mean_adc{16384.0};
  double default_pedestal_sigma_adc{32.0};
  // Anchor mapping unwrapped_device_ticks -> event_time_utc_ns when host correlation is linear.
  std::int64_t run_start_utc_ns{0};
};

// Shared online/offline Level-2 -> calibrated-hit processor (ADR-018).
// Leaves upstream DecodedBoardFrame 100% lossless (so muon_dqm sees unfiltered strips) and
// applies time-indexed PedestalCalibration(t), GasGainEnv(t), and dual seed/neighbor S/N cuts.
class HitCalibrator {
 public:
  HitCalibrator(HitCalibratorOptions options,
                const muon::conditions::IConditionsStore* store = nullptr,
                std::optional<muon::conditions::ChannelMap> channel_map = std::nullopt);
  ~HitCalibrator();

  HitCalibrator(const HitCalibrator&) = delete;
  HitCalibrator& operator=(const HitCalibrator&) = delete;

  [[nodiscard]] bool CalibrateFrame(const DecodedBoardFrame& frame,
                                    std::int64_t event_time_utc_ns,
                                    CalibratedBoardFrame& out,
                                    std::string& error_out);

  [[nodiscard]] std::uint64_t frames_calibrated() const noexcept;
  [[nodiscard]] std::uint64_t raw_hits_seen() const noexcept;
  // Cosmic frames calibrated with static default pedestals because no IOV resolved.
  [[nodiscard]] std::uint64_t frames_without_pedestal_iov() const noexcept;
  [[nodiscard]] std::uint64_t calibrated_hits_selected() const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Adapter allowing HitCalibrator to attach directly to PreprocessRunner as an IDecodedFrameSink.
class CalibratingFrameSink final : public IDecodedFrameSink {
 public:
  using Callback = std::function<void(const CalibratedBoardFrame&)>;

  CalibratingFrameSink(HitCalibrator& calibrator,
                       std::int64_t run_start_utc_ns,
                       Callback on_calibrated = {},
                       IDecodedFrameSink* passthrough_raw_sink = nullptr);

  void OnDecodedFrame(const DecodedBoardFrame& frame) override;

  [[nodiscard]] std::uint64_t error_count() const noexcept { return error_count_; }
  [[nodiscard]] const std::string& last_error() const noexcept { return last_error_; }

 private:
  HitCalibrator& calibrator_;
  std::int64_t run_start_utc_ns_{0};
  bool has_tick_anchor_{false};
  std::uint64_t first_unwrapped_ticks_{0};
  Callback on_calibrated_;
  IDecodedFrameSink* passthrough_raw_sink_{nullptr};
  std::uint64_t error_count_{0};
  std::string last_error_{};
};

}  // namespace muon::preprocess
