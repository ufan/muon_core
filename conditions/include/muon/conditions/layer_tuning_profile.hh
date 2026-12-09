#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "muon/conditions/conditions_store.hh"
#include "muon/conditions/detector_geometry.hh"

namespace muon::conditions {

inline constexpr const char* kLayerTuningSubsystem = "layer_tuning_profile";
inline constexpr const char* kLayerTuningDefaultTag = "default";
inline constexpr const char* kLayerTuningBlobKind = "layer_tuning_profile";
inline constexpr const char* kLayerTuningSchemaRelPath =
    "science/conditions/layer_tuning_profile.schema.json";

struct LayerTuningEntry {
  std::int32_t layer{0};
  std::string variant_id{};
  double pitch_mm{1.6};
  double drift_gap_mm{5.0};
  double ref_mesh_hv_v{880.0};
  double mpv_charge_fc{45.0};
  double seed_sn{3.0};
  double neighbor_sn{2.0};
  double min_signal_adc{20.0};
  double log_w0{4.5};
  double pos_sigma_scale{1.0};
  double drift_broadening_mm_per_slope{0.58};
  double mcs_sigma_mm{0.15};
  bool has_readout_box{false};
  Box2dMm readout_box_mm{};
  bool has_fiducial_box{false};
  Box2dMm fiducial_box_mm{};
  bool has_calib_core_box{false};
  Box2dMm calib_core_box_mm{};
  double loo_pull_mad_x{1.0};
  double loo_pull_mad_y{1.0};
  double tag_probe_eff_x{0.0};
  double tag_probe_eff_y{0.0};
};

struct LayerTuningProfilePayload {
  std::int32_t schema_version{1};
  std::string profile_id{"default"};
  std::string detector_model{"shentie"};
  std::uint64_t tuning_epoch_id{1U};
  std::string tuning_dataset_id{};
  bool qualified{false};
  std::string qualification_reason{};
  std::uint64_t tracks_evaluated{0U};
  std::string scorer_mode{"analytic_baseline"};
  bool has_scorer_threshold{false};
  double scorer_threshold{0.5};
  std::vector<LayerTuningEntry> layers{};

  [[nodiscard]] const LayerTuningEntry* FindLayer(std::int32_t layer) const noexcept {
    for (const auto& e : layers) {
      if (e.layer == layer) {
        return &e;
      }
    }
    return nullptr;
  }
};

// Builds a physically sound default LayerTuningProfilePayload from `geom` (one entry per layer,
// scaled by each layer's strip pitch, drift gap, and variant_id).
[[nodiscard]] LayerTuningProfilePayload MakeDefaultLayerTuningProfile(
    const DetectorGeometry& geom);

// Returns a copy of `geom` with any 3-zone spatial apertures, ref_mesh_hv_v, mpv_charge_fc,
// drift_gap_mm, and mcs_sigma_mm from `profile` applied cleanly per layer.
[[nodiscard]] DetectorGeometry ApplyLayerTuningToGeometry(
    const DetectorGeometry& geom,
    const LayerTuningProfilePayload& profile);

[[nodiscard]] bool ValidateLayerTuningProfilePayload(const LayerTuningProfilePayload& payload,
                                                     std::string& error_out);

[[nodiscard]] bool SerializeLayerTuningProfileJson(const LayerTuningProfilePayload& payload,
                                                   std::string& json_out,
                                                   std::string& error_out,
                                                   const std::string& contracts_root = {});

[[nodiscard]] bool ParseLayerTuningProfileJson(std::string_view json_text,
                                               LayerTuningProfilePayload& out,
                                               std::string& error_out,
                                               const std::string& contracts_root = {});

[[nodiscard]] bool LoadLayerTuningProfileFile(const std::string& json_path,
                                              LayerTuningProfilePayload& out,
                                              std::string& error_out,
                                              const std::string& contracts_root = {});

[[nodiscard]] bool PublishLayerTuningProfileIov(
    IConditionsStore& store,
    LayerTuningProfilePayload payload,
    std::int64_t valid_from_ns,
    std::string& blob_sha256_out,
    std::int64_t& iov_id_out,
    std::uint64_t& epoch_id_out,
    std::string& error_out,
    std::string_view tag = kLayerTuningDefaultTag,
    std::string_view run_id = {},
    std::string_view campaign_id = {},
    std::string_view origin_tier = "offline_tuning",
    std::int32_t revision = 1,
    std::optional<std::int64_t> valid_to_ns = std::nullopt);

}  // namespace muon::conditions
