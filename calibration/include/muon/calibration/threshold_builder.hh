#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "muon/calibration/baseline_extractor.hh"
#include "muon/calibration/pedestal_fitter.hh"
#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/document.hh"
#include "muon/edm/time.hh"

namespace muon::calibration {

inline constexpr std::uint32_t kDefaultPedestalCenterAdc = 0x00004000U;
inline constexpr std::uint32_t kMaxWireThreshold24 = 0x00FFFFFFU;

enum class FirmwareConvention : std::uint8_t {
  kLabAbsolute = 0,
  kFieldRelative = 1,
};

enum class FieldRelativeMode : std::uint8_t {
  kLegacyTwoSided = 0,      // floor(fit_mean + k_sigma * fit_sigma) - 0x4000
  kNegativeGoingExact = 1,  // 0x4000 - floor(fit_mean - k_sigma * fit_sigma)
};

[[nodiscard]] const char* ToString(FirmwareConvention conv) noexcept;
[[nodiscard]] bool ParseFirmwareConvention(std::string_view text,
                                           FirmwareConvention& out) noexcept;

[[nodiscard]] const char* ToString(FieldRelativeMode mode) noexcept;
[[nodiscard]] bool ParseFieldRelativeMode(std::string_view text, FieldRelativeMode& out) noexcept;

struct ChannelAddress {
  std::uint8_t adm{0};
  std::uint8_t chip{0};
  std::uint8_t ch{0};
};

struct ThresholdFormulaConfig {
  FirmwareConvention firmware_convention{FirmwareConvention::kLabAbsolute};
  FieldRelativeMode field_relative_mode{FieldRelativeMode::kLegacyTwoSided};
  double k_sigma{3.0};
  std::uint32_t min_delta_adc{128};
  std::uint32_t max_delta_adc{8192};
  std::uint32_t field_relative_mask_wire{0x00004000U};
  std::uint32_t lab_absolute_mask_wire{0x00000000U};
};

struct WireThresholdEvaluation {
  std::uint32_t wire_threshold{0};
  std::uint32_t abs_threshold{0};
  bool exceeds_max_delta{false};
  bool clamped_to_min_delta{false};
};

[[nodiscard]] constexpr std::uint32_t ActiveMaskWireValue(
    const ThresholdFormulaConfig& cfg) noexcept {
  return (cfg.firmware_convention == FirmwareConvention::kFieldRelative)
             ? cfg.field_relative_mask_wire
             : cfg.lab_absolute_mask_wire;
}

[[nodiscard]] WireThresholdEvaluation ComputeWireThreshold(
    double fit_mean,
    double fit_sigma,
    const ThresholdFormulaConfig& cfg) noexcept;

struct ThresholdPolicyConfig {
  std::string preset_origin{"field_tbm_4sigma"};
  FirmwareConvention firmware_convention{FirmwareConvention::kFieldRelative};
  double k_sigma{4.0};
  std::uint32_t min_delta_adc{128};
  std::uint32_t max_delta_adc{8192};
  std::uint32_t field_relative_mask_wire{0x00004000U};
  std::uint32_t lab_absolute_mask_wire{0x00000000U};
  std::uint32_t fired_strips{2};
  std::uint32_t trigger_layers{3};
  double plane_warn_masked_frac{0.05};
  double plane_max_masked_frac{0.15};
  double view_max_masked_frac{0.10};
  std::uint32_t min_healthy_x_planes{2};
  std::uint32_t min_healthy_y_planes{2};
  std::vector<ChannelAddress> manual_mask_channels{};
};

[[nodiscard]] ThresholdPolicyConfig MakeDefaultFieldTbm4SigmaPolicy();
[[nodiscard]] ThresholdPolicyConfig MakeDefaultLab3SigmaPolicy();

struct ChannelThresholdEntry {
  std::uint8_t adm{0};
  std::uint8_t chip{0};
  std::uint8_t ch{0};
  double pedestal_mean_adc{16384.0};
  double threshold_delta_adc{128.0};
  std::uint32_t wire_threshold{0};
  std::uint32_t abs_threshold{0};
  bool masked{false};
  std::string reason{"ok"};
};

struct PlaneBudgetStatus {
  std::int8_t layer{-1};
  char axis{'-'};
  std::uint32_t connected_count{0};
  std::uint32_t masked_count{0};
  double masked_frac{0.0};
  bool warning{false};
  bool exceeded{false};
};

struct TriggerThresholdConfigMeta {
  int schema_version{1};
  std::string snapshot_id{};
  std::string device_id{"muon-daq"};
  std::string campaign_id{};
  std::uint64_t threshold_epoch_id{1};
  std::string pedestal_calibration_sha256{};
  std::string channel_map_sha256{};
  muon::edm::HostTimestamp created_at{};
  FirmwareConvention firmware_convention{FirmwareConvention::kLabAbsolute};
  std::string preset_origin{};
  double k_sigma{3.0};
  std::uint32_t min_delta_adc{128};
  std::uint32_t max_delta_adc{8192};
  std::uint32_t mask_wire_value{0};
  std::uint32_t fired_strips{2};
  std::uint32_t trigger_layers{3};
  std::uint32_t channel_count{0};
  std::uint32_t masked_total_count{0};
  std::uint32_t masked_unconnected_count{0};
  std::uint32_t masked_noisy_count{0};
  std::uint32_t masked_hot_overlay_count{0};
  double max_plane_masked_frac{0.0};
  bool budget_passed{false};
  std::string payload_format{"csv.v1"};
  std::string payload_sha256{};
};

struct TriggerThresholdConfigSnapshot {
  TriggerThresholdConfigMeta meta{};
  std::vector<ChannelThresholdEntry> channels{};
};

struct ThresholdBuilderOptions {
  std::string snapshot_id{};
  std::string device_id{"muon-daq"};
  std::string campaign_id{};
  std::uint64_t threshold_epoch_id{1};
  std::string pedestal_calibration_sha256{};
  std::string channel_map_sha256{};
  FieldRelativeMode field_relative_mode{FieldRelativeMode::kLegacyTwoSided};
  bool mask_open_bond_channels{false};
  std::vector<ChannelAddress> hot_strip_mask_overlay{};
};

struct ThresholdBuildResult {
  bool ok{false};
  std::string error{};
  TriggerThresholdConfigSnapshot snapshot{};
  std::vector<PlaneBudgetStatus> plane_budgets{};
  std::uint32_t healthy_x_planes{0};
  std::uint32_t healthy_y_planes{0};
  std::vector<std::string> warnings{};
  std::vector<std::string> budget_failures{};
};

class ThresholdBuilder {
 public:
  ThresholdBuilder() = default;

  [[nodiscard]] ThresholdBuildResult Build(
      const std::vector<ChannelPedestalResult>& pedestals,
      const ThresholdPolicyConfig& policy,
      const muon::conditions::v3::PlanarChannelMap* channel_map = nullptr,
      const ThresholdBuilderOptions& options = {},
      const muon::conditions::v3::PlanarTriggerLogic* trigger_logic = nullptr) const;

  [[nodiscard]] ThresholdBuildResult Build(
      const PedestalCalibrationSnapshot& pedestal_snapshot,
      const ThresholdPolicyConfig& policy,
      const muon::conditions::v3::PlanarChannelMap* channel_map = nullptr,
      const ThresholdBuilderOptions& options = {},
      const muon::conditions::v3::PlanarTriggerLogic* trigger_logic = nullptr) const;
};

// Converts TriggerThresholdConfigSnapshot into a 100% board-independent v3 ConditionDocument
// (`planar.trigger_threshold.v1`: adm,chip,ch,pedestal_mean_adc,threshold_delta_adc,masked,mask_reason)
// with an ADR-029 [calibration] certificate.
[[nodiscard]] bool ToPlanarTriggerThresholdConditionDocument(
    const TriggerThresholdConfigSnapshot& snapshot,
    const std::vector<std::string>& source_files,
    const std::map<std::string, std::string>& upstream_conditions,
    std::string_view detector_model,
    muon::conditions::v3::ConditionDocument& doc_out,
    std::string& error_out);

[[nodiscard]] bool WriteCandidateThresholdDocument(
    const muon::conditions::v3::ConditionDocument& doc,
    const std::string& out_file_or_dir,
    const std::string& out_candidate_overlay_db,
    std::int64_t valid_from_utc_ns,
    std::string& written_file_out,
    std::string& payload_sha256_out,
    std::string& error_out);

[[nodiscard]] bool SerializeTriggerThresholdConfig(const TriggerThresholdConfigSnapshot& snapshot,
                                                   bool compress_zstd,
                                                   std::string& meta_json_out,
                                                   std::string& payload_out,
                                                   std::string& error_out);

[[nodiscard]] bool ExportDaqWireThresholdCsv(const TriggerThresholdConfigSnapshot& snapshot,
                                             std::string& csv_out,
                                             std::string& error_out);

[[nodiscard]] bool LoadTriggerThresholdEntriesFromCsv(
    std::string_view csv_text,
    std::vector<ChannelThresholdEntry>& entries_out,
    std::string& error_out);

[[nodiscard]] bool LoadTriggerThresholdConfigFromCanonicalPayload(
    std::string_view meta_json,
    std::string_view payload,
    TriggerThresholdConfigSnapshot& out,
    std::string& error_out);

}  // namespace muon::calibration

namespace muon::conditions {
using FirmwareConvention = muon::calibration::FirmwareConvention;
}  // namespace muon::conditions
