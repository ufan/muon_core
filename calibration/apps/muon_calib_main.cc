#include <sys/stat.h>

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "muon/calibration/baseline_extractor.hh"
#include "muon/calibration/pedestal_fitter.hh"
#include "muon/calibration/threshold_builder.hh"
#include "muon/conditions/campaign_config.hh"
#include "muon/conditions/channel_map.hh"
#include "muon/conditions/conditions_store.hh"
#include "muon/conditions/schema_validator.hh"
#include "muon/conditions/tabular_csv.hh"
#include "muon/daq/stream/raw_stream_source.hh"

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

void PrintUsage() {
  std::cerr << "Usage:\n"
            << "  muon_calib extract --input <baseline_run_dir|mcap|dat> --out-csv <path>\n"
            << "                     [--out-meta <path>] [--channel-map <legacy_dir|csv>]\n"
            << "                     [--conditions-db <dir>] [--contracts-dir <dir>]\n"
            << "                     [--regime QUIET|EXCAVATING]\n"
            << "                     [--hv on_nominal|on_reduced|off|unknown]\n"
            << "                     [--device-id <id>] [--campaign-id <id>] [--snapshot-id <id>]\n"
            << "                     [--threads <N>] [--valid-from-utc-ns <ns>] [--iov-tag <tag>]\n\n"
            << "  muon_calib build-thresholds --pedestal-csv <path> --campaign-config <toml|json>\n"
            << "                              --out-csv <path> [--out-meta <path>]\n"
            << "                              [--daq-th-csv <path>] [--channel-map <legacy_dir|csv>]\n"
            << "                              [--conditions-db <dir>] [--contracts-dir <dir>]\n"
            << "                              [--hot-mask adm:chip:ch,...]\n"
            << "                              [--pedestal-meta <path>] [--device-id <id>]\n"
            << "                              [--snapshot-id <id>]\n"
            << "                              [--field-relative-mode legacy_two_sided|negative_going_exact]\n\n"
            << "  muon_calib inspect --input <csv|meta.json> [--contracts-dir <dir>]\n";
}

void PrintErrorJson(std::string_view subcommand, std::string_view error) {
  const nlohmann::json j{
      {"ok", false},
      {"command", subcommand},
      {"error", error},
  };
  std::cout << j.dump(2) << "\n";
}

int RunExtract(int argc, char** argv) {
  std::string input_path;
  std::string out_csv;
  std::string out_meta;
  std::string channel_map_path;
  std::string conditions_db_dir;
  std::string contracts_dir;
  std::string iov_tag = muon::calibration::kPedestalIovDefaultTag;
  std::int64_t valid_from_utc_ns = 0;
  muon::calibration::BaselineExtractorConfig cfg{};

  for (int i = 2; i < argc; ++i) {
    const std::string_view arg = argv[i];
    auto next_val = [&](std::string& dst) -> bool {
      if (i + 1 >= argc) {
        PrintErrorJson("extract", "missing value for option " + std::string(arg));
        return false;
      }
      dst = argv[++i];
      return true;
    };

    if (arg == "--input") {
      if (!next_val(input_path)) return kExitUsage;
    } else if (arg == "--out-csv") {
      if (!next_val(out_csv)) return kExitUsage;
    } else if (arg == "--out-meta") {
      if (!next_val(out_meta)) return kExitUsage;
    } else if (arg == "--channel-map") {
      if (!next_val(channel_map_path)) return kExitUsage;
    } else if (arg == "--conditions-db") {
      if (!next_val(conditions_db_dir)) return kExitUsage;
    } else if (arg == "--contracts-dir") {
      if (!next_val(contracts_dir)) return kExitUsage;
    } else if (arg == "--regime") {
      std::string v;
      if (!next_val(v)) return kExitUsage;
      if (!muon::calibration::ParseOperatingRegime(v, cfg.regime)) {
        PrintErrorJson("extract", "invalid --regime (expected QUIET or EXCAVATING): " + v);
        return kExitUsage;
      }
    } else if (arg == "--hv") {
      std::string v;
      if (!next_val(v)) return kExitUsage;
      if (!muon::calibration::ParseHvState(v, cfg.hv_state)) {
        PrintErrorJson("extract", "invalid --hv: " + v);
        return kExitUsage;
      }
    } else if (arg == "--device-id") {
      if (!next_val(cfg.device_id)) return kExitUsage;
    } else if (arg == "--campaign-id") {
      if (!next_val(cfg.campaign_id)) return kExitUsage;
    } else if (arg == "--snapshot-id") {
      if (!next_val(cfg.snapshot_id)) return kExitUsage;
    } else if (arg == "--threads") {
      std::string v;
      if (!next_val(v)) return kExitUsage;
      std::int64_t n = 0;
      if (!muon::conditions::ParseInt64Classic(v, n) || n < 1 || n > 64) {
        PrintErrorJson("extract", "invalid --threads value: " + v);
        return kExitUsage;
      }
      cfg.num_threads = static_cast<std::size_t>(n);
    } else if (arg == "--valid-from-utc-ns") {
      std::string v;
      if (!next_val(v)) return kExitUsage;
      if (!muon::conditions::ParseInt64Classic(v, valid_from_utc_ns) || valid_from_utc_ns < 0) {
        PrintErrorJson("extract", "invalid --valid-from-utc-ns value: " + v);
        return kExitUsage;
      }
    } else if (arg == "--iov-tag") {
      if (!next_val(iov_tag)) return kExitUsage;
    } else if (arg == "--help" || arg == "-h") {
      PrintUsage();
      return kExitOk;
    } else {
      PrintErrorJson("extract", "unknown option: " + std::string(arg));
      return kExitUsage;
    }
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

  muon::daq::McapReplaySourceConfig src_cfg{};
  src_cfg.input_path = input_path;
  src_cfg.clock_policy = muon::daq::RawClockPolicy::kReplayRecordedTime;
  src_cfg.pacing_mode = muon::daq::ReplayPacingMode::kMaxThroughput;
  muon::daq::McapReplaySource source(std::move(src_cfg));

  const muon::calibration::BaselineExtractor extractor(cfg);
  const auto res = extractor.Extract(source, cmap_ptr);
  if (!res.ok) {
    PrintErrorJson("extract", res.error);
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

int RunBuildThresholds(int argc, char** argv) {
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
  muon::calibration::ThresholdBuilderOptions opts{};

  for (int i = 2; i < argc; ++i) {
    const std::string_view arg = argv[i];
    auto next_val = [&](std::string& dst) -> bool {
      if (i + 1 >= argc) {
        PrintErrorJson("build-thresholds", "missing value for option " + std::string(arg));
        return false;
      }
      dst = argv[++i];
      return true;
    };

    if (arg == "--pedestal-csv") {
      if (!next_val(pedestal_csv_path)) return kExitUsage;
    } else if (arg == "--pedestal-meta") {
      if (!next_val(pedestal_meta_path)) return kExitUsage;
    } else if (arg == "--campaign-config") {
      if (!next_val(campaign_config_path)) return kExitUsage;
    } else if (arg == "--out-csv") {
      if (!next_val(out_csv)) return kExitUsage;
    } else if (arg == "--out-meta") {
      if (!next_val(out_meta)) return kExitUsage;
    } else if (arg == "--daq-th-csv") {
      if (!next_val(daq_th_csv)) return kExitUsage;
    } else if (arg == "--channel-map") {
      if (!next_val(channel_map_path)) return kExitUsage;
    } else if (arg == "--conditions-db") {
      if (!next_val(conditions_db_dir)) return kExitUsage;
    } else if (arg == "--contracts-dir") {
      if (!next_val(contracts_dir)) return kExitUsage;
    } else if (arg == "--hot-mask") {
      if (!next_val(hot_mask_arg)) return kExitUsage;
    } else if (arg == "--device-id") {
      if (!next_val(opts.device_id)) return kExitUsage;
    } else if (arg == "--snapshot-id") {
      if (!next_val(opts.snapshot_id)) return kExitUsage;
    } else if (arg == "--field-relative-mode") {
      std::string v;
      if (!next_val(v)) return kExitUsage;
      if (!muon::calibration::ParseFieldRelativeMode(v, opts.field_relative_mode)) {
        PrintErrorJson("build-thresholds", "invalid --field-relative-mode: " + v);
        return kExitUsage;
      }
    } else if (arg == "--help" || arg == "-h") {
      PrintUsage();
      return kExitOk;
    } else {
      PrintErrorJson("build-thresholds", "unknown option: " + std::string(arg));
      return kExitUsage;
    }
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

int RunInspect(int argc, char** argv) {
  std::string input_path;
  std::string contracts_dir;

  for (int i = 2; i < argc; ++i) {
    const std::string_view arg = argv[i];
    if (arg == "--input") {
      if (i + 1 >= argc) {
        PrintErrorJson("inspect", "missing value for --input");
        return kExitUsage;
      }
      input_path = argv[++i];
    } else if (arg == "--contracts-dir") {
      if (i + 1 >= argc) {
        PrintErrorJson("inspect", "missing value for --contracts-dir");
        return kExitUsage;
      }
      contracts_dir = argv[++i];
    } else if (arg == "--help" || arg == "-h") {
      PrintUsage();
      return kExitOk;
    } else {
      PrintErrorJson("inspect", "unknown option: " + std::string(arg));
      return kExitUsage;
    }
  }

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

  PrintErrorJson("inspect",
                 "unrecognized calibration file (pedestal err: " + ped_err +
                     "; threshold err: " + th_err + ")");
  return kExitFail;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    PrintUsage();
    return kExitUsage;
  }

  const std::string_view cmd = argv[1];
  if (cmd == "extract") {
    return RunExtract(argc, argv);
  }
  if (cmd == "build-thresholds") {
    return RunBuildThresholds(argc, argv);
  }
  if (cmd == "inspect") {
    return RunInspect(argc, argv);
  }
  if (cmd == "--help" || cmd == "-h") {
    PrintUsage();
    return kExitOk;
  }

  PrintErrorJson(cmd, "unknown subcommand (expected extract, build-thresholds, or inspect)");
  return kExitUsage;
}
