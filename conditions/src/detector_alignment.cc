#include "muon/conditions/detector_alignment.hh"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <limits>
#include <set>

#include <nlohmann/json.hpp>

#include "muon/conditions/cached_iov_resolver.hh"
#include "muon/conditions/schema_validator.hh"

namespace muon::conditions {
namespace {

bool IsValidTriggerReason(std::string_view r) noexcept {
  return r == "initial_commission" || r == "pose_shift_settled" || r == "post_shock_settled" ||
         r == "periodic_qc_drift" || r == "manual_calibration";
}

}  // namespace

bool ValidateDetectorAlignmentPayload(const DetectorAlignmentPayload& payload,
                                      std::string& error_out) {
  if (payload.schema_version != 1) {
    error_out = "DetectorAlignmentPayload schema_version must be 1";
    return false;
  }
  if (payload.detector_model.empty()) {
    error_out = "DetectorAlignmentPayload detector_model must be non-empty";
    return false;
  }
  if (payload.geometry_epoch_id < 1U) {
    error_out = "DetectorAlignmentPayload geometry_epoch_id must be >= 1";
    return false;
  }
  if (!payload.trigger_reason.empty() && !IsValidTriggerReason(payload.trigger_reason)) {
    error_out = "DetectorAlignmentPayload invalid trigger_reason '" + payload.trigger_reason + "'";
    return false;
  }
  if (payload.layer_count < 3U || payload.layers.size() != payload.layer_count) {
    error_out = "DetectorAlignmentPayload layer_count (" + std::to_string(payload.layer_count) +
                ") must be >= 3 and match layers.size() (" +
                std::to_string(payload.layers.size()) + ")";
    return false;
  }
  if (!std::isfinite(payload.condition_number) || payload.condition_number < 0.0 ||
      !std::isfinite(payload.rms_residual_before_mm) || payload.rms_residual_before_mm < 0.0 ||
      !std::isfinite(payload.rms_residual_after_mm) || payload.rms_residual_after_mm < 0.0 ||
      !std::isfinite(payload.twist_weak_mode_mrad_per_m) ||
      !std::isfinite(payload.z_sag_slope_mm)) {
    error_out = "DetectorAlignmentPayload contains non-finite or negative summary diagnostic";
    return false;
  }

  std::set<std::int32_t> seen_layers;
  for (const auto& le : payload.layers) {
    if (le.layer < 0 || static_cast<std::uint32_t>(le.layer) >= payload.layer_count) {
      error_out = "DetectorAlignmentPayload layer index out of range: " + std::to_string(le.layer);
      return false;
    }
    if (!seen_layers.insert(le.layer).second) {
      error_out = "DetectorAlignmentPayload duplicate layer entry: " + std::to_string(le.layer);
      return false;
    }
    if (!std::isfinite(le.dx_mm) || !std::isfinite(le.dy_mm) || !std::isfinite(le.dz_mm) ||
        !std::isfinite(le.dphi_rad) || !std::isfinite(le.sigma_dx_mm) || le.sigma_dx_mm < 0.0 ||
        !std::isfinite(le.sigma_dy_mm) || le.sigma_dy_mm < 0.0 ||
        !std::isfinite(le.sigma_dphi_rad) || le.sigma_dphi_rad < 0.0) {
      error_out = "DetectorAlignmentPayload layer " + std::to_string(le.layer) +
                  " has non-finite alignment values or negative uncertainties";
      return false;
    }
  }
  return true;
}

bool SerializeDetectorAlignmentJson(const DetectorAlignmentPayload& payload,
                                    std::string& json_out,
                                    std::string& error_out,
                                    const std::string& contracts_root) {
  if (!ValidateDetectorAlignmentPayload(payload, error_out)) {
    return false;
  }

  nlohmann::json layers_arr = nlohmann::json::array();
  for (const auto& le : payload.layers) {
    layers_arr.push_back({
        {"layer", le.layer},
        {"dx_mm", le.dx_mm},
        {"dy_mm", le.dy_mm},
        {"dz_mm", le.dz_mm},
        {"dphi_rad", le.dphi_rad},
        {"sigma_dx_mm", le.sigma_dx_mm},
        {"sigma_dy_mm", le.sigma_dy_mm},
        {"sigma_dphi_rad", le.sigma_dphi_rad},
        {"mean_res_x_before_mm", le.mean_res_x_before_mm},
        {"mean_res_x_after_mm", le.mean_res_x_after_mm},
        {"mean_res_y_before_mm", le.mean_res_y_before_mm},
        {"mean_res_y_after_mm", le.mean_res_y_after_mm},
    });
  }

  nlohmann::json j{
      {"schema_version", payload.schema_version},
      {"detector_model", payload.detector_model},
      {"geometry_epoch_id", payload.geometry_epoch_id},
      {"base_geometry_sha256", payload.base_geometry_sha256},
      {"trigger_reason",
       payload.trigger_reason.empty() ? std::string("manual_calibration") : payload.trigger_reason},
      {"layer_count", payload.layer_count},
      {"pinned_translation_layers", payload.pinned_translation_layers},
      {"pinned_rotation_layers", payload.pinned_rotation_layers},
      {"tracks_used", payload.tracks_used},
      {"iterations_run", payload.iterations_run},
      {"converged", payload.converged},
      {"shadow_canary_passed", payload.shadow_canary_passed},
      {"shadow_canary_reason", payload.shadow_canary_reason},
      {"condition_number", payload.condition_number},
      {"rms_residual_before_mm", payload.rms_residual_before_mm},
      {"rms_residual_after_mm", payload.rms_residual_after_mm},
      {"twist_weak_mode_mrad_per_m", payload.twist_weak_mode_mrad_per_m},
      {"z_sag_slope_mm", payload.z_sag_slope_mm},
      {"layers", std::move(layers_arr)},
  };
  if (!payload.covariance_row_major.empty()) {
    j["covariance_row_major"] = payload.covariance_row_major;
  }

  json_out = j.dump(2) + "\n";

  if (!contracts_root.empty()) {
    std::error_code ec;
    const auto schema_p =
        std::filesystem::path(contracts_root) / kDetectorAlignmentSchemaRelPath;
    if (std::filesystem::exists(schema_p, ec)) {
      const SchemaValidator validator(contracts_root);
      if (!validator.ValidateJsonString(kDetectorAlignmentSchemaRelPath, json_out, error_out)) {
        return false;
      }
    }
  }
  return true;
}

bool ParseDetectorAlignmentJson(std::string_view json_text,
                                DetectorAlignmentPayload& out,
                                std::string& error_out,
                                const std::string& contracts_root) {
  if (!contracts_root.empty()) {
    std::error_code ec;
    const auto schema_p =
        std::filesystem::path(contracts_root) / kDetectorAlignmentSchemaRelPath;
    if (std::filesystem::exists(schema_p, ec)) {
      const SchemaValidator validator(contracts_root);
      if (!validator.ValidateJsonString(kDetectorAlignmentSchemaRelPath, json_text, error_out)) {
        return false;
      }
    }
  }

  try {
    const auto j = nlohmann::json::parse(json_text);
    if (!j.is_object()) {
      error_out = "detector_alignment JSON root must be an object";
      return false;
    }
    DetectorAlignmentPayload p;
    p.schema_version = j.value("schema_version", 1);
    p.detector_model = j.value("detector_model", std::string{});
    p.geometry_epoch_id = j.value("geometry_epoch_id", static_cast<std::uint64_t>(1U));
    p.base_geometry_sha256 = j.value("base_geometry_sha256", std::string{});
    p.trigger_reason = j.value("trigger_reason", std::string("manual_calibration"));
    p.layer_count = j.value("layer_count", static_cast<std::uint32_t>(0U));
    if (j.contains("pinned_translation_layers") && j["pinned_translation_layers"].is_array()) {
      p.pinned_translation_layers =
          j["pinned_translation_layers"].get<std::vector<std::int32_t>>();
    }
    if (j.contains("pinned_rotation_layers") && j["pinned_rotation_layers"].is_array()) {
      p.pinned_rotation_layers = j["pinned_rotation_layers"].get<std::vector<std::int32_t>>();
    }
    p.tracks_used = j.value("tracks_used", static_cast<std::uint64_t>(0U));
    p.iterations_run = j.value("iterations_run", static_cast<std::uint32_t>(0U));
    p.converged = j.value("converged", false);
    p.shadow_canary_passed = j.value("shadow_canary_passed", false);
    p.shadow_canary_reason = j.value("shadow_canary_reason", std::string{});
    p.condition_number = j.value("condition_number", 0.0);
    p.rms_residual_before_mm = j.value("rms_residual_before_mm", 0.0);
    p.rms_residual_after_mm = j.value("rms_residual_after_mm", 0.0);
    p.twist_weak_mode_mrad_per_m = j.value("twist_weak_mode_mrad_per_m", 0.0);
    p.z_sag_slope_mm = j.value("z_sag_slope_mm", 0.0);

    if (!j.contains("layers") || !j["layers"].is_array()) {
      error_out = "detector_alignment JSON missing 'layers' array";
      return false;
    }
    p.layers.reserve(j["layers"].size());
    for (const auto& lj : j["layers"]) {
      if (!lj.is_object()) {
        error_out = "detector_alignment layer entry must be an object";
        return false;
      }
      LayerAlignmentEntry le;
      le.layer = lj.at("layer").get<std::int32_t>();
      le.dx_mm = lj.at("dx_mm").get<double>();
      le.dy_mm = lj.at("dy_mm").get<double>();
      le.dz_mm = lj.value("dz_mm", 0.0);
      le.dphi_rad = lj.at("dphi_rad").get<double>();
      le.sigma_dx_mm = lj.value("sigma_dx_mm", 0.0);
      le.sigma_dy_mm = lj.value("sigma_dy_mm", 0.0);
      le.sigma_dphi_rad = lj.value("sigma_dphi_rad", 0.0);
      le.mean_res_x_before_mm = lj.value("mean_res_x_before_mm", 0.0);
      le.mean_res_x_after_mm = lj.value("mean_res_x_after_mm", 0.0);
      le.mean_res_y_before_mm = lj.value("mean_res_y_before_mm", 0.0);
      le.mean_res_y_after_mm = lj.value("mean_res_y_after_mm", 0.0);
      p.layers.push_back(le);
    }
    if (p.layer_count == 0U) {
      p.layer_count = static_cast<std::uint32_t>(p.layers.size());
    }
    if (j.contains("covariance_row_major") && j["covariance_row_major"].is_array()) {
      p.covariance_row_major = j["covariance_row_major"].get<std::vector<double>>();
    }

    if (!ValidateDetectorAlignmentPayload(p, error_out)) {
      return false;
    }
    out = std::move(p);
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("ParseDetectorAlignmentJson failed: ") + ex.what();
    return false;
  }
}

bool PublishDetectorAlignmentIov(IConditionsStore& store,
                                 DetectorAlignmentPayload payload,
                                 std::int64_t valid_from_ns,
                                 std::string& blob_sha256_out,
                                 std::int64_t& iov_id_out,
                                 std::uint64_t& epoch_id_out,
                                 std::string& error_out,
                                 std::string_view tag,
                                 std::string_view run_id,
                                 std::string_view campaign_id,
                                 std::string_view origin_tier,
                                 std::int32_t revision,
                                 std::optional<std::int64_t> valid_to_ns) {
  if (!store.IsOpen()) {
    error_out = "PublishDetectorAlignmentIov: conditions store is not open";
    return false;
  }

  // Auto-increment geometry_epoch_id from latest causal alignment IOV when requested (`0`).
  if (payload.geometry_epoch_id == 0U) {
    std::optional<IovRecord> prev_iov;
    std::string resolve_err;
    if (store.ResolveIovAt(kDetectorAlignmentSubsystem, tag, kLatestCausalQueryNs, prev_iov,
                           resolve_err) &&
        prev_iov.has_value()) {
      BlobRecord prev_blob;
      DetectorAlignmentPayload prev_payload;
      if (store.GetBlob(prev_iov->blob_sha256, prev_blob, resolve_err) &&
          ParseDetectorAlignmentJson(prev_blob.bytes, prev_payload, resolve_err)) {
        payload.geometry_epoch_id = prev_payload.geometry_epoch_id + 1U;
      }
    }
    if (payload.geometry_epoch_id == 0U) {
      payload.geometry_epoch_id = 2U;  // Epoch 1 = nominal unaligned base geometry.
    }
  }

  std::string json_bytes;
  if (!SerializeDetectorAlignmentJson(payload, json_bytes, error_out)) {
    return false;
  }

  const nlohmann::json meta{
      {"detector_model", payload.detector_model},
      {"geometry_epoch_id", payload.geometry_epoch_id},
      {"trigger_reason", payload.trigger_reason},
      {"tracks_used", payload.tracks_used},
      {"shadow_canary_passed", payload.shadow_canary_passed},
      {"rms_residual_before_mm", payload.rms_residual_before_mm},
      {"rms_residual_after_mm", payload.rms_residual_after_mm},
  };

  if (!store.PutBlob(kDetectorAlignmentBlobKind, json_bytes, meta.dump(), blob_sha256_out,
                     error_out, "json", valid_from_ns > 0 ? valid_from_ns : 0)) {
    return false;
  }

  IovRecord iov;
  iov.subsystem = kDetectorAlignmentSubsystem;
  iov.tag = std::string(tag);
  iov.valid_from_ns = valid_from_ns;
  iov.valid_to_ns = valid_to_ns;
  iov.blob_sha256 = blob_sha256_out;
  iov.run_id = std::string(run_id);
  iov.campaign_id = std::string(campaign_id);
  iov.revision = revision;
  iov.origin_tier = std::string(origin_tier);

  if (!store.PublishIov(iov, iov_id_out, error_out)) {
    return false;
  }
  epoch_id_out = payload.geometry_epoch_id;
  return true;
}

}  // namespace muon::conditions
