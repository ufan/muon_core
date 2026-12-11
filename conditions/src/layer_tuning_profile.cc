#include "muon/conditions/layer_tuning_profile.hh"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <iterator>
#include <set>

#include <nlohmann/json.hpp>

#include "muon/conditions/schema_validator.hh"

namespace muon::conditions {

namespace {

nlohmann::json BoxToJson(const Box2dMm& b) {
  return nlohmann::json::array({b.min_x_mm, b.max_x_mm, b.min_y_mm, b.max_y_mm});
}

bool TryReadBox(const nlohmann::json& j, const char* key, Box2dMm& out) {
  if (!j.contains(key) || !j[key].is_array() || j[key].size() != 4U) {
    return false;
  }
  out.min_x_mm = j[key][0].get<double>();
  out.max_x_mm = j[key][1].get<double>();
  out.min_y_mm = j[key][2].get<double>();
  out.max_y_mm = j[key][3].get<double>();
  return true;
}

}  // namespace

LayerTuningProfilePayload MakeDefaultLayerTuningProfile(const DetectorGeometry& geom) {
  LayerTuningProfilePayload p{};
  p.profile_id = geom.detector_model() + "-default";
  p.detector_model = geom.detector_model();
  p.tuning_epoch_id = 1U;
  p.scorer_mode = "analytic_baseline";
  p.layers.reserve(geom.layers().size());
  for (const auto& lg : geom.layers()) {
    LayerTuningEntry e{};
    e.layer = lg.layer;
    e.variant_id = lg.variant_id;
    e.pitch_mm = (lg.x_plane.width_mm > 0.0) ? lg.x_plane.width_mm : 1.6;
    e.drift_gap_mm = lg.drift_gap_mm;
    e.ref_mesh_hv_v = lg.ref_mesh_hv_v;
    e.mpv_charge_fc = lg.mpv_charge_fc;
    e.seed_sn = 3.0;
    e.neighbor_sn = 2.0;
    e.min_signal_adc = 20.0;
    e.log_w0 = 4.5;
    e.pos_sigma_scale = 1.0;
    e.drift_broadening_mm_per_slope =
        (lg.drift_broadening_mm_per_slope > 0.0) ? lg.drift_broadening_mm_per_slope
                                                 : (0.116 * lg.drift_gap_mm);
    e.mcs_sigma_mm = lg.mcs_sigma_mm;
    if (lg.has_zones) {
      e.has_readout_box = true;
      e.readout_box_mm = lg.readout_box_mm;
      e.has_fiducial_box = true;
      e.fiducial_box_mm = lg.fiducial_box_mm;
      e.has_calib_core_box = true;
      e.calib_core_box_mm = lg.calib_core_box_mm;
    }
    p.layers.push_back(std::move(e));
  }
  return p;
}

DetectorGeometry ApplyLayerTuningToGeometry(const DetectorGeometry& geom,
                                            const LayerTuningProfilePayload& profile) {
  return geom.WithLayerTuning(profile);
}

bool ValidateLayerTuningProfilePayload(const LayerTuningProfilePayload& payload,
                                       std::string& error_out) {
  error_out.clear();
  if (payload.schema_version != 1) {
    error_out = "layer_tuning_profile schema_version must be 1";
    return false;
  }
  if (payload.profile_id.empty()) {
    error_out = "layer_tuning_profile profile_id must be non-empty";
    return false;
  }
  if (payload.detector_model.empty()) {
    error_out = "layer_tuning_profile detector_model must be non-empty";
    return false;
  }
  if (payload.layers.empty() || payload.layers.size() > 16U) {
    error_out = "layer_tuning_profile layers count must be in [1, 16]";
    return false;
  }
  std::set<std::int32_t> seen;
  for (const auto& e : payload.layers) {
    if (e.layer < 0 || e.layer >= 16) {
      error_out = "layer_tuning_profile layer index out of range [0, 15]";
      return false;
    }
    if (!seen.insert(e.layer).second) {
      error_out = "duplicate layer in layer_tuning_profile: " + std::to_string(e.layer);
      return false;
    }
    if (!std::isfinite(e.pitch_mm) || e.pitch_mm <= 0.0 ||
        !std::isfinite(e.mpv_charge_fc) || e.mpv_charge_fc <= 0.0 ||
        !std::isfinite(e.pos_sigma_scale) || e.pos_sigma_scale < 0.2 || e.pos_sigma_scale > 5.0) {
      error_out = "invalid numeric tuning parameter on layer " + std::to_string(e.layer);
      return false;
    }
  }
  return true;
}

bool SerializeLayerTuningProfileJson(const LayerTuningProfilePayload& payload,
                                     std::string& json_out,
                                     std::string& error_out,
                                     const std::string& contracts_root) {
  if (!ValidateLayerTuningProfilePayload(payload, error_out)) {
    return false;
  }
  nlohmann::json j{
      {"schema_version", payload.schema_version},
      {"profile_id", payload.profile_id},
      {"detector_model", payload.detector_model},
      {"tuning_epoch_id", payload.tuning_epoch_id},
      {"qualified", payload.qualified},
      {"tracks_evaluated", payload.tracks_evaluated},
      {"scorer_mode", payload.scorer_mode},
      {"layers", nlohmann::json::array()},
  };
  if (!payload.tuning_dataset_id.empty()) {
    j["tuning_dataset_id"] = payload.tuning_dataset_id;
  }
  if (!payload.qualification_reason.empty()) {
    j["qualification_reason"] = payload.qualification_reason;
  }
  if (payload.has_scorer_threshold) {
    j["scorer_threshold"] = payload.scorer_threshold;
  }
  for (const auto& e : payload.layers) {
    nlohmann::json lj{
        {"layer", e.layer},
        {"pitch_mm", e.pitch_mm},
        {"drift_gap_mm", e.drift_gap_mm},
        {"ref_mesh_hv_v", e.ref_mesh_hv_v},
        {"mpv_charge_fc", e.mpv_charge_fc},
        {"seed_sn", e.seed_sn},
        {"neighbor_sn", e.neighbor_sn},
        {"min_signal_adc", e.min_signal_adc},
        {"log_w0", e.log_w0},
        {"pos_sigma_scale", e.pos_sigma_scale},
        {"drift_broadening_mm_per_slope", e.drift_broadening_mm_per_slope},
        {"mcs_sigma_mm", e.mcs_sigma_mm},
        {"loo_pull_mad_x", e.loo_pull_mad_x},
        {"loo_pull_mad_y", e.loo_pull_mad_y},
        {"tag_probe_eff_x", e.tag_probe_eff_x},
        {"tag_probe_eff_y", e.tag_probe_eff_y},
    };
    if (!e.variant_id.empty()) {
      lj["variant_id"] = e.variant_id;
    }
    if (e.has_readout_box) {
      lj["readout_box_mm"] = BoxToJson(e.readout_box_mm);
    }
    if (e.has_fiducial_box) {
      lj["fiducial_box_mm"] = BoxToJson(e.fiducial_box_mm);
    }
    if (e.has_calib_core_box) {
      lj["calib_core_box_mm"] = BoxToJson(e.calib_core_box_mm);
    }
    j["layers"].push_back(std::move(lj));
  }
  const std::string text = j.dump(2);
  if (!contracts_root.empty()) {
    SchemaValidator validator(contracts_root);
    if (!validator.ValidateJsonString(kLayerTuningSchemaRelPath, text, error_out)) {
      return false;
    }
  }
  json_out = text;
  return true;
}

bool ParseLayerTuningProfileJson(std::string_view json_text,
                                 LayerTuningProfilePayload& out,
                                 std::string& error_out,
                                 const std::string& contracts_root) {
  error_out.clear();
  if (!contracts_root.empty()) {
    SchemaValidator validator(contracts_root);
    if (!validator.ValidateJsonString(kLayerTuningSchemaRelPath, json_text, error_out)) {
      return false;
    }
  }
  try {
    const auto j = nlohmann::json::parse(json_text.begin(), json_text.end());
    LayerTuningProfilePayload p{};
    p.schema_version = j.at("schema_version").get<std::int32_t>();
    p.profile_id = j.at("profile_id").get<std::string>();
    p.detector_model = j.at("detector_model").get<std::string>();
    p.tuning_epoch_id = j.value("tuning_epoch_id", 1ULL);
    p.tuning_dataset_id = j.value("tuning_dataset_id", std::string{});
    p.qualified = j.value("qualified", false);
    p.qualification_reason = j.value("qualification_reason", std::string{});
    p.tracks_evaluated = j.value("tracks_evaluated", 0ULL);
    p.scorer_mode = j.value("scorer_mode", std::string("analytic_baseline"));
    if (j.contains("scorer_threshold") && j["scorer_threshold"].is_number()) {
      p.has_scorer_threshold = true;
      p.scorer_threshold = j["scorer_threshold"].get<double>();
    }
    for (const auto& lj : j.at("layers")) {
      LayerTuningEntry e{};
      e.layer = lj.at("layer").get<std::int32_t>();
      e.variant_id = lj.value("variant_id", std::string{});
      e.pitch_mm = lj.value("pitch_mm", 1.6);
      e.drift_gap_mm = lj.value("drift_gap_mm", 5.0);
      e.ref_mesh_hv_v = lj.value("ref_mesh_hv_v", 880.0);
      e.mpv_charge_fc = lj.value("mpv_charge_fc", 45.0);
      e.seed_sn = lj.value("seed_sn", 3.0);
      e.neighbor_sn = lj.value("neighbor_sn", 2.0);
      e.min_signal_adc = lj.value("min_signal_adc", 20.0);
      e.log_w0 = lj.value("log_w0", 4.5);
      e.pos_sigma_scale = lj.value("pos_sigma_scale", 1.0);
      e.drift_broadening_mm_per_slope = lj.value("drift_broadening_mm_per_slope", 0.58);
      e.mcs_sigma_mm = lj.value("mcs_sigma_mm", 0.15);
      e.has_readout_box = TryReadBox(lj, "readout_box_mm", e.readout_box_mm);
      e.has_fiducial_box = TryReadBox(lj, "fiducial_box_mm", e.fiducial_box_mm);
      e.has_calib_core_box = TryReadBox(lj, "calib_core_box_mm", e.calib_core_box_mm);
      e.loo_pull_mad_x = lj.value("loo_pull_mad_x", 1.0);
      e.loo_pull_mad_y = lj.value("loo_pull_mad_y", 1.0);
      e.tag_probe_eff_x = lj.value("tag_probe_eff_x", 0.0);
      e.tag_probe_eff_y = lj.value("tag_probe_eff_y", 0.0);
      p.layers.push_back(std::move(e));
    }
    if (!ValidateLayerTuningProfilePayload(p, error_out)) {
      return false;
    }
    out = std::move(p);
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("failed to parse layer_tuning_profile JSON: ") + ex.what();
    return false;
  }
}

bool LoadLayerTuningProfileFile(const std::string& json_path,
                                LayerTuningProfilePayload& out,
                                std::string& error_out,
                                const std::string& contracts_root) {
  std::ifstream ifs(json_path);
  if (!ifs.is_open()) {
    error_out = "failed to open layer_tuning_profile JSON '" + json_path + "'";
    return false;
  }
  const std::string text((std::istreambuf_iterator<char>(ifs)),
                         std::istreambuf_iterator<char>());
  return ParseLayerTuningProfileJson(text, out, error_out, contracts_root);
}

bool PublishLayerTuningProfileIov(IConditionsStore& store,
                                  LayerTuningProfilePayload payload,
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
  error_out.clear();
  if (payload.tuning_epoch_id == 0U) {
    std::uint64_t next_epoch = 1U;
    std::optional<IovRecord> prev;
    std::string qerr;
    if (store.ResolveIovAt(kLayerTuningSubsystem, tag, valid_from_ns, prev, qerr) &&
        prev.has_value()) {
      BlobRecord prev_blob;
      LayerTuningProfilePayload prev_payload;
      if (store.GetBlob(prev->blob_sha256, prev_blob, qerr) &&
          ParseLayerTuningProfileJson(prev_blob.bytes, prev_payload, qerr)) {
        next_epoch = prev_payload.tuning_epoch_id + 1U;
      }
    }
    payload.tuning_epoch_id = next_epoch;
  }
  std::string json_text;
  if (!SerializeLayerTuningProfileJson(payload, json_text, error_out)) {
    return false;
  }
  if (!store.PutBlob(kLayerTuningBlobKind, json_text, "{}", blob_sha256_out, error_out)) {
    return false;
  }
  IovRecord ins{};
  ins.subsystem = kLayerTuningSubsystem;
  ins.tag = std::string(tag);
  ins.valid_from_ns = valid_from_ns;
  ins.valid_to_ns = valid_to_ns;
  ins.blob_sha256 = blob_sha256_out;
  ins.run_id = std::string(run_id);
  ins.campaign_id = std::string(campaign_id);
  ins.origin_tier = std::string(origin_tier);
  ins.revision = revision;
  if (!store.PublishIov(ins, iov_id_out, error_out)) {
    return false;
  }
  epoch_id_out = payload.tuning_epoch_id;
  return true;
}

}  // namespace muon::conditions
