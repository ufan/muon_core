#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "muon/calibration/baseline_extractor.hh"
#include "muon/calibration/pedestal_fitter.hh"
#include "muon/conditions/campaign_config.hh"
#include "muon/conditions/channel_map.hh"
#include "muon/conditions/conditions_store.hh"
#include "muon/conditions/schema_validator.hh"
#include "muon/edm/time.hh"

namespace muon::calibration {

inline constexpr std::string_view kTriggerThresholdConfigMetaSchemaRelPath =
    "science/conditions/trigger_threshold_config_meta.schema.json";

inline constexpr std::uint32_t kDefaultPedestalCenterAdc = 0x00004000U;
inline constexpr std::uint32_t kMaxWireThreshold24 = 0x00FFFFFFU;

// Isolates external FPGA RTL confirmation (Q2.2) for field_relative comparator sign so
// flipping between legacy two-sided and negative-going exact encoding is a 1-line config change.
enum class FieldRelativeMode : std::uint8_t {
  kLegacyTwoSided = 0,      // floor(fit_mean + k_sigma * fit_sigma) - 0x4000
  kNegativeGoingExact = 1,  // 0x4000 - floor(fit_mean - k_sigma * fit_sigma)
};

[[nodiscard]] const char* ToString(FieldRelativeMode mode) noexcept;
[[nodiscard]] bool ParseFieldRelativeMode(std::string_view text, FieldRelativeMode& out) noexcept;

struct ThresholdFormulaConfig {
  muon::conditions::FirmwareConvention firmware_convention{
      muon::conditions::FirmwareConvention::kLabAbsolute};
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

// Returns the active hardware mask wire word for `cfg.firmware_convention`.
[[nodiscard]] constexpr std::uint32_t ActiveMaskWireValue(
    const ThresholdFormulaConfig& cfg) noexcept {
  return (cfg.firmware_convention == muon::conditions::FirmwareConvention::kFieldRelative)
             ? cfg.field_relative_mask_wire
             : cfg.lab_absolute_mask_wire;
}

// Pure isolated wire threshold formula (ADR-017, Q2.2 & Q2.3):
// - kFieldRelative:
//     kLegacyTwoSided:     floor(fit_mean + k_sigma * fit_sigma) - 0x4000
//     kNegativeGoingExact: 0x4000 - floor(fit_mean - k_sigma * fit_sigma)
//   Clamped to [min_delta_adc, max_delta_adc]; values exceeding max_delta_adc return
//   `exceeds_max_delta = true` and `wire_threshold = field_relative_mask_wire`.
// - kLabAbsolute:
//     floor(fit_mean - clamp(k_sigma * fit_sigma, min_delta_adc, max_delta_adc))
//   Clamped cleanly to 24-bit unsigned [0, 0x00FFFFFF]; delta > max_delta_adc returns
//   `exceeds_max_delta = true` and `wire_threshold = lab_absolute_mask_wire`.
[[nodiscard]] WireThresholdEvaluation ComputeWireThreshold(
    double fit_mean,
    double fit_sigma,
    const ThresholdFormulaConfig& cfg) noexcept;

struct ChannelThresholdEntry {
  std::uint8_t adm{0};
  std::uint8_t chip{0};
  std::uint8_t ch{0};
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

// Metadata envelope matching science/conditions/trigger_threshold_config_meta.schema.json.
struct TriggerThresholdConfigMeta {
  int schema_version{1};
  std::string snapshot_id{};
  std::string device_id{"muon-daq"};
  std::string campaign_id{};
  std::uint64_t threshold_epoch_id{1};
  std::string pedestal_calibration_sha256{};
  std::string channel_map_sha256{};
  muon::edm::HostTimestamp created_at{};
  muon::conditions::FirmwareConvention firmware_convention{
      muon::conditions::FirmwareConvention::kLabAbsolute};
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
  FieldRelativeMode field_relative_mode{FieldRelativeMode::kLegacyTwoSided};
  bool mask_open_bond_channels{false};
  std::vector<muon::conditions::ChannelAddress> hot_strip_mask_overlay{};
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

  // Builds a TriggerThresholdConfigSnapshot from pedestal results, CampaignConfig, optional
  // authoritative ChannelMap, and optional runtime hot-strip mask overlay.
  // Enforces trigger-aware per-plane (layer x {X, Y}) and per-view (X, Y) masked budgets.
  [[nodiscard]] ThresholdBuildResult Build(
      const std::vector<ChannelPedestalResult>& pedestals,
      const muon::conditions::CampaignConfig& campaign_config,
      const muon::conditions::ChannelMap* channel_map = nullptr,
      const ThresholdBuilderOptions& options = {}) const;

  // Convenience overload accepting a full PedestalCalibrationSnapshot (propagating its SHA-256).
  [[nodiscard]] ThresholdBuildResult Build(
      const PedestalCalibrationSnapshot& pedestal_snapshot,
      const muon::conditions::CampaignConfig& campaign_config,
      const muon::conditions::ChannelMap* channel_map = nullptr,
      const ThresholdBuilderOptions& options = {}) const;
};

// Serializes TriggerThresholdConfigSnapshot into canonical metadata JSON + LF-only RFC 4180 CSV
// (header: adm,chip,ch,wire_threshold,abs_threshold,masked,reason; `csv.v1` or `csv.zst.v1`).
[[nodiscard]] bool SerializeTriggerThresholdConfig(const TriggerThresholdConfigSnapshot& snapshot,
                                                   bool compress_zstd,
                                                   std::string& meta_json_out,
                                                   std::string& payload_out,
                                                   std::string& error_out);

// Exports the exact 4-column CSV (`adm,chip,ch,wire_threshold`) directly accepted by
// `muon::daq::LoadFx3ThresholdsFromFile` and `muon_daqd --threshold-file`.
[[nodiscard]] bool ExportDaqWireThresholdCsv(const TriggerThresholdConfigSnapshot& snapshot,
                                             std::string& csv_out,
                                             std::string& error_out);

// Parses canonical 7-column TriggerThresholdConfig CSV rows.
[[nodiscard]] bool LoadTriggerThresholdEntriesFromCsv(
    std::string_view csv_text,
    std::vector<ChannelThresholdEntry>& entries_out,
    std::string& error_out);

// Loads and verifies a canonical TriggerThresholdConfigSnapshot.
[[nodiscard]] bool LoadTriggerThresholdConfigFromCanonicalPayload(
    std::string_view meta_json,
    std::string_view payload,
    const muon::conditions::SchemaValidator* validator,
    TriggerThresholdConfigSnapshot& out,
    std::string& error_out);

// Serializes, optionally validates against trigger_threshold_config_meta.schema.json, and commits
// the snapshot into IConditionsStore as kind="trigger_threshold_config".
[[nodiscard]] bool StoreTriggerThresholdConfig(const TriggerThresholdConfigSnapshot& snapshot,
                                               muon::conditions::IConditionsStore& store,
                                               const muon::conditions::SchemaValidator* validator,
                                               bool compress_zstd,
                                               std::string& blob_sha256_out,
                                               std::string& error_out);

}  // namespace muon::calibration
