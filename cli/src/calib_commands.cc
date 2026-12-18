#include "calib_commands.hh"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "muon/conditions/campaign_config.hh"
#include "muon/conditions/channel_map.hh"
#include "muon/conditions/conditions_store.hh"
#include "muon/conditions/tabular_csv.hh"
#include "muon/conditions/detector_alignment.hh"
#include "muon/conditions/layer_tuning_profile.hh"
#include "muon/conditions/schema_validator.hh"
#include "muon/io/mcap_io.hh"
#include "muon/preprocess/raw_chunk_source.hh"

namespace muon::cli {
namespace {

bool IsDirectory(const std::string& path) {
  std::error_code ec;
  return std::filesystem::is_directory(path, ec);
}

bool PathExists(const std::string& path) {
  std::error_code ec;
  return std::filesystem::exists(path, ec);
}

bool EndsWith(std::string_view str, std::string_view suffix) {
  return str.size() >= suffix.size() &&
         str.substr(str.size() - suffix.size()) == suffix;
}

bool IsMcapContainerInput(const std::string& path) {
  std::error_code ec;
  const std::filesystem::path p(path);
  if (std::filesystem::is_regular_file(p, ec)) {
    return p.extension() == ".mcap";
  }
  if (std::filesystem::is_directory(p, ec)) {
    for (const auto& entry : std::filesystem::directory_iterator(p, ec)) {
      if (entry.is_regular_file(ec) && entry.path().extension() == ".mcap") {
        return true;
      }
    }
  }
  return false;
}

bool ReadFileToString(const std::string& path, std::string& out, std::string& error_out) {
  std::ifstream ifs(path, std::ios::binary);
  if (!ifs.is_open()) {
    error_out = "failed to open file: " + path;
    return false;
  }
  std::ostringstream oss;
  oss << ifs.rdbuf();
  if (!ifs.good() && !ifs.eof()) {
    error_out = "failed reading file: " + path;
    return false;
  }
  out = oss.str();
  return true;
}

bool WriteStringToFile(const std::string& path,
                       std::string_view content,
                       std::string& error_out) {
  const auto parent = std::filesystem::path(path).parent_path();
  if (!parent.empty()) {
    std::error_code ec;
    std::filesystem::create_directories(parent, ec);
  }
  std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
  if (!ofs.is_open()) {
    error_out = "failed to open file for write: " + path;
    return false;
  }
  ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
  if (!ofs.good()) {
    error_out = "failed writing file: " + path;
    return false;
  }
  return true;
}

bool LoadChannelMapAuto(const std::string& path,
                        const muon::conditions::SchemaValidator* validator,
                        muon::conditions::ChannelMap& out,
                        std::string& error_out) {
  if (IsDirectory(path)) {
    const std::string meta_path = path + "/meta.json";
    if (PathExists(meta_path)) {
      return muon::conditions::ChannelMap::LoadFromDirectory(path, validator, out, error_out);
    }
    return muon::conditions::LoadChannelMapFromLegacySiteDir(path, out, error_out);
  }

  std::string csv_text;
  if (!ReadFileToString(path, csv_text, error_out)) {
    return false;
  }
  muon::conditions::TabularCsvDocument doc;
  const std::vector<std::string> headers = {"adm", "chip", "ch", "connected",
                                            "layer", "axis", "strip"};
  if (!muon::conditions::ParseTabularCsv(csv_text, headers, doc, error_out, true)) {
    return false;
  }
  if (doc.rows.empty()) {
    error_out = "channel map CSV has no rows";
    return false;
  }

  std::vector<muon::conditions::ChannelMappingEntry> entries;
  entries.reserve(doc.rows.size());
  std::uint32_t max_adm = 0;
  std::uint32_t max_chip = 0;
  for (std::size_t r = 0; r < doc.rows.size(); ++r) {
    const auto& row = doc.rows[r];
    std::int64_t adm = 0, chip = 0, ch = 0, conn = 0, layer = 0, strip = 0;
    if (!muon::conditions::ParseInt64Classic(row[0], adm) ||
        !muon::conditions::ParseInt64Classic(row[1], chip) ||
        !muon::conditions::ParseInt64Classic(row[2], ch) ||
        !muon::conditions::ParseInt64Classic(row[3], conn) ||
        !muon::conditions::ParseInt64Classic(row[4], layer) ||
        !muon::conditions::ParseInt64Classic(row[6], strip) || row[5].size() != 1U ||
        adm < 0 || adm > 7 || chip < 0 || chip > 23 || ch < 0 || ch > 127 ||
        (conn != 0 && conn != 1)) {
      error_out = "invalid channel_map CSV row " + std::to_string(r + 2);
      return false;
    }
    muon::conditions::ChannelMappingEntry e{};
    e.adm = static_cast<std::uint8_t>(adm);
    e.chip = static_cast<std::uint8_t>(chip);
    e.ch = static_cast<std::uint8_t>(ch);
    e.connected = (conn == 1);
    e.layer = static_cast<std::int8_t>(layer);
    e.axis = row[5][0];
    e.strip = static_cast<std::int16_t>(strip);
    max_adm = std::max<std::uint32_t>(max_adm, e.adm + 1U);
    max_chip = std::max<std::uint32_t>(max_chip, e.chip + 1U);
    entries.push_back(e);
  }
  muon::conditions::ChannelMapMeta meta{};
  meta.map_id = "csv-channel-map";
  meta.adm_count = max_adm;
  meta.chips_per_adm = max_chip;
  meta.channels_per_chip = 128U;
  return muon::conditions::ChannelMap::Build(std::move(meta), std::move(entries), out, error_out);
}

bool ParseHotMaskArg(std::string_view arg,
                     std::vector<muon::conditions::ChannelAddress>& out,
                     std::string& error_out) {
  std::size_t pos = 0;
  while (pos < arg.size()) {
    const std::size_t comma = arg.find(',', pos);
    const std::string_view token =
        (comma == std::string_view::npos) ? arg.substr(pos) : arg.substr(pos, comma - pos);
    if (!token.empty()) {
      const std::size_t c1 = token.find(':');
      const std::size_t c2 = (c1 == std::string_view::npos) ? c1 : token.find(':', c1 + 1U);
      if (c1 == std::string_view::npos || c2 == std::string_view::npos ||
          token.find(':', c2 + 1U) != std::string_view::npos) {
        error_out = "invalid --hot-mask entry '" + std::string(token) + "' (expected adm:chip:ch)";
        return false;
      }
      std::int64_t adm = 0, chip = 0, ch = 0;
      if (!muon::conditions::ParseInt64Classic(token.substr(0, c1), adm) ||
          !muon::conditions::ParseInt64Classic(token.substr(c1 + 1U, c2 - c1 - 1U), chip) ||
          !muon::conditions::ParseInt64Classic(token.substr(c2 + 1U), ch) || adm < 0 || adm > 7 ||
          chip < 0 || chip > 23 || ch < 0 || ch > 127) {
        error_out = "out-of-range --hot-mask entry '" + std::string(token) + "'";
        return false;
      }
      out.push_back(muon::conditions::ChannelAddress{
          static_cast<std::uint8_t>(adm),
          static_cast<std::uint8_t>(chip),
          static_cast<std::uint8_t>(ch),
      });
    }
    if (comma == std::string_view::npos) break;
    pos = comma + 1U;
  }
  return true;
}

std::string ResolveContractsDir(const std::string& cli_contracts_dir) {
  if (!cli_contracts_dir.empty()) {
    return cli_contracts_dir;
  }
#ifdef MUON_DEFAULT_CONTRACTS_DIR
  if (IsDirectory(MUON_DEFAULT_CONTRACTS_DIR)) {
    return MUON_DEFAULT_CONTRACTS_DIR;
  }
#endif
  return {};
}

void PrintErrorJson(std::string_view subcommand, std::string_view error) {
  const nlohmann::json j{
      {"ok", false},
      {"command", subcommand},
      {"error", error},
  };
  std::cout << j.dump(2) << "\n";
}

bool ParseVec3Csv(const std::string& csv, std::array<double, 3>& out, std::string& perr) {
  std::vector<double> vals;
  std::stringstream ss(csv);
  std::string tok;
  while (std::getline(ss, tok, ',')) {
    try {
      std::size_t idx = 0;
      const double v = std::stod(tok, &idx);
      if (idx != tok.size()) {
        perr = "invalid numeric token '" + tok + "'";
        return false;
      }
      vals.push_back(v);
    } catch (...) {
      perr = "invalid numeric token '" + tok + "'";
      return false;
    }
  }
  if (vals.size() != 3U) {
    perr = "expected 3 comma-separated numbers (got '" + csv + "')";
    return false;
  }
  out = {vals[0], vals[1], vals[2]};
  return true;
}

}  // namespace

int RunCalibExtract(const ExtractCliOptions& opt) {
  muon::calibration::BaselineExtractorConfig cfg = opt.cfg;
  cfg.num_threads = opt.threads;

  if (!opt.regime_str.empty() &&
      !muon::calibration::ParseOperatingRegime(opt.regime_str, cfg.regime)) {
    PrintErrorJson("extract", "invalid --regime (expected QUIET or EXCAVATING): " + opt.regime_str);
    return kCalibExitUsage;
  }
  if (!opt.hv_str.empty() && !muon::calibration::ParseHvState(opt.hv_str, cfg.hv_state)) {
    PrintErrorJson("extract", "invalid --hv: " + opt.hv_str);
    return kCalibExitUsage;
  }
  if (opt.input_path.empty() || opt.out_csv.empty()) {
    PrintErrorJson("extract", "--input and --output/-o/--out-csv are required");
    return kCalibExitUsage;
  }

  std::unique_ptr<muon::conditions::SchemaValidator> validator;
  const std::string resolved_contracts = ResolveContractsDir(opt.contracts_dir);
  if (!resolved_contracts.empty()) {
    validator = std::make_unique<muon::conditions::SchemaValidator>(resolved_contracts);
  }

  muon::conditions::ChannelMap cmap;
  const muon::conditions::ChannelMap* cmap_ptr = nullptr;
  if (!opt.channel_map_path.empty()) {
    std::string err;
    if (!LoadChannelMapAuto(opt.channel_map_path, validator.get(), cmap, err)) {
      PrintErrorJson("extract", err);
      return kCalibExitFail;
    }
    cmap_ptr = &cmap;
  }

  std::unique_ptr<muon::preprocess::IRawChunkSource> source;
  if (IsMcapContainerInput(opt.input_path)) {
    source = std::make_unique<muon::io::McapChunkSource>(opt.input_path);
  } else {
    source = std::make_unique<muon::preprocess::RawDatChunkSource>(opt.input_path);
  }

  const muon::calibration::BaselineExtractor extractor(cfg);
  const auto res = extractor.Extract(*source, cmap_ptr);
  if (!res.ok) {
    PrintErrorJson("extract", res.error);
    return kCalibExitFail;
  }
  if (res.snapshot.meta.frames_per_adm_min == 0U) {
    PrintErrorJson(
        "extract",
        "decoded 0 complete frames across active ADMs (frames_per_adm_min=0; check input format)");
    return kCalibExitFail;
  }

  std::string meta_json;
  std::string csv_payload;
  std::string err;
  if (!muon::calibration::SerializePedestalCalibration(
          res.snapshot, /*compress_zstd=*/false, meta_json, csv_payload, err)) {
    PrintErrorJson("extract", err);
    return kCalibExitFail;
  }

  if (validator != nullptr) {
    if (!validator->ValidateJsonString(
            muon::calibration::kPedestalCalibrationMetaSchemaRelPath, meta_json, err)) {
      PrintErrorJson("extract", "schema validation failed: " + err);
      return kCalibExitFail;
    }
  }

  if (!WriteStringToFile(opt.out_csv, csv_payload, err)) {
    PrintErrorJson("extract", err);
    return kCalibExitFail;
  }
  if (!opt.out_meta.empty()) {
    if (!WriteStringToFile(opt.out_meta, meta_json, err)) {
      PrintErrorJson("extract", err);
      return kCalibExitFail;
    }
  }

  std::string stored_blob_sha256;
  std::int64_t pedestal_iov_id = 0;
  std::int64_t pedestal_iov_valid_from = 0;
  if (!opt.conditions_db_dir.empty()) {
    muon::conditions::SqliteConditionsStore store;
    if (!store.Open(opt.conditions_db_dir, err)) {
      PrintErrorJson("extract", "failed to open conditions DB: " + err);
      return kCalibExitFail;
    }
    if (!muon::calibration::StorePedestalCalibration(
            res.snapshot, store, validator.get(), /*compress_zstd=*/true, stored_blob_sha256,
            err)) {
      PrintErrorJson("extract", "failed to store pedestal snapshot: " + err);
      return kCalibExitFail;
    }
    if (!muon::calibration::PublishPedestalCalibrationIov(
            res.snapshot, store, stored_blob_sha256, opt.valid_from_utc_ns, opt.iov_tag,
            pedestal_iov_id, pedestal_iov_valid_from, err)) {
      PrintErrorJson("extract", "failed to publish pedestal IOV: " + err);
      return kCalibExitFail;
    }
  }

  nlohmann::json summary{
      {"ok", true},
      {"command", "extract"},
      {"snapshot_id", res.snapshot.meta.snapshot_id},
      {"source_baseline_run_id", res.snapshot.meta.source_baseline_run_id},
      {"hv_state", muon::calibration::ToString(res.snapshot.meta.hv_state)},
      {"regime", muon::calibration::ToString(res.snapshot.meta.regime)},
      {"estimator", muon::calibration::ToString(res.snapshot.meta.estimator)},
      {"decoded_frames", res.preprocess_summary.decoded_frames},
      {"frames_per_adm_min", res.snapshot.meta.frames_per_adm_min},
      {"channel_count", res.snapshot.meta.channel_count},
      {"good_count", res.snapshot.meta.good_count},
      {"unconnected_count", res.snapshot.meta.unconnected_count},
      {"masked_candidate_count", res.snapshot.meta.masked_candidate_count},
      {"possible_open_bond_count", res.snapshot.meta.possible_open_bond_count},
      {"unexpected_unconnected_noise_count",
       res.snapshot.meta.unexpected_unconnected_noise_count},
      {"payload_sha256", res.snapshot.meta.payload_sha256},
      {"out_csv", opt.out_csv},
  };
  if (!opt.out_meta.empty()) {
    summary["out_meta"] = opt.out_meta;
  }
  if (!stored_blob_sha256.empty()) {
    summary["conditions_blob_sha256"] = stored_blob_sha256;
  }
  if (pedestal_iov_id > 0) {
    summary["pedestal_iov"] = {
        {"id", pedestal_iov_id},
        {"subsystem", muon::calibration::kPedestalIovSubsystem},
        {"tag", opt.iov_tag},
        {"valid_from_utc_ns", pedestal_iov_valid_from},
    };
  }
  std::cout << summary.dump(2) << "\n";
  return kCalibExitOk;
}

int RunCalibBuildThresholds(const BuildThresholdsCliOptions& opt) {
  muon::calibration::ThresholdBuilderOptions opts = opt.opts;
  if (!opt.field_relative_mode_str.empty() &&
      !muon::calibration::ParseFieldRelativeMode(opt.field_relative_mode_str,
                                                 opts.field_relative_mode)) {
    PrintErrorJson("build-thresholds",
                   "invalid --field-relative-mode: " + opt.field_relative_mode_str);
    return kCalibExitUsage;
  }
  if (opt.pedestal_csv_path.empty() || opt.campaign_config_path.empty() || opt.out_csv.empty()) {
    PrintErrorJson("build-thresholds",
                   "--pedestal-csv, --campaign-config, and --output/-o/--out-csv are required");
    return kCalibExitUsage;
  }

  std::string err;
  if (!opt.hot_mask_arg.empty()) {
    if (!ParseHotMaskArg(opt.hot_mask_arg, opts.hot_strip_mask_overlay, err)) {
      PrintErrorJson("build-thresholds", err);
      return kCalibExitUsage;
    }
  }

  const std::string resolved_contracts = ResolveContractsDir(opt.contracts_dir);
  if (resolved_contracts.empty()) {
    PrintErrorJson("build-thresholds",
                   "--contracts-dir is required to validate campaign config and metadata");
    return kCalibExitUsage;
  }
  muon::conditions::SchemaValidator validator(resolved_contracts);

  muon::conditions::CampaignConfig campaign_cfg;
  const bool is_json_cfg = EndsWith(opt.campaign_config_path, ".json");
  const bool loaded_cfg =
      is_json_cfg
          ? muon::conditions::LoadCampaignConfigFromJsonFile(
                opt.campaign_config_path, validator, campaign_cfg, err)
          : muon::conditions::LoadCampaignConfigFromTomlFile(
                opt.campaign_config_path, validator, campaign_cfg, err);
  if (!loaded_cfg) {
    PrintErrorJson("build-thresholds", "failed to load campaign config: " + err);
    return kCalibExitFail;
  }

  std::string ped_csv_text;
  if (!ReadFileToString(opt.pedestal_csv_path, ped_csv_text, err)) {
    PrintErrorJson("build-thresholds", err);
    return kCalibExitFail;
  }
  std::vector<muon::calibration::ChannelPedestalResult> pedestals;
  if (!muon::calibration::LoadPedestalCalibrationFromCsv(ped_csv_text, pedestals, err)) {
    PrintErrorJson("build-thresholds", err);
    return kCalibExitFail;
  }

  if (!opt.pedestal_meta_path.empty()) {
    std::string ped_meta_text;
    if (!ReadFileToString(opt.pedestal_meta_path, ped_meta_text, err)) {
      PrintErrorJson("build-thresholds", err);
      return kCalibExitFail;
    }
    try {
      const nlohmann::json j = nlohmann::json::parse(ped_meta_text);
      opts.pedestal_calibration_sha256 = j.value("payload_sha256", std::string{});
    } catch (const std::exception& ex) {
      PrintErrorJson("build-thresholds",
                     std::string("failed to parse --pedestal-meta: ") + ex.what());
      return kCalibExitFail;
    }
  } else {
    opts.pedestal_calibration_sha256 = muon::conditions::ComputeSha256Hex(ped_csv_text);
  }

  muon::conditions::ChannelMap cmap;
  const muon::conditions::ChannelMap* cmap_ptr = nullptr;
  if (!opt.channel_map_path.empty()) {
    if (!LoadChannelMapAuto(opt.channel_map_path, &validator, cmap, err)) {
      PrintErrorJson("build-thresholds", err);
      return kCalibExitFail;
    }
    cmap_ptr = &cmap;
  }

  const muon::calibration::ThresholdBuilder builder;
  const auto res = builder.Build(pedestals, campaign_cfg, cmap_ptr, opts);
  if (!res.ok) {
    PrintErrorJson("build-thresholds", res.error);
    return kCalibExitFail;
  }

  std::string meta_json;
  std::string csv_payload;
  if (!muon::calibration::SerializeTriggerThresholdConfig(
          res.snapshot, /*compress_zstd=*/false, meta_json, csv_payload, err)) {
    PrintErrorJson("build-thresholds", err);
    return kCalibExitFail;
  }
  if (!validator.ValidateJsonString(
          muon::calibration::kTriggerThresholdConfigMetaSchemaRelPath, meta_json, err)) {
    PrintErrorJson("build-thresholds", "schema validation failed: " + err);
    return kCalibExitFail;
  }
  if (!WriteStringToFile(opt.out_csv, csv_payload, err)) {
    PrintErrorJson("build-thresholds", err);
    return kCalibExitFail;
  }
  if (!opt.out_meta.empty()) {
    if (!WriteStringToFile(opt.out_meta, meta_json, err)) {
      PrintErrorJson("build-thresholds", err);
      return kCalibExitFail;
    }
  }
  if (!opt.daq_th_csv.empty()) {
    std::string daq_csv;
    if (!muon::calibration::ExportDaqWireThresholdCsv(res.snapshot, daq_csv, err) ||
        !WriteStringToFile(opt.daq_th_csv, daq_csv, err)) {
      PrintErrorJson("build-thresholds", err);
      return kCalibExitFail;
    }
  }

  std::string stored_blob_sha256;
  if (!opt.conditions_db_dir.empty()) {
    muon::conditions::SqliteConditionsStore store;
    if (!store.Open(opt.conditions_db_dir, err)) {
      PrintErrorJson("build-thresholds", "failed to open conditions DB: " + err);
      return kCalibExitFail;
    }
    if (!muon::calibration::StoreTriggerThresholdConfig(
            res.snapshot, store, &validator, /*compress_zstd=*/true, stored_blob_sha256, err)) {
      PrintErrorJson("build-thresholds", "failed to store threshold snapshot: " + err);
      return kCalibExitFail;
    }
  }

  nlohmann::json planes_json = nlohmann::json::array();
  for (const auto& p : res.plane_budgets) {
    planes_json.push_back({
        {"layer", static_cast<int>(p.layer)},
        {"axis", std::string(1, p.axis)},
        {"connected_count", p.connected_count},
        {"masked_count", p.masked_count},
        {"masked_frac", p.masked_frac},
        {"warning", p.warning},
        {"exceeded", p.exceeded},
    });
  }

  const bool passed = res.snapshot.meta.budget_passed;
  nlohmann::json summary{
      {"ok", passed},
      {"command", "build-thresholds"},
      {"snapshot_id", res.snapshot.meta.snapshot_id},
      {"firmware_convention",
       muon::conditions::ToString(res.snapshot.meta.firmware_convention)},
      {"k_sigma", res.snapshot.meta.k_sigma},
      {"mask_wire_value", res.snapshot.meta.mask_wire_value},
      {"channel_count", res.snapshot.meta.channel_count},
      {"masked_total_count", res.snapshot.meta.masked_total_count},
      {"masked_unconnected_count", res.snapshot.meta.masked_unconnected_count},
      {"masked_noisy_count", res.snapshot.meta.masked_noisy_count},
      {"masked_hot_overlay_count", res.snapshot.meta.masked_hot_overlay_count},
      {"max_plane_masked_frac", res.snapshot.meta.max_plane_masked_frac},
      {"healthy_x_planes", res.healthy_x_planes},
      {"healthy_y_planes", res.healthy_y_planes},
      {"budget_passed", passed},
      {"warnings", res.warnings},
      {"budget_failures", res.budget_failures},
      {"planes", planes_json},
      {"payload_sha256", res.snapshot.meta.payload_sha256},
      {"out_csv", opt.out_csv},
  };
  if (!opt.out_meta.empty()) summary["out_meta"] = opt.out_meta;
  if (!opt.daq_th_csv.empty()) summary["daq_th_csv"] = opt.daq_th_csv;
  if (!stored_blob_sha256.empty()) summary["conditions_blob_sha256"] = stored_blob_sha256;
  std::cout << summary.dump(2) << "\n";
  return passed ? kCalibExitOk : kCalibExitFail;
}

int RunCalibPublishPose(const PublishPoseCliOptions& opt) {
  std::array<double, 3> rot_deg{0.0, 0.0, 0.0};
  std::array<double, 3> origin_m{0.0, 0.0, 0.0};
  std::string perr;
  if (!ParseVec3Csv(opt.mount_rotation_csv, rot_deg, perr)) {
    PrintErrorJson("publish-pose", "--mount-rotation: " + perr);
    return kCalibExitUsage;
  }
  if (!ParseVec3Csv(opt.origin_m_csv, origin_m, perr)) {
    PrintErrorJson("publish-pose", "--origin-m: " + perr);
    return kCalibExitUsage;
  }
  muon::conditions::SqliteConditionsStore store;
  if (!store.Open(opt.conditions_db_dir, perr)) {
    PrintErrorJson("publish-pose", "failed opening conditions store: " + perr);
    return kCalibExitFail;
  }
  nlohmann::json payload = {
      {"schema_version", 1},
      {"source", opt.source},
      {"site_pose_6dof",
       {
           {"x_m", origin_m[0]},
           {"y_m", origin_m[1]},
           {"z_m", origin_m[2]},
           {"roll_deg", rot_deg[0]},
           {"pitch_deg", rot_deg[1]},
           {"yaw_deg", rot_deg[2]},
       }},
      {"site_rotation_deg", {rot_deg[0], rot_deg[1], rot_deg[2]}},
  };
  const std::string payload_str = payload.dump(2);
  // Honor explicit --valid-from-utc-ns 0 (or any >= 0) literally; default to now() only when omitted (< 0).
  const std::int64_t eff_valid_from =
      (opt.valid_from_utc_ns >= 0)
          ? opt.valid_from_utc_ns
          : static_cast<std::int64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::system_clock::now().time_since_epoch())
                    .count());
  std::string sha256;
  if (!store.PutBlob("station_extrinsics", payload_str, "{}", sha256, perr, "json",
                     eff_valid_from)) {
    PrintErrorJson("publish-pose", "PutBlob failed: " + perr);
    return kCalibExitFail;
  }
  muon::conditions::IovRecord iov{};
  iov.subsystem = "station_extrinsics";
  iov.tag = opt.iov_tag;
  iov.valid_from_ns = eff_valid_from;
  if (opt.valid_to_utc_ns > 0) {
    iov.valid_to_ns = opt.valid_to_utc_ns;
  }
  iov.blob_sha256 = sha256;
  iov.origin_tier = "offline_reconciled";
  std::int64_t iov_id = 0;
  if (!store.PublishIov(iov, iov_id, perr)) {
    PrintErrorJson("publish-pose", "PublishIov failed: " + perr);
    return kCalibExitFail;
  }
  nlohmann::json out = {
      {"ok", true},
      {"command", "publish-pose"},
      {"subsystem", "station_extrinsics"},
      {"tag", opt.iov_tag},
      {"iov_id", iov_id},
      {"blob_sha256", sha256},
      {"valid_from_ns", eff_valid_from},
      {"valid_to_ns", opt.valid_to_utc_ns},
      {"site_pose_6dof", payload["site_pose_6dof"]},
  };
  std::cout << out.dump(2) << "\n";
  return kCalibExitOk;
}

int RunCalibInspect(const InspectCalibCliOptions& opt) {
  if (opt.input_path.empty()) {
    PrintErrorJson("inspect-calib", "--input is required");
    return kCalibExitUsage;
  }
  std::string text;
  std::string err;
  if (!ReadFileToString(opt.input_path, text, err)) {
    PrintErrorJson("inspect-calib", err);
    return kCalibExitFail;
  }

  std::size_t first = 0;
  while (first < text.size() && std::isspace(static_cast<unsigned char>(text[first])) != 0) {
    ++first;
  }
  const bool looks_json =
      EndsWith(opt.input_path, ".json") || (first < text.size() && text[first] == '{');

  if (looks_json) {
    nlohmann::json parsed;
    try {
      parsed = nlohmann::json::parse(text);
    } catch (const std::exception& ex) {
      PrintErrorJson("inspect-calib", std::string("invalid JSON: ") + ex.what());
      return kCalibExitFail;
    }

    std::string kind = "json_document";
    std::string schema_rel;
    if (parsed.contains("source_baseline_run_id") && parsed.contains("estimator")) {
      kind = "pedestal_calibration_meta";
      schema_rel = std::string(muon::calibration::kPedestalCalibrationMetaSchemaRelPath);
    } else if (parsed.contains("firmware_convention") && parsed.contains("budget_passed")) {
      kind = "trigger_threshold_config_meta";
      schema_rel = std::string(muon::calibration::kTriggerThresholdConfigMetaSchemaRelPath);
    } else if (parsed.contains("map_id") && parsed.contains("mapped_count")) {
      kind = "channel_map_meta";
      schema_rel = "science/conditions/channel_map_meta.schema.json";
    } else if (parsed.contains("campaign_name") && parsed.contains("thresholds")) {
      kind = "campaign_config";
      schema_rel = "science/conditions/campaign_config.schema.json";
    } else if (parsed.contains("geometry_epoch_id") && parsed.contains("shadow_canary_passed")) {
      kind = "detector_alignment";
      schema_rel = std::string(muon::conditions::kDetectorAlignmentSchemaRelPath);
    } else if (parsed.contains("profile_id") && parsed.contains("tuning_epoch_id")) {
      kind = "layer_tuning_profile";
      schema_rel = std::string(muon::conditions::kLayerTuningSchemaRelPath);
    }

    bool schema_valid = true;
    std::string schema_err;
    const std::string resolved_contracts = ResolveContractsDir(opt.contracts_dir);
    if (!schema_rel.empty() && !resolved_contracts.empty()) {
      muon::conditions::SchemaValidator validator(resolved_contracts);
      schema_valid = validator.ValidateJsonString(schema_rel, text, schema_err);
    }

    nlohmann::json summary{
        {"ok", schema_valid},
        {"command", "inspect-calib"},
        {"kind", kind},
        {"input", opt.input_path},
        {"sha256", muon::conditions::ComputeSha256Hex(text)},
        {"schema_valid", schema_valid},
        {"metadata", parsed},
    };
    if (!schema_valid) summary["schema_error"] = schema_err;
    std::cout << summary.dump(2) << "\n";
    return schema_valid ? kCalibExitOk : kCalibExitFail;
  }

  std::vector<muon::calibration::ChannelPedestalResult> pedestals;
  std::string ped_err;
  if (muon::calibration::LoadPedestalCalibrationFromCsv(text, pedestals, ped_err)) {
    std::map<std::string, std::uint32_t> quality_counts;
    double mean_sum = 0.0, sigma_sum = 0.0;
    std::uint32_t good_n = 0, open_bonds = 0, unconn_noise = 0;
    for (const auto& p : pedestals) {
      ++quality_counts[muon::calibration::ToString(p.quality_flag)];
      if (p.quality_flag == muon::calibration::ChannelQualityFlag::kGood) {
        mean_sum += p.fit_mean;
        sigma_sum += p.fit_sigma;
        ++good_n;
      }
      if (p.possible_open_bond) ++open_bonds;
      if (p.unexpected_unconnected_noise) ++unconn_noise;
    }
    const nlohmann::json summary{
        {"ok", true},
        {"command", "inspect-calib"},
        {"kind", "pedestal_calibration_csv"},
        {"input", opt.input_path},
        {"sha256", muon::conditions::ComputeSha256Hex(text)},
        {"channel_count", pedestals.size()},
        {"quality_counts", quality_counts},
        {"good_mean_avg", good_n > 0U ? mean_sum / static_cast<double>(good_n) : 0.0},
        {"good_sigma_avg", good_n > 0U ? sigma_sum / static_cast<double>(good_n) : 0.0},
        {"possible_open_bond_count", open_bonds},
        {"unexpected_unconnected_noise_count", unconn_noise},
    };
    std::cout << summary.dump(2) << "\n";
    return kCalibExitOk;
  }

  std::vector<muon::calibration::ChannelThresholdEntry> entries;
  std::string th_err;
  if (muon::calibration::LoadTriggerThresholdEntriesFromCsv(text, entries, th_err)) {
    std::uint32_t masked = 0, min_wire = 0xFFFFFFFFU, max_wire = 0;
    std::map<std::string, std::uint32_t> reason_counts;
    for (const auto& e : entries) {
      if (e.masked) ++masked;
      ++reason_counts[e.reason];
      min_wire = std::min(min_wire, e.wire_threshold);
      max_wire = std::max(max_wire, e.wire_threshold);
    }
    const nlohmann::json summary{
        {"ok", true},
        {"command", "inspect-calib"},
        {"kind", "trigger_threshold_config_csv"},
        {"input", opt.input_path},
        {"sha256", muon::conditions::ComputeSha256Hex(text)},
        {"channel_count", entries.size()},
        {"masked_count", masked},
        {"reason_counts", reason_counts},
        {"min_wire_threshold", entries.empty() ? 0U : min_wire},
        {"max_wire_threshold", max_wire},
    };
    std::cout << summary.dump(2) << "\n";
    return kCalibExitOk;
  }

  // Try 4-column DAQ wire threshold CSV (`adm,chip,ch,wire_threshold`).
  {
    muon::conditions::TabularCsvDocument doc;
    std::string wire_err;
    if (muon::conditions::ParseTabularCsv(text, {"adm", "chip", "ch", "wire_threshold"}, doc,
                                          wire_err, true) &&
        !doc.rows.empty()) {
      std::uint32_t masked = 0U;
      std::uint32_t min_wire = 0xFFFFFFFFU;
      std::uint32_t max_wire = 0U;
      for (const auto& row : doc.rows) {
        std::int64_t wt = 0;
        if (muon::conditions::ParseInt64Classic(row[3], wt) && wt >= 0) {
          const auto w = static_cast<std::uint32_t>(wt);
          if (w >= 16384U) ++masked;
          min_wire = std::min(min_wire, w);
          max_wire = std::max(max_wire, w);
        }
      }
      const nlohmann::json summary{
          {"ok", true},
          {"command", "inspect-calib"},
          {"kind", "daq_wire_thresholds_csv"},
          {"input", opt.input_path},
          {"sha256", muon::conditions::ComputeSha256Hex(text)},
          {"channel_count", doc.rows.size()},
          {"masked_count", masked},
          {"min_wire_threshold", min_wire == 0xFFFFFFFFU ? 0U : min_wire},
          {"max_wire_threshold", max_wire},
      };
      std::cout << summary.dump(2) << "\n";
      return kCalibExitOk;
    }
  }

  PrintErrorJson("inspect-calib",
                 "unrecognized calibration artifact (pedestal: " + ped_err +
                     "; threshold: " + th_err + ")");
  return kCalibExitFail;
}

}  // namespace muon::cli
