#include <sys/stat.h>

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <CLI/CLI.hpp>
#include <nlohmann/json.hpp>

#include "muon/calibration/alignment_calibrator.hh"
#include "muon/calibration/baseline_extractor.hh"
#include "muon/calibration/layer_parameter_tuner.hh"
#include "muon/calibration/pedestal_fitter.hh"
#include "muon/calibration/threshold_builder.hh"
#include "muon/conditions/campaign_config.hh"
#include "muon/conditions/channel_map.hh"
#include "muon/conditions/cli_config_env.hh"
#include "muon/conditions/conditions_store.hh"
#include "muon/conditions/detector_alignment.hh"
#include "muon/conditions/layer_tuning_profile.hh"
#include "muon/conditions/schema_validator.hh"
#include "muon/conditions/tabular_csv.hh"
#include "muon/edm/column_schema.hh"
#include "muon/preprocess/preprocess_stages.hh"
#include "muon/preprocess/raw_chunk_source.hh"
#include "muon/recon/recon_stages.hh"
#include <filesystem>
#ifdef MUON_WITH_IO_MCAP
#include "muon/io/data_sources.hh"
#include "muon/io/mcap_io.hh"
#endif

#include <algorithm>
#include <cctype>
#include <cstring>

namespace {

constexpr int kExitOk = 0;
constexpr int kExitFail = 1;
constexpr int kExitUsage = 2;

bool PathExists(const std::string& path) {
  struct stat st {};
  return ::stat(path.c_str(), &st) == 0;
}

bool IsDirectory(const std::string& path) {
  struct stat st {};
  return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool IsMcapContainerInput(const std::string& path) {
  auto ends_ci = [&](std::string_view sfx) {
    if (path.size() < sfx.size()) return false;
    for (std::size_t i = 0; i < sfx.size(); ++i) {
      if (std::tolower(static_cast<unsigned char>(path[path.size() - sfx.size() + i])) != sfx[i]) {
        return false;
      }
    }
    return true;
  };
  if (ends_ci(".mcap")) return true;
  std::ifstream ifs(path, std::ios::binary);
  if (!ifs.is_open()) return false;
  char magic[8]{};
  ifs.read(magic, sizeof(magic));
  static constexpr char kMagic[8] = {'\x89', 'M', 'C', 'A', 'P', '0', '\r', '\n'};
  return ifs.gcount() == 8 && std::memcmp(magic, kMagic, 8) == 0;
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

bool EndsWith(std::string_view str, std::string_view suffix) {
  return str.size() >= suffix.size() &&
         str.substr(str.size() - suffix.size()) == suffix;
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

  // Standalone canonical channel_map CSV.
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
    std::int64_t adm = 0;
    std::int64_t chip = 0;
    std::int64_t ch = 0;
    std::int64_t conn = 0;
    std::int64_t layer = 0;
    std::int64_t strip = 0;
    if (!muon::conditions::ParseInt64Classic(row[0], adm) ||
        !muon::conditions::ParseInt64Classic(row[1], chip) ||
        !muon::conditions::ParseInt64Classic(row[2], ch) ||
        !muon::conditions::ParseInt64Classic(row[3], conn) ||
        !muon::conditions::ParseInt64Classic(row[4], layer) ||
        !muon::conditions::ParseInt64Classic(row[6], strip) || row[5].size() != 1U ||
        adm < 0 || adm > 7 || chip < 0 || chip > 23 || ch < 0 || ch > 127 ||
        (conn != 0 && conn != 1)) {
      error_out = "invalid channel map CSV row " + std::to_string(r);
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
    max_adm = std::max(max_adm, static_cast<std::uint32_t>(adm));
    max_chip = std::max(max_chip, static_cast<std::uint32_t>(chip));
    entries.push_back(e);
  }

  muon::conditions::ChannelMapMeta meta{};
  meta.adm_count = max_adm + 1U;
  meta.chips_per_adm = max_chip + 1U;
  meta.channels_per_chip = muon::conditions::kDefaultChannelsPerChip;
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
      std::int64_t adm = 0;
      std::int64_t chip = 0;
      std::int64_t ch = 0;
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
    if (comma == std::string_view::npos) {
      break;
    }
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

struct ExtractCliOptions {
  std::string input_path;
  std::string out_csv;
  std::string out_meta;
  std::string channel_map_path;
  std::string conditions_db_dir;
  std::string contracts_dir;
  std::string iov_tag{muon::calibration::kPedestalIovDefaultTag};
  std::int64_t valid_from_utc_ns{0};
  std::string regime_str;
  std::string hv_str;
  std::size_t threads{1U};
  muon::calibration::BaselineExtractorConfig cfg{};
};

int RunExtract(const ExtractCliOptions& opt) {
  const std::string& input_path = opt.input_path;
  const std::string& out_csv = opt.out_csv;
  const std::string& out_meta = opt.out_meta;
  const std::string& channel_map_path = opt.channel_map_path;
  const std::string& conditions_db_dir = opt.conditions_db_dir;
  const std::string& contracts_dir = opt.contracts_dir;
  const std::string& iov_tag = opt.iov_tag;
  const std::int64_t valid_from_utc_ns = opt.valid_from_utc_ns;
  muon::calibration::BaselineExtractorConfig cfg = opt.cfg;
  cfg.num_threads = opt.threads;

  if (!opt.regime_str.empty() && !muon::calibration::ParseOperatingRegime(opt.regime_str, cfg.regime)) {
    PrintErrorJson("extract", "invalid --regime (expected QUIET or EXCAVATING): " + opt.regime_str);
    return kExitUsage;
  }
  if (!opt.hv_str.empty() && !muon::calibration::ParseHvState(opt.hv_str, cfg.hv_state)) {
    PrintErrorJson("extract", "invalid --hv: " + opt.hv_str);
    return kExitUsage;
  }
  if (input_path.empty() || out_csv.empty()) {
    PrintErrorJson("extract", "--input and --out-csv are required");
    return kExitUsage;
  }

  std::unique_ptr<muon::conditions::SchemaValidator> validator;
  const std::string resolved_contracts = ResolveContractsDir(contracts_dir);
  if (!resolved_contracts.empty()) {
    validator = std::make_unique<muon::conditions::SchemaValidator>(resolved_contracts);
  }

  muon::conditions::ChannelMap cmap;
  const muon::conditions::ChannelMap* cmap_ptr = nullptr;
  if (!channel_map_path.empty()) {
    std::string err;
    if (!LoadChannelMapAuto(channel_map_path, validator.get(), cmap, err)) {
      PrintErrorJson("extract", err);
      return kExitFail;
    }
    cmap_ptr = &cmap;
  }

  std::unique_ptr<muon::preprocess::IRawChunkSource> source;
  if (IsMcapContainerInput(input_path)) {
#ifdef MUON_WITH_IO_MCAP
    source = std::make_unique<muon::io::McapChunkSource>(input_path);
#else
    PrintErrorJson("extract", "MCAP input requested but MUON_WITH_IO_MCAP is disabled");
    return kExitFail;
#endif
  } else {
    source = std::make_unique<muon::preprocess::RawDatChunkSource>(input_path);
  }

  const muon::calibration::BaselineExtractor extractor(cfg);
  const auto res = extractor.Extract(*source, cmap_ptr);
  if (!res.ok) {
    PrintErrorJson("extract", res.error);
    return kExitFail;
  }
  if (res.snapshot.meta.frames_per_adm_min == 0U) {
    PrintErrorJson(
        "extract",
        "decoded 0 complete frames across active ADMs (frames_per_adm_min=0; check input format)");
    return kExitFail;
  }

  std::string meta_json;
  std::string csv_payload;
  std::string err;
  if (!muon::calibration::SerializePedestalCalibration(
          res.snapshot, /*compress_zstd=*/false, meta_json, csv_payload, err)) {
    PrintErrorJson("extract", err);
    return kExitFail;
  }

  if (validator != nullptr) {
    if (!validator->ValidateJsonString(
            muon::calibration::kPedestalCalibrationMetaSchemaRelPath, meta_json, err)) {
      PrintErrorJson("extract", "schema validation failed: " + err);
      return kExitFail;
    }
  }

  if (!WriteStringToFile(out_csv, csv_payload, err)) {
    PrintErrorJson("extract", err);
    return kExitFail;
  }
  if (!out_meta.empty()) {
    if (!WriteStringToFile(out_meta, meta_json, err)) {
      PrintErrorJson("extract", err);
      return kExitFail;
    }
  }

  std::string stored_blob_sha256;
  std::int64_t pedestal_iov_id = 0;
  std::int64_t pedestal_iov_valid_from = 0;
  if (!conditions_db_dir.empty()) {
    muon::conditions::SqliteConditionsStore store;
    if (!store.Open(conditions_db_dir, err)) {
      PrintErrorJson("extract", "failed to open conditions DB: " + err);
      return kExitFail;
    }
    if (!muon::calibration::StorePedestalCalibration(
            res.snapshot, store, validator.get(), /*compress_zstd=*/true, stored_blob_sha256,
            err)) {
      PrintErrorJson("extract", "failed to store pedestal snapshot: " + err);
      return kExitFail;
    }
    // ADR-018 D4: publish PedestalCalibration(t) so HitCalibrator resolves it (was missing).
    if (!muon::calibration::PublishPedestalCalibrationIov(res.snapshot, store, stored_blob_sha256,
                                                          valid_from_utc_ns, iov_tag,
                                                          pedestal_iov_id,
                                                          pedestal_iov_valid_from, err)) {
      PrintErrorJson("extract", "failed to publish pedestal IOV: " + err);
      return kExitFail;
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
      {"out_csv", out_csv},
  };
  if (!out_meta.empty()) {
    summary["out_meta"] = out_meta;
  }
  if (!stored_blob_sha256.empty()) {
    summary["conditions_blob_sha256"] = stored_blob_sha256;
  }
  if (pedestal_iov_id > 0) {
    summary["pedestal_iov"] = {
        {"id", pedestal_iov_id},
        {"subsystem", muon::calibration::kPedestalIovSubsystem},
        {"tag", iov_tag},
        {"valid_from_utc_ns", pedestal_iov_valid_from},
    };
  }
  std::cout << summary.dump(2) << "\n";
  return kExitOk;
}

struct BuildThresholdsCliOptions {
  std::string pedestal_csv_path;
  std::string pedestal_meta_path;
  std::string campaign_config_path;
  std::string out_csv;
  std::string out_meta;
  std::string daq_th_csv;
  std::string channel_map_path;
  std::string conditions_db_dir;
  std::string contracts_dir;
  std::string hot_mask_arg;
  std::string field_relative_mode_str;
  muon::calibration::ThresholdBuilderOptions opts{};
};

int RunBuildThresholds(const BuildThresholdsCliOptions& opt) {
  const std::string& pedestal_csv_path = opt.pedestal_csv_path;
  const std::string& pedestal_meta_path = opt.pedestal_meta_path;
  const std::string& campaign_config_path = opt.campaign_config_path;
  const std::string& out_csv = opt.out_csv;
  const std::string& out_meta = opt.out_meta;
  const std::string& daq_th_csv = opt.daq_th_csv;
  const std::string& channel_map_path = opt.channel_map_path;
  const std::string& conditions_db_dir = opt.conditions_db_dir;
  const std::string& contracts_dir = opt.contracts_dir;
  const std::string& hot_mask_arg = opt.hot_mask_arg;
  muon::calibration::ThresholdBuilderOptions opts = opt.opts;

  if (!opt.field_relative_mode_str.empty() &&
      !muon::calibration::ParseFieldRelativeMode(opt.field_relative_mode_str,
                                                 opts.field_relative_mode)) {
    PrintErrorJson("build-thresholds",
                   "invalid --field-relative-mode: " + opt.field_relative_mode_str);
    return kExitUsage;
  }

  if (pedestal_csv_path.empty() || campaign_config_path.empty() || out_csv.empty()) {
    PrintErrorJson("build-thresholds",
                   "--pedestal-csv, --campaign-config, and --out-csv are required");
    return kExitUsage;
  }

  std::string err;
  if (!hot_mask_arg.empty()) {
    if (!ParseHotMaskArg(hot_mask_arg, opts.hot_strip_mask_overlay, err)) {
      PrintErrorJson("build-thresholds", err);
      return kExitUsage;
    }
  }

  const std::string resolved_contracts = ResolveContractsDir(contracts_dir);
  if (resolved_contracts.empty()) {
    PrintErrorJson("build-thresholds",
                   "--contracts-dir is required to validate campaign config and metadata");
    return kExitUsage;
  }
  muon::conditions::SchemaValidator validator(resolved_contracts);

  muon::conditions::CampaignConfig campaign_cfg;
  const bool is_json_cfg = EndsWith(campaign_config_path, ".json");
  const bool loaded_cfg =
      is_json_cfg
          ? muon::conditions::LoadCampaignConfigFromJsonFile(
                campaign_config_path, validator, campaign_cfg, err)
          : muon::conditions::LoadCampaignConfigFromTomlFile(
                campaign_config_path, validator, campaign_cfg, err);
  if (!loaded_cfg) {
    PrintErrorJson("build-thresholds", "failed to load campaign config: " + err);
    return kExitFail;
  }

  std::string ped_csv_text;
  if (!ReadFileToString(pedestal_csv_path, ped_csv_text, err)) {
    PrintErrorJson("build-thresholds", err);
    return kExitFail;
  }
  std::vector<muon::calibration::ChannelPedestalResult> pedestals;
  if (!muon::calibration::LoadPedestalCalibrationFromCsv(ped_csv_text, pedestals, err)) {
    PrintErrorJson("build-thresholds", err);
    return kExitFail;
  }

  if (!pedestal_meta_path.empty()) {
    std::string ped_meta_text;
    if (!ReadFileToString(pedestal_meta_path, ped_meta_text, err)) {
      PrintErrorJson("build-thresholds", err);
      return kExitFail;
    }
    try {
      const nlohmann::json j = nlohmann::json::parse(ped_meta_text);
      opts.pedestal_calibration_sha256 = j.value("payload_sha256", std::string{});
    } catch (const std::exception& ex) {
      PrintErrorJson("build-thresholds",
                     std::string("failed to parse --pedestal-meta: ") + ex.what());
      return kExitFail;
    }
  } else {
    opts.pedestal_calibration_sha256 = muon::conditions::ComputeSha256Hex(ped_csv_text);
  }

  muon::conditions::ChannelMap cmap;
  const muon::conditions::ChannelMap* cmap_ptr = nullptr;
  if (!channel_map_path.empty()) {
    if (!LoadChannelMapAuto(channel_map_path, &validator, cmap, err)) {
      PrintErrorJson("build-thresholds", err);
      return kExitFail;
    }
    cmap_ptr = &cmap;
  }

  const muon::calibration::ThresholdBuilder builder;
  const auto res = builder.Build(pedestals, campaign_cfg, cmap_ptr, opts);
  if (!res.ok) {
    PrintErrorJson("build-thresholds", res.error);
    return kExitFail;
  }

  std::string meta_json;
  std::string csv_payload;
  if (!muon::calibration::SerializeTriggerThresholdConfig(
          res.snapshot, /*compress_zstd=*/false, meta_json, csv_payload, err)) {
    PrintErrorJson("build-thresholds", err);
    return kExitFail;
  }

  if (!validator.ValidateJsonString(
          muon::calibration::kTriggerThresholdConfigMetaSchemaRelPath, meta_json, err)) {
    PrintErrorJson("build-thresholds", "schema validation failed: " + err);
    return kExitFail;
  }

  if (!WriteStringToFile(out_csv, csv_payload, err)) {
    PrintErrorJson("build-thresholds", err);
    return kExitFail;
  }
  if (!out_meta.empty()) {
    if (!WriteStringToFile(out_meta, meta_json, err)) {
      PrintErrorJson("build-thresholds", err);
      return kExitFail;
    }
  }
  if (!daq_th_csv.empty()) {
    std::string daq_csv;
    if (!muon::calibration::ExportDaqWireThresholdCsv(res.snapshot, daq_csv, err) ||
        !WriteStringToFile(daq_th_csv, daq_csv, err)) {
      PrintErrorJson("build-thresholds", err);
      return kExitFail;
    }
  }

  std::string stored_blob_sha256;
  if (!conditions_db_dir.empty()) {
    muon::conditions::SqliteConditionsStore store;
    if (!store.Open(conditions_db_dir, err)) {
      PrintErrorJson("build-thresholds", "failed to open conditions DB: " + err);
      return kExitFail;
    }
    if (!muon::calibration::StoreTriggerThresholdConfig(
            res.snapshot, store, &validator, /*compress_zstd=*/true, stored_blob_sha256, err)) {
      PrintErrorJson("build-thresholds", "failed to store threshold snapshot: " + err);
      return kExitFail;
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
      {"out_csv", out_csv},
  };
  if (!out_meta.empty()) {
    summary["out_meta"] = out_meta;
  }
  if (!daq_th_csv.empty()) {
    summary["daq_th_csv"] = daq_th_csv;
  }
  if (!stored_blob_sha256.empty()) {
    summary["conditions_blob_sha256"] = stored_blob_sha256;
  }
  std::cout << summary.dump(2) << "\n";
  return passed ? kExitOk : kExitFail;
}

struct InspectCliOptions {
  std::string input_path;
  std::string contracts_dir;
};

int RunInspect(const InspectCliOptions& opt) {
  const std::string& input_path = opt.input_path;
  const std::string& contracts_dir = opt.contracts_dir;

  if (input_path.empty()) {
    PrintErrorJson("inspect", "--input is required");
    return kExitUsage;
  }

  std::string text;
  std::string err;
  if (!ReadFileToString(input_path, text, err)) {
    PrintErrorJson("inspect", err);
    return kExitFail;
  }

  // Trim leading whitespace to detect JSON vs CSV.
  std::size_t first = 0;
  while (first < text.size() && std::isspace(static_cast<unsigned char>(text[first])) != 0) {
    ++first;
  }
  const bool looks_json =
      EndsWith(input_path, ".json") || (first < text.size() && text[first] == '{');

  if (looks_json) {
    nlohmann::json parsed;
    try {
      parsed = nlohmann::json::parse(text);
    } catch (const std::exception& ex) {
      PrintErrorJson("inspect", std::string("invalid JSON: ") + ex.what());
      return kExitFail;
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
    const std::string resolved_contracts = ResolveContractsDir(contracts_dir);
    if (!schema_rel.empty() && !resolved_contracts.empty()) {
      muon::conditions::SchemaValidator validator(resolved_contracts);
      schema_valid = validator.ValidateJsonString(schema_rel, text, schema_err);
    }

    nlohmann::json summary{
        {"ok", schema_valid},
        {"command", "inspect"},
        {"kind", kind},
        {"input", input_path},
        {"sha256", muon::conditions::ComputeSha256Hex(text)},
        {"schema_valid", schema_valid},
        {"metadata", parsed},
    };
    if (!schema_valid) {
      summary["schema_error"] = schema_err;
    }
    std::cout << summary.dump(2) << "\n";
    return schema_valid ? kExitOk : kExitFail;
  }

  // Try PedestalCalibration CSV first.
  std::vector<muon::calibration::ChannelPedestalResult> pedestals;
  std::string ped_err;
  if (muon::calibration::LoadPedestalCalibrationFromCsv(text, pedestals, ped_err)) {
    std::map<std::string, std::uint32_t> quality_counts;
    double mean_sum = 0.0;
    double sigma_sum = 0.0;
    std::uint32_t good_n = 0;
    std::uint32_t open_bonds = 0;
    std::uint32_t unconn_noise = 0;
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
        {"command", "inspect"},
        {"kind", "pedestal_calibration_csv"},
        {"input", input_path},
        {"sha256", muon::conditions::ComputeSha256Hex(text)},
        {"channel_count", pedestals.size()},
        {"quality_counts", quality_counts},
        {"good_mean_avg", good_n > 0U ? mean_sum / static_cast<double>(good_n) : 0.0},
        {"good_sigma_avg", good_n > 0U ? sigma_sum / static_cast<double>(good_n) : 0.0},
        {"possible_open_bond_count", open_bonds},
        {"unexpected_unconnected_noise_count", unconn_noise},
    };
    std::cout << summary.dump(2) << "\n";
    return kExitOk;
  }

  // Try TriggerThresholdConfig 7-column CSV.
  std::vector<muon::calibration::ChannelThresholdEntry> entries;
  std::string th_err;
  if (muon::calibration::LoadTriggerThresholdEntriesFromCsv(text, entries, th_err)) {
    std::uint32_t masked = 0;
    std::map<std::string, std::uint32_t> reason_counts;
    std::uint32_t min_wire = 0xFFFFFFFFU;
    std::uint32_t max_wire = 0;
    for (const auto& e : entries) {
      if (e.masked) ++masked;
      ++reason_counts[e.reason];
      min_wire = std::min(min_wire, e.wire_threshold);
      max_wire = std::max(max_wire, e.wire_threshold);
    }
    const nlohmann::json summary{
        {"ok", true},
        {"command", "inspect"},
        {"kind", "trigger_threshold_config_csv"},
        {"input", input_path},
        {"sha256", muon::conditions::ComputeSha256Hex(text)},
        {"channel_count", entries.size()},
        {"masked_count", masked},
        {"reason_counts", reason_counts},
        {"min_wire_threshold", entries.empty() ? 0U : min_wire},
        {"max_wire_threshold", max_wire},
    };
    std::cout << summary.dump(2) << "\n";
    return kExitOk;
  }

  // Try 4-column DAQ hardware wire threshold CSV (adm,chip,ch,wire_threshold).
  muon::conditions::TabularCsvDocument wire_doc;
  std::string wire_err;
  if (muon::conditions::ParseTabularCsv(text, {"adm", "chip", "ch", "wire_threshold"}, wire_doc,
                                        wire_err)) {
    std::map<std::int64_t, std::vector<std::int64_t>> by_adm;
    std::uint32_t masked = 0U;
    std::int64_t min_wire = 0x7FFFFFFFLL;
    std::int64_t max_wire = 0LL;
    for (const auto& row : wire_doc.rows) {
      std::int64_t adm = 0;
      std::int64_t th = 0;
      if (!muon::conditions::ParseInt64Classic(row[0], adm) ||
          !muon::conditions::ParseInt64Classic(row[3], th)) {
        wire_err = "invalid integer in wire threshold row";
        by_adm.clear();
        break;
      }
      if (th >= 0x4000LL) {
        ++masked;
      } else {
        min_wire = std::min(min_wire, th);
        max_wire = std::max(max_wire, th);
      }
      by_adm[adm].push_back(th);
    }
    if (!by_adm.empty()) {
      nlohmann::json per_adm = nlohmann::json::object();
      for (auto& kv : by_adm) {
        auto& vals = kv.second;
        std::sort(vals.begin(), vals.end());
        per_adm["adm_" + std::to_string(kv.first)] = {
            {"channels", vals.size()},
            {"min", vals.front()},
            {"median", vals[vals.size() / 2U]},
            {"max", vals.back()},
        };
      }
      const nlohmann::json summary{
          {"ok", true},
          {"command", "inspect"},
          {"kind", "daq_wire_thresholds_csv"},
          {"input", input_path},
          {"sha256", muon::conditions::ComputeSha256Hex(text)},
          {"channel_count", wire_doc.rows.size()},
          {"masked_count", masked},
          {"min_wire_threshold", min_wire <= max_wire ? min_wire : 0LL},
          {"max_wire_threshold", max_wire},
          {"per_adm", std::move(per_adm)},
      };
      std::cout << summary.dump(2) << "\n";
      return kExitOk;
    }
  }

  PrintErrorJson("inspect",
                 "unrecognized calibration file (pedestal err: " + ped_err +
                     "; threshold err: " + th_err + "; wire err: " + wire_err + ")");
  return kExitFail;
}

}  // namespace

int main(int argc, char** argv) {
  CLI::App app{"muon_calib — Pedestal extraction, threshold generation & calibration inspector"};
  app.require_subcommand(1);
  app.fallthrough();
  muon::conditions::ConfigureCliConfigFile(
      app, "--cli-config", "MUON_CALIB_CLI_CONFIG", "Read CLI11 options from TOML/INI file", argc,
      argv);

  ExtractCliOptions extract_opt;
  CLI::App* cmd_extract =
      app.add_subcommand("extract", "Extract pedestal baselines from raw baseline run");
  cmd_extract->add_option("--input", extract_opt.input_path, "Baseline run dir, .mcap, or .dat")
      ->required()
      ->envname("MUON_CALIB_EXTRACT_INPUT");
  cmd_extract->add_option("--out-csv", extract_opt.out_csv, "Output pedestal CSV path")
      ->required()
      ->envname("MUON_CALIB_EXTRACT_OUT_CSV");
  cmd_extract->add_option("--out-meta", extract_opt.out_meta, "Output pedestal metadata JSON");
  cmd_extract->add_option("--channel-map", extract_opt.channel_map_path,
                          "Channel map legacy dir or CSV")
      ->envname("MUON_CALIB_CHANNEL_MAP");
  cmd_extract->add_option("--conditions-db", extract_opt.conditions_db_dir, "Conditions SQLite dir")
      ->envname("MUON_CALIB_CONDITIONS_DB");
  cmd_extract->add_option("--contracts-dir", extract_opt.contracts_dir, "Contracts JSON schema dir")
      ->envname("MUON_CALIB_CONTRACTS_DIR");
  cmd_extract->add_option("--regime", extract_opt.regime_str, "Operating regime (QUIET|EXCAVATING)")
      ->envname("MUON_CALIB_REGIME");
  cmd_extract->add_option("--hv", extract_opt.hv_str,
                          "HV state (on_nominal|on_reduced|off|unknown)")
      ->envname("MUON_CALIB_HV");
  cmd_extract->add_option("--device-id", extract_opt.cfg.device_id, "Detector/device ID")
      ->envname("MUON_CALIB_DEVICE_ID");
  cmd_extract->add_option("--campaign-id", extract_opt.cfg.campaign_id, "Campaign ID")
      ->envname("MUON_CALIB_CAMPAIGN_ID");
  cmd_extract->add_option("--run-id", extract_opt.cfg.source_baseline_run_id_override,
                          "Source baseline run ID");
  cmd_extract->add_option("--snapshot-id", extract_opt.cfg.snapshot_id, "Snapshot ID")
      ->envname("MUON_CALIB_SNAPSHOT_ID");
  cmd_extract->add_option("--threads", extract_opt.threads, "Worker thread count [1..64]")
      ->check(CLI::Range(1ULL, 64ULL))
      ->envname("MUON_CALIB_THREADS");
  cmd_extract->add_option("--valid-from-utc-ns", extract_opt.valid_from_utc_ns,
                          "Pedestal IOV start UTC nanoseconds")
      ->check(CLI::NonNegativeNumber);
  cmd_extract->add_option("--iov-tag", extract_opt.iov_tag, "Pedestal IOV tag");

  BuildThresholdsCliOptions build_opt;
  CLI::App* cmd_build =
      app.add_subcommand("build-thresholds", "Generate DAQ trigger thresholds from pedestals");
  cmd_build->add_option("--pedestal-csv", build_opt.pedestal_csv_path, "Input pedestal CSV")
      ->required()
      ->envname("MUON_CALIB_THRESHOLD_PEDESTAL_CSV");
  cmd_build->add_option("--pedestal-meta", build_opt.pedestal_meta_path,
                        "Input pedestal metadata JSON");
  cmd_build->add_option("--campaign-config", build_opt.campaign_config_path,
                        "Campaign config TOML/JSON")
      ->required()
      ->envname("MUON_CALIB_THRESHOLD_CAMPAIGN_CONFIG");
  cmd_build->add_option("--out-csv", build_opt.out_csv, "Output threshold config CSV")
      ->required()
      ->envname("MUON_CALIB_THRESHOLD_OUT_CSV");
  cmd_build->add_option("--out-meta", build_opt.out_meta, "Output threshold metadata JSON");
  cmd_build->add_option("--daq-th-csv", build_opt.daq_th_csv, "Output DAQ wire threshold CSV");
  cmd_build->add_option("--channel-map", build_opt.channel_map_path,
                        "Channel map legacy dir or CSV")
      ->envname("MUON_CALIB_CHANNEL_MAP");
  cmd_build->add_option("--conditions-db", build_opt.conditions_db_dir, "Conditions SQLite dir")
      ->envname("MUON_CALIB_CONDITIONS_DB");
  cmd_build->add_option("--contracts-dir", build_opt.contracts_dir, "Contracts JSON schema dir")
      ->envname("MUON_CALIB_CONTRACTS_DIR");
  cmd_build->add_option("--hot-mask", build_opt.hot_mask_arg,
                        "Comma-separated adm:chip:ch hot strip mask");
  cmd_build->add_option("--device-id", build_opt.opts.device_id, "Detector/device ID")
      ->envname("MUON_CALIB_DEVICE_ID");
  cmd_build->add_option("--snapshot-id", build_opt.opts.snapshot_id, "Snapshot ID")
      ->envname("MUON_CALIB_SNAPSHOT_ID");
  cmd_build->add_option("--field-relative-mode", build_opt.field_relative_mode_str,
                        "Threshold mode (legacy_two_sided|negative_going_exact)");

  InspectCliOptions inspect_opt;
  CLI::App* cmd_inspect =
      app.add_subcommand("inspect", "Inspect and validate calibration CSV or metadata JSON");
  cmd_inspect->add_option("--input", inspect_opt.input_path, "Input CSV or meta JSON path")
      ->required()
      ->envname("MUON_CALIB_INSPECT_INPUT");
  cmd_inspect->add_option("--contracts-dir", inspect_opt.contracts_dir,
                          "Contracts JSON schema dir")
      ->envname("MUON_CALIB_CONTRACTS_DIR");

  auto collect_inputs = [](const std::string& input, std::size_t max_segments) {
    namespace fs = std::filesystem;
    std::vector<std::string> out;
    std::error_code ec;
    if (fs::is_directory(input, ec)) {
      std::vector<std::string> mcaps, dats;
      for (const auto& entry : fs::directory_iterator(input, ec)) {
        if (!entry.is_regular_file()) continue;
        const auto ext = entry.path().extension().string();
        if (ext == ".mcap") mcaps.push_back(entry.path().string());
        else if (ext == ".dat") dats.push_back(entry.path().string());
      }
      // If no files directly under `input`, scan `run-*` cosmic subdirectories (skipping baseline runs).
      if (mcaps.empty() && dats.empty()) {
        std::vector<fs::path> subdirs;
        for (const auto& entry : fs::directory_iterator(input, ec)) {
          if (entry.is_directory()) subdirs.push_back(entry.path());
        }
        std::sort(subdirs.begin(), subdirs.end());
        for (const auto& sub : subdirs) {
          bool is_baseline = false;
          const fs::path manifest = sub / "run_manifest.json";
          if (fs::is_regular_file(manifest, ec)) {
            std::ifstream mfs(manifest);
            std::string txt((std::istreambuf_iterator<char>(mfs)), std::istreambuf_iterator<char>());
            if (txt.find("\"baseline\"") != std::string::npos &&
                (txt.find("\"work_mode\"") != std::string::npos ||
                 txt.find("\"run_type\"") != std::string::npos)) {
              is_baseline = true;
            }
          }
          if (is_baseline) continue;
          for (const auto& f : fs::directory_iterator(sub, ec)) {
            if (!f.is_regular_file()) continue;
            const auto ext = f.path().extension().string();
            if (ext == ".mcap") mcaps.push_back(f.path().string());
            else if (ext == ".dat") dats.push_back(f.path().string());
          }
        }
      }
      out = !mcaps.empty() ? std::move(mcaps) : std::move(dats);
      std::sort(out.begin(), out.end());
      if (max_segments > 0U && out.size() > max_segments) {
        // Keep the most recent `max_segments` segments.
        out.erase(out.begin(), out.end() - static_cast<std::ptrdiff_t>(max_segments));
      }
    } else if (!input.empty()) {
      out.push_back(input);
    }
    return out;
  };

  auto default_topology_path = []() -> std::string {
    namespace fs = std::filesystem;
    std::error_code ec;
#ifdef MUON_DEFAULT_TOPOLOGIES_DIR
    const fs::path compiled = fs::path(MUON_DEFAULT_TOPOLOGIES_DIR) / "T1_standard_muon.toml";
    if (fs::is_regular_file(compiled, ec)) return compiled.string();
#endif
    const fs::path self_exe = fs::read_symlink("/proc/self/exe", ec);
    if (!ec && !self_exe.empty()) {
      const fs::path bin_dir = self_exe.parent_path();
      for (const auto& rel : {fs::path("../topologies/T1_standard_muon.toml"),
                              fs::path("../share/muon_core/configs/topologies/T1_standard_muon.toml")}) {
        const fs::path cand = fs::weakly_canonical(bin_dir / rel, ec);
        if (!ec && fs::is_regular_file(cand, ec)) return cand.string();
      }
    }
    return "core/configs/topologies/T1_standard_muon.toml";
  };

  std::string align_input;
  std::string align_config = default_topology_path();
  std::string align_output;
  std::string align_report_json;
  std::string align_site_config;
  std::string align_detector;
  std::string align_conditions_db;
  std::string align_contracts_dir;
  std::string align_dut_layers;
  std::string align_mount_rot;
  std::string align_trigger_reason{"manual_calibration"};
  std::string align_iov_tag{muon::conditions::kDetectorAlignmentDefaultTag};
  std::int64_t align_valid_from{0};
  std::size_t align_max_iters{10U};
  std::size_t align_max_segments{0U};
  bool align_publish{false};
  bool align_force_publish{false};
  CLI::App* cmd_align = app.add_subcommand(
      "align", "Solve internal cosmic-ray layer alignment and optionally publish conditions IOV");
  cmd_align->add_option("-i,--input", align_input, "Input cosmic file (.dat/.mcap/.edm) or run dir")
      ->required();
  cmd_align->add_option("-c,--config", align_config, "Pipeline TOML recipe");
  cmd_align->add_option("-o,--output", align_output, "Output alignment JSON file");
  cmd_align->add_option("--report-json", align_report_json,
                        "Optional structured execution envelope JSON output path");
  cmd_align->add_option("--site-config", align_site_config, "Site config directory");
  cmd_align->add_option("--detector", align_detector, "Detector preset (shentie|nankeda)");
  cmd_align->add_option("--conditions-db", align_conditions_db, "Conditions SQLite store dir");
  cmd_align->add_option("--dut-layers", align_dut_layers,
                        "Comma-separated DUT layer indices (pins all tracker layers)");
  cmd_align->add_option("--mount-rotation", align_mount_rot,
                        "Physical mount Euler rotation 'roll,pitch,yaw' in deg");
  cmd_align->add_option("--contracts-dir", align_contracts_dir, "Contracts JSON schema dir");
  cmd_align->add_option("--trigger-reason", align_trigger_reason,
                        "Alignment trigger reason (manual_calibration|pose_shift_settled|post_shock_settled|periodic_qc_drift)");
  cmd_align->add_option("--iov-tag", align_iov_tag, "Conditions IOV tag");
  cmd_align->add_option("--valid-from-utc-ns", align_valid_from, "IOV valid_from UTC ns");
  cmd_align->add_option("--max-iterations", align_max_iters, "Max solver iterations");
  cmd_align->add_option("--max-segments", align_max_segments, "Max segments from run dir (0=all)");
  cmd_align->add_flag("--publish-conditions", align_publish, "Publish validated IOV to conditions.db");
  cmd_align->add_flag("--force-publish", align_force_publish, "Publish even if shadow canary fails");

  std::string tune_input;
  std::string tune_neg_input;
  std::string tune_config = default_topology_path();
  std::string tune_output;
  std::string tune_report_json;
  std::string tune_site_config;
  std::string tune_detector;
  std::string tune_conditions_db;
  std::string tune_contracts_dir;
  std::string tune_dut_layers;
  std::string tune_mount_rot;
  std::string tune_profile_id{"tuned-profile"};
  std::string tune_scorer_mode{"analytic_baseline"};
  std::string tune_iov_tag{muon::conditions::kLayerTuningDefaultTag};
  std::int64_t tune_valid_from{0};
  std::size_t tune_max_segments{0U};
  std::uint64_t tune_min_tracks{100U};
  bool tune_publish{false};
  bool tune_force_publish{false};
  CLI::App* cmd_tune = app.add_subcommand(
      "tune", "Offline/testbench 5-stage parameter tuning (T1..T5) -> layer_tuning_profile IOV");
  cmd_tune->add_option("-i,--input", tune_input, "Cosmic commissioning file or directory")
      ->required();
  cmd_tune->add_option("--negative-control-input", tune_neg_input,
                       "Optional HV-off / baseline negative-control file or directory");
  cmd_tune->add_option("-c,--config", tune_config, "Pipeline TOML recipe");
  cmd_tune->add_option("-o,--output", tune_output, "Output layer_tuning_profile JSON path");
  cmd_tune->add_option("--report-json", tune_report_json,
                       "Optional structured execution envelope JSON output path");
  cmd_tune->add_option("--site-config", tune_site_config, "Site config directory");
  cmd_tune->add_option("--detector", tune_detector, "Detector preset");
  cmd_tune->add_option("--conditions-db", tune_conditions_db, "Conditions SQLite store dir");
  cmd_tune->add_option("--dut-layers", tune_dut_layers,
                       "Comma-separated DUT layer indices (protects DUT from T1 trimming)");
  cmd_tune->add_option("--mount-rotation", tune_mount_rot,
                       "Physical mount Euler rotation 'roll,pitch,yaw' in deg");
  cmd_tune->add_option("--contracts-dir", tune_contracts_dir, "Contracts JSON schema dir");
  cmd_tune->add_option("--profile-id", tune_profile_id, "Profile identifier");
  cmd_tune->add_option("--scorer-mode", tune_scorer_mode,
                       "Recommended scorer mode (analytic_baseline|gbdt_phys|mlp_phys|svd_qda)");
  cmd_tune->add_option("--iov-tag", tune_iov_tag, "Conditions IOV tag");
  cmd_tune->add_option("--valid-from-utc-ns", tune_valid_from, "IOV valid_from UTC ns");
  cmd_tune->add_option("--max-segments", tune_max_segments, "Max segments from run dir (0=all)");
  cmd_tune->add_option("--min-tracks", tune_min_tracks, "Min full-plane tracks for qualification");
  cmd_tune->add_flag("--publish-conditions", tune_publish, "Publish validated IOV to conditions.db");
  cmd_tune->add_flag("--force-publish", tune_force_publish, "Publish even if qualification fails");

  std::string pose_conditions_db;
  std::string pose_mount_rot;
  std::string pose_origin_m{"0,0,0"};
  std::string pose_iov_tag{"default"};
  std::string pose_source{"imu_or_manual"};
  std::int64_t pose_valid_from{0};
  std::int64_t pose_valid_to{0};
  CLI::App* cmd_pose = app.add_subcommand(
      "publish-pose", "Publish station_extrinsics 6-DOF pose IOV (roll,pitch,yaw deg + origin m) to conditions.db");
  cmd_pose->add_option("--conditions-db", pose_conditions_db, "Conditions SQLite store dir")
      ->required();
  cmd_pose->add_option("--mount-rotation", pose_mount_rot,
                       "Physical mount Euler rotation 'roll,pitch,yaw' in deg")
      ->required();
  cmd_pose->add_option("--origin-m", pose_origin_m,
                       "Station world origin 'x,y,z' in meters (default 0,0,0)");
  cmd_pose->add_option("--iov-tag", pose_iov_tag, "Conditions IOV tag (default 'default')");
  cmd_pose->add_option("--source", pose_source, "Pose provenance tag (e.g. mysql_imu|conditions_csv|manual)");
  cmd_pose->add_option("--valid-from-utc-ns", pose_valid_from, "IOV valid_from UTC ns (default 0)");
  cmd_pose->add_option("--valid-to-utc-ns", pose_valid_to, "IOV valid_to UTC ns (0 = open-ended)");

  if (argc < 2) {
    PrintErrorJson("muon_calib",
                   "subcommand required (extract|build-thresholds|align|tune|publish-pose|inspect); pass --help for usage");
    return kExitUsage;
  }

  try {
    app.parse(argc, argv);
  } catch (const CLI::CallForHelp& e) {
    return app.exit(e);
  } catch (const CLI::ParseError& e) {
    std::string subcmd = "muon_calib";
    if (cmd_extract->parsed()) {
      subcmd = "extract";
    } else if (cmd_build->parsed()) {
      subcmd = "build-thresholds";
    } else if (cmd_align->parsed()) {
      subcmd = "align";
    } else if (cmd_tune->parsed()) {
      subcmd = "tune";
    } else if (cmd_pose->parsed()) {
      subcmd = "publish-pose";
    } else if (cmd_inspect->parsed()) {
      subcmd = "inspect";
    } else if (argc >= 2 && argv[1][0] != '-') {
      subcmd = argv[1];
    }
    PrintErrorJson(subcmd, e.what());
    return kExitUsage;
  }

  if (cmd_extract->parsed()) {
    return RunExtract(extract_opt);
  }
  if (cmd_build->parsed()) {
    return RunBuildThresholds(build_opt);
  }
  if (cmd_inspect->parsed()) {
    return RunInspect(inspect_opt);
  }
  if (cmd_align->parsed()) {
    muon::edm::RegisterBuiltinEdmColumns();
    muon::preprocess::RegisterPreprocessStages();
    muon::recon::RegisterReconStages();
    muon::calib::AlignmentCalibrationOptions aopts{};
    aopts.input_files = collect_inputs(align_input, align_max_segments);
    aopts.config_path = align_config;
    aopts.site_config_dir = align_site_config;
    aopts.detector_model = align_detector;
    auto parse_dut_csv = [](const std::string& csv) {
      std::vector<std::int8_t> out;
      std::stringstream ss(csv);
      std::string tok;
      while (std::getline(ss, tok, ',')) {
        try {
          const int v = std::stoi(tok);
          if (v >= 0 && v < 16) out.push_back(static_cast<std::int8_t>(v));
        } catch (...) {
        }
      }
      return out;
    };
    auto parse_vec3_csv = [](const std::string& csv, std::array<double, 3>& out,
                             std::string& perr) -> bool {
      std::stringstream ss(csv);
      std::string tok;
      std::vector<std::string> toks;
      while (std::getline(ss, tok, ',')) {
        if (!tok.empty()) toks.push_back(tok);
      }
      if (toks.size() != 3U) {
        perr = "expected 3 comma-separated numbers (got '" + csv + "')";
        return false;
      }
      for (std::size_t i = 0U; i < 3U; ++i) {
        try {
          std::size_t idx = 0U;
          const double v = std::stod(toks[i], &idx);
          if (idx != toks[i].size() || !std::isfinite(v)) {
            perr = "invalid numeric token '" + toks[i] + "'";
            return false;
          }
          out[i] = v;
        } catch (...) {
          perr = "invalid numeric token '" + toks[i] + "'";
          return false;
        }
      }
      return true;
    };
    aopts.conditions_db_dir = align_conditions_db;
    aopts.dut_layers = parse_dut_csv(align_dut_layers);
    if (!align_mount_rot.empty()) {
      std::string perr;
      if (!parse_vec3_csv(align_mount_rot, aopts.mount_rotation_deg, perr)) {
        PrintErrorJson("align", "--mount-rotation: " + perr);
        return kExitUsage;
      }
      aopts.has_mount_rotation_deg = true;
    }
    aopts.contracts_dir = ResolveContractsDir(align_contracts_dir);
    aopts.trigger_reason = align_trigger_reason;
    aopts.iov_tag = align_iov_tag;
    aopts.valid_from_utc_ns = align_valid_from;
    aopts.max_iterations = align_max_iters;
    aopts.publish_conditions = align_publish;
    aopts.force_publish = align_force_publish;
#ifdef MUON_WITH_IO_MCAP
    aopts.source_factory = [](const muon::pipeline::SourceSpec& s, std::string& e) {
      return muon::io::CreateDataSourceFromSpec(s, e);
    };
#endif
    const auto rep = muon::calib::RunAlignmentCalibration(aopts);
    if (!align_output.empty() && !rep.payload_json.empty()) {
      std::ofstream ofs(align_output, std::ios::out | std::ios::trunc);
      ofs << rep.payload_json << "\n";
    }
    if (!align_report_json.empty()) {
      const nlohmann::json rj = {
          {"ok", rep.ok},
          {"shadow_canary_passed", rep.shadow_canary_passed},
          {"published", rep.published},
          {"geometry_epoch_id", rep.geometry_epoch_id},
          {"blob_sha256", rep.blob_sha256},
          {"iov_id", rep.iov_id},
          {"error", rep.error},
      };
      std::ofstream rfs(align_report_json, std::ios::out | std::ios::trunc);
      rfs << rj.dump(2) << "\n";
    }
    if (!rep.ok) {
      PrintErrorJson("align", rep.error);
      return kExitFail;
    }
    std::cout << rep.payload_json << "\n";
    return (rep.shadow_canary_passed || !align_publish || align_force_publish) ? kExitOk : kExitFail;
  }
  if (cmd_tune->parsed()) {
    muon::edm::RegisterBuiltinEdmColumns();
    muon::preprocess::RegisterPreprocessStages();
    muon::recon::RegisterReconStages();
    muon::calib::LayerTuningOptions topts{};
    topts.input_files = collect_inputs(tune_input, tune_max_segments);
    if (!tune_neg_input.empty()) {
      topts.negative_control_files = collect_inputs(tune_neg_input, tune_max_segments);
    }
    topts.config_path = tune_config;
    topts.site_config_dir = tune_site_config;
    topts.detector_model = tune_detector;
    {
      std::stringstream ss(tune_dut_layers);
      std::string tok;
      while (std::getline(ss, tok, ',')) {
        try {
          const int v = std::stoi(tok);
          if (v >= 0 && v < 16) topts.dut_layers.push_back(static_cast<std::int8_t>(v));
        } catch (...) {
        }
      }
    }
    topts.conditions_db_dir = tune_conditions_db;
    if (!tune_mount_rot.empty()) {
      std::stringstream ss(tune_mount_rot);
      std::string tok;
      std::vector<double> vals;
      while (std::getline(ss, tok, ',')) {
        try {
          std::size_t idx = 0U;
          const double v = std::stod(tok, &idx);
          if (idx != tok.size() || !std::isfinite(v)) {
            PrintErrorJson("tune", "--mount-rotation invalid token '" + tok + "'");
            return kExitUsage;
          }
          vals.push_back(v);
        } catch (...) {
          PrintErrorJson("tune", "--mount-rotation invalid token '" + tok + "'");
          return kExitUsage;
        }
      }
      if (vals.size() != 3U) {
        PrintErrorJson("tune", "--mount-rotation expects 3 comma-separated degrees 'roll,pitch,yaw'");
        return kExitUsage;
      }
      topts.has_mount_rotation_deg = true;
      topts.mount_rotation_deg = {vals[0], vals[1], vals[2]};
    }
    topts.contracts_dir = ResolveContractsDir(tune_contracts_dir);
    topts.profile_id = tune_profile_id;
    topts.scorer_mode = tune_scorer_mode;
    topts.iov_tag = tune_iov_tag;
    topts.valid_from_utc_ns = tune_valid_from;
    topts.min_tracks_for_qualification = tune_min_tracks;
    topts.publish_conditions = tune_publish;
    topts.force_publish = tune_force_publish;
#ifdef MUON_WITH_IO_MCAP
    topts.source_factory = [](const muon::pipeline::SourceSpec& s, std::string& e) {
      return muon::io::CreateDataSourceFromSpec(s, e);
    };
#endif
    const auto rep = muon::calib::RunOfflineLayerParameterTuning(topts);
    if (!tune_output.empty() && !rep.payload_json.empty()) {
      std::ofstream ofs(tune_output, std::ios::out | std::ios::trunc);
      ofs << rep.payload_json << "\n";
    }
    if (!tune_report_json.empty()) {
      const nlohmann::json rj = {
          {"ok", rep.ok},
          {"qualified", rep.qualified},
          {"published", rep.published},
          {"blob_sha256", rep.blob_sha256},
          {"iov_id", rep.iov_id},
          {"error", rep.error},
      };
      std::ofstream rfs(tune_report_json, std::ios::out | std::ios::trunc);
      rfs << rj.dump(2) << "\n";
    }
    if (!rep.ok) {
      PrintErrorJson("tune", rep.error);
      return kExitFail;
    }
    std::cout << rep.payload_json << "\n";
    return (rep.qualified || !tune_publish || tune_force_publish) ? kExitOk : kExitFail;
  }
  if (cmd_pose->parsed()) {
    auto parse_vec3 = [](const std::string& csv, std::array<double, 3>& out,
                         std::string& perr) -> bool {
      std::stringstream ss(csv);
      std::string tok;
      std::vector<double> vals;
      while (std::getline(ss, tok, ',')) {
        try {
          std::size_t idx = 0U;
          const double v = std::stod(tok, &idx);
          if (idx != tok.size() || !std::isfinite(v)) {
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
    };
    std::array<double, 3> rot_deg{0.0, 0.0, 0.0};
    std::array<double, 3> origin_m{0.0, 0.0, 0.0};
    std::string perr;
    if (!parse_vec3(pose_mount_rot, rot_deg, perr)) {
      PrintErrorJson("publish-pose", "--mount-rotation: " + perr);
      return kExitUsage;
    }
    if (!parse_vec3(pose_origin_m, origin_m, perr)) {
      PrintErrorJson("publish-pose", "--origin-m: " + perr);
      return kExitUsage;
    }
    muon::conditions::SqliteConditionsStore store;
    if (!store.Open(pose_conditions_db, perr)) {
      PrintErrorJson("publish-pose", "failed opening conditions store: " + perr);
      return kExitFail;
    }
    nlohmann::json payload = {
        {"schema_version", 1},
        {"source", pose_source},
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
    const std::int64_t eff_valid_from =
        (pose_valid_from > 0)
            ? pose_valid_from
            : static_cast<std::int64_t>(
                  std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::system_clock::now().time_since_epoch())
                      .count());
    std::string sha256;
    if (!store.PutBlob("station_extrinsics", payload_str, "{}", sha256, perr, "json",
                       eff_valid_from)) {
      PrintErrorJson("publish-pose", "PutBlob failed: " + perr);
      return kExitFail;
    }
    muon::conditions::IovRecord iov{};
    iov.subsystem = "station_extrinsics";
    iov.tag = pose_iov_tag;
    iov.valid_from_ns = eff_valid_from;
    if (pose_valid_to > 0) {
      iov.valid_to_ns = pose_valid_to;
    }
    iov.blob_sha256 = sha256;
    iov.origin_tier = "offline_reconciled";
    std::int64_t iov_id = 0;
    if (!store.PublishIov(iov, iov_id, perr)) {
      PrintErrorJson("publish-pose", "PublishIov failed: " + perr);
      return kExitFail;
    }
    nlohmann::json out = {
        {"ok", true},
        {"command", "publish-pose"},
        {"subsystem", "station_extrinsics"},
        {"tag", pose_iov_tag},
        {"iov_id", iov_id},
        {"blob_sha256", sha256},
        {"valid_from_ns", eff_valid_from},
        {"valid_to_ns", pose_valid_to},
        {"site_pose_6dof", payload["site_pose_6dof"]},
    };
    std::cout << out.dump(2) << "\n";
    return kExitOk;
  }

  PrintErrorJson("muon_calib", "unknown subcommand (expected extract, build-thresholds, align, tune, publish-pose, or inspect)");
  return kExitUsage;
}
