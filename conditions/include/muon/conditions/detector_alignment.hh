#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "muon/conditions/conditions_store.hh"

namespace muon::conditions {

inline constexpr const char* kDetectorAlignmentSubsystem = "detector_alignment";
inline constexpr const char* kDetectorAlignmentDefaultTag = "internal";
inline constexpr const char* kDetectorAlignmentBlobKind = "detector_alignment";
inline constexpr const char* kDetectorAlignmentSchemaRelPath =
    "science/conditions/detector_alignment.schema.json";

struct LayerAlignmentEntry {
  std::int32_t layer{0};
  double dx_mm{0.0};
  double dy_mm{0.0};
  double dz_mm{0.0};
  double dphi_rad{0.0};
  double sigma_dx_mm{0.0};
  double sigma_dy_mm{0.0};
  double sigma_dphi_rad{0.0};
  double mean_res_x_before_mm{0.0};
  double mean_res_x_after_mm{0.0};
  double mean_res_y_before_mm{0.0};
  double mean_res_y_after_mm{0.0};
};

struct DetectorAlignmentPayload {
  std::int32_t schema_version{1};
  std::string detector_model{"shentie"};
  std::uint64_t geometry_epoch_id{1U};
  std::string base_geometry_sha256{};
  // Enumerated physical/operational cause:
  //   "initial_commission" | "pose_shift_settled" | "post_shock_settled" |
  //   "periodic_qc_drift"  | "manual_calibration"
  std::string trigger_reason{"manual_calibration"};
  std::uint32_t layer_count{3U};
  std::vector<std::int32_t> pinned_translation_layers{0, 2};
  std::vector<std::int32_t> pinned_rotation_layers{0};
  std::uint64_t tracks_used{0U};
  std::uint32_t iterations_run{0U};
  bool converged{false};
  bool shadow_canary_passed{false};
  std::string shadow_canary_reason{};
  double condition_number{0.0};
  double rms_residual_before_mm{0.0};
  double rms_residual_after_mm{0.0};
  double twist_weak_mode_mrad_per_m{0.0};
  double z_sag_slope_mm{0.0};
  std::vector<LayerAlignmentEntry> layers{};
  std::vector<double> covariance_row_major{};
};

[[nodiscard]] bool ValidateDetectorAlignmentPayload(const DetectorAlignmentPayload& payload,
                                                    std::string& error_out);

[[nodiscard]] bool SerializeDetectorAlignmentJson(const DetectorAlignmentPayload& payload,
                                                  std::string& json_out,
                                                  std::string& error_out,
                                                  const std::string& contracts_root = {});

[[nodiscard]] bool ParseDetectorAlignmentJson(std::string_view json_text,
                                              DetectorAlignmentPayload& out,
                                              std::string& error_out,
                                              const std::string& contracts_root = {});

// Publishes a validated `detector_alignment` JSON blob + IOV into `store`.
// Automatically assigns `geometry_epoch_id = prev_epoch + 1` when `payload.geometry_epoch_id == 0`.
[[nodiscard]] bool PublishDetectorAlignmentIov(
    IConditionsStore& store,
    DetectorAlignmentPayload payload,
    std::int64_t valid_from_ns,
    std::string& blob_sha256_out,
    std::int64_t& iov_id_out,
    std::uint64_t& epoch_id_out,
    std::string& error_out,
    std::string_view tag = kDetectorAlignmentDefaultTag,
    std::string_view run_id = {},
    std::string_view campaign_id = {},
    std::string_view origin_tier = "online_causal",
    std::int32_t revision = 1,
    std::optional<std::int64_t> valid_to_ns = std::nullopt);

}  // namespace muon::conditions
