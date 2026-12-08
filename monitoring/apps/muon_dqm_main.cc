#include <sys/stat.h>

#include <algorithm>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <CLI/CLI.hpp>

#include "muon/conditions/campaign_config.hh"
#include "muon/conditions/channel_map.hh"
#include "muon/conditions/conditions_store.hh"
#include "muon/conditions/schema_validator.hh"
#include "muon/conditions/tabular_csv.hh"
#include "muon/monitoring/dqm_analyzer.hh"
#include "muon/monitoring/dqm_server.hh"
#include "muon/monitoring/telemetry_harvester.hh"
#include "muon/preprocess/preprocess_runner.hh"
#include "muon/preprocess/raw_chunk_source.hh"
#ifdef MUON_WITH_IO_MCAP
#include "muon/io/mcap_io.hh"
#endif

#include <cctype>
#include <cstring>

namespace {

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

volatile std::sig_atomic_t g_stop_requested = 0;

void HandleShutdownSignal(int) noexcept { g_stop_requested = 1; }

bool EndsWith(std::string_view str, std::string_view suffix) {
  return str.size() >= suffix.size() &&
         str.substr(str.size() - suffix.size()) == suffix;
}

bool IsDirectory(const std::string& path) {
  struct stat st {};
  return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool FileExists(const std::string& path) {
  struct stat st {};
  return ::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

bool LoadChannelMapFlexible(const std::string& path,
                            const muon::conditions::SchemaValidator* validator,
                            muon::conditions::ChannelMap& out,
                            std::string& error_out) {
  using namespace muon::conditions;
  if (IsDirectory(path)) {
    if (FileExists(path + "/meta.json")) {
      return ChannelMap::LoadFromDirectory(path, validator, out, error_out);
    }
    return LoadChannelMapFromLegacySiteDir(path, out, error_out);
  }

  // Load canonical RFC 4180 CSV file directly.
  std::ifstream ifs(path, std::ios::binary);
  if (!ifs.is_open()) {
    error_out = "failed to open channel map file: " + path;
    return false;
  }
  std::ostringstream oss;
  oss << ifs.rdbuf();
  const std::string text = oss.str();

  TabularCsvDocument doc{};
  const std::vector<std::string> headers = {
      "adm", "chip", "ch", "connected", "layer", "axis", "strip"};
  if (!ParseTabularCsv(text, headers, doc, error_out, /*trim_cells=*/true)) {
    return false;
  }

  std::vector<ChannelMappingEntry> entries;
  entries.reserve(doc.rows.size());
  std::uint32_t max_adm = 0;
  std::uint32_t max_chip = 0;
  std::uint32_t max_ch = 0;
  for (const auto& row : doc.rows) {
    std::int64_t adm = 0;
    std::int64_t chip = 0;
    std::int64_t ch = 0;
    std::int64_t conn = 0;
    std::int64_t layer = -1;
    std::int64_t strip = -1;
    if (!ParseInt64Classic(row[0], adm) || !ParseInt64Classic(row[1], chip) ||
        !ParseInt64Classic(row[2], ch) || !ParseInt64Classic(row[3], conn) ||
        !ParseInt64Classic(row[4], layer) || !ParseInt64Classic(row[6], strip) ||
        row[5].size() != 1U) {
      error_out = "invalid channel map CSV row";
      return false;
    }
    ChannelMappingEntry e{};
    e.adm = static_cast<std::uint8_t>(adm);
    e.chip = static_cast<std::uint8_t>(chip);
    e.ch = static_cast<std::uint8_t>(ch);
    e.connected = (conn != 0);
    e.layer = static_cast<std::int8_t>(layer);
    e.axis = row[5][0];
    e.strip = static_cast<std::int16_t>(strip);
    max_adm = std::max<std::uint32_t>(max_adm, e.adm + 1U);
    max_chip = std::max<std::uint32_t>(max_chip, e.chip + 1U);
    max_ch = std::max<std::uint32_t>(max_ch, e.ch + 1U);
    entries.push_back(e);
  }

  ChannelMapMeta meta{};
  meta.map_id = "csv-channel-map";
  meta.adm_count = max_adm;
  meta.chips_per_adm = max_chip;
  meta.channels_per_chip = std::max<std::uint32_t>(max_ch, kDefaultChannelsPerChip);
  return ChannelMap::Build(std::move(meta), std::move(entries), out, error_out);
}

std::string DefaultContractsDir() {
#ifdef MUON_DEFAULT_CONTRACTS_DIR
  if (IsDirectory(MUON_DEFAULT_CONTRACTS_DIR)) {
    return MUON_DEFAULT_CONTRACTS_DIR;
  }
#endif
  if (IsDirectory("core/contracts")) {
    return "core/contracts";
  }
  if (IsDirectory("../contracts")) {
    return "../contracts";
  }
  return "core/contracts";
}

}  // namespace

int main(int argc, char** argv) {
  using namespace muon::conditions;
  using namespace muon::monitoring;
  using namespace muon::preprocess;

  std::string input_path;
  PreprocessRunnerConfig runner_cfg{};
  DqmServerConfig server_cfg{};
  std::string channel_map_path;
  std::string campaign_config_path;
  std::string conditions_db_dir;
  std::string contracts_dir = DefaultContractsDir();
  std::string report_out_path;

  CLI::App app{"muon_dqm — Hardware-free offline Muon DQM analyzer"};
  app.set_config("--cli-config", "", "Read CLI11 options from TOML/INI file", false);
  app.add_option("--input", input_path, "Raw FX3 .dat capture path")
      ->required()
      ->envname("MUON_DQM_INPUT");
  app.add_option("--channel-map", channel_map_path, "Channel map directory or CSV file")
      ->envname("MUON_DQM_CHANNEL_MAP");
  app.add_option("--campaign-config", campaign_config_path, "Campaign JSON/TOML path")
      ->envname("MUON_DQM_CAMPAIGN_CONFIG");
  app.add_option("--dqm-db", conditions_db_dir, "SQLite DQM DB directory")
      ->envname("MUON_DQM_DB");
  app.add_option("--conditions-db", conditions_db_dir, "Alias for --dqm-db")->group("");
  app.add_option("--contracts-dir", contracts_dir, "Contracts JSON schema directory")
      ->envname("MUON_CONTRACTS_DIR");
  app.add_option("--report-out", report_out_path, "JSON DQM report output path")
      ->envname("MUON_DQM_REPORT_OUT");
  app.add_option("--instance-id", server_cfg.instance_id, "Instance identifier")
      ->envname("MUON_DQM_INSTANCE_ID");
  app.add_option("--max-frames", runner_cfg.max_frames, "Stop after N frames (0 = unlimited)");
  app.add_option("--max-seconds", runner_cfg.max_seconds, "Stop after S seconds (0 = unlimited)")
      ->check(CLI::NonNegativeNumber);
  app.add_option("--read-timeout-ms", runner_cfg.read_timeout_ms,
                 "Read chunk timeout in ms [1..60000]")
      ->check(CLI::Range(1, 60000));

  CLI11_PARSE(app, argc, argv);

  DqmAnalyzerConfig analyzer_cfg{};
  analyzer_cfg.instance_id = server_cfg.instance_id;
  analyzer_cfg.mode = "offline";

  std::unique_ptr<SchemaValidator> validator;
  if (IsDirectory(contracts_dir)) {
    validator = std::make_unique<SchemaValidator>(contracts_dir);
  }

  if (!campaign_config_path.empty()) {
    if (!validator) {
      std::cerr << "error: --contracts-dir is required to validate --campaign-config\n";
      return EXIT_FAILURE;
    }
    std::string err;
    CampaignConfig loaded{};
    const bool ok = EndsWith(campaign_config_path, ".toml")
                        ? LoadCampaignConfigFromTomlFile(
                              campaign_config_path, *validator, loaded, err)
                        : LoadCampaignConfigFromJsonFile(
                              campaign_config_path, *validator, loaded, err);
    if (!ok) {
      std::cerr << "error: failed to load --campaign-config: " << err << "\n";
      return EXIT_FAILURE;
    }
    analyzer_cfg.campaign = std::move(loaded);
    if (!analyzer_cfg.campaign.campaign_name.empty()) {
      analyzer_cfg.campaign_id = analyzer_cfg.campaign.campaign_name;
    }
  }

  if (!channel_map_path.empty()) {
    ChannelMap cmap{};
    std::string err;
    if (!LoadChannelMapFlexible(channel_map_path, validator.get(), cmap, err)) {
      std::cerr << "error: failed to load --channel-map: " << err << "\n";
      return EXIT_FAILURE;
    }
    analyzer_cfg.channel_map = std::move(cmap);
  }

  std::signal(SIGINT, HandleShutdownSignal);
  std::signal(SIGTERM, HandleShutdownSignal);
  runner_cfg.external_stop_flag = &g_stop_requested;

  DqmAnalyzer analyzer(std::move(analyzer_cfg));

  std::unique_ptr<SqliteDqmStore> dqm_store;
  std::shared_ptr<SqliteDqmSink> sqlite_sink;
  if (!conditions_db_dir.empty()) {
    dqm_store = std::make_unique<SqliteDqmStore>();
    std::string err;
    if (!dqm_store->Open(conditions_db_dir, err)) {
      std::cerr << "error: failed to open DQM store '" << conditions_db_dir << "': " << err
                << "\n";
      return EXIT_FAILURE;
    }
    SqliteDqmSinkConfig scfg{};
    scfg.source_id = server_cfg.instance_id;
    scfg.campaign_id = analyzer.BuildStatusSnapshot().instance_id;
    sqlite_sink = std::make_shared<SqliteDqmSink>(dqm_store.get(), std::move(scfg));
  }

  TelemetryHarvester harvester(analyzer);
  if (sqlite_sink) {
    harvester.AddSink(sqlite_sink);
  }

  std::unique_ptr<IRawChunkSource> source;
  if (IsMcapContainerInput(input_path)) {
#ifdef MUON_WITH_IO_MCAP
    source = std::make_unique<muon::io::McapChunkSource>(input_path);
#else
    std::cerr << "error: MCAP input requested but MUON_WITH_IO_MCAP is disabled\n";
    return EXIT_FAILURE;
#endif
  } else {
    source = std::make_unique<RawDatChunkSource>(input_path);
  }

  PreprocessRunner runner(runner_cfg);
  const PreprocessSummary summary = runner.Run(*source, &analyzer);
  analyzer.RecordDroppedChunks(summary.dropped_chunks_reported);
  analyzer.Flush();

  if (sqlite_sink) {
    harvester.PollOnce(/*emit_snapshot=*/true);
  }
  if (dqm_store) {
    dqm_store->Close();
  }

  const std::string report_json = BuildDqmReportJson(analyzer, /*pretty=*/true);
  if (!report_out_path.empty()) {
    std::ofstream ofs(report_out_path, std::ios::out | std::ios::trunc);
    if (!ofs.is_open()) {
      std::cerr << "error: failed to write --report-out '" << report_out_path << "'\n";
      return EXIT_FAILURE;
    }
    ofs << report_json << '\n';
    ofs.flush();
  }

  std::cout << report_json << std::endl;

  if (summary.had_source_error) {
    std::cerr << "error: muon_dqm source error: " << summary.last_error << "\n";
    return EXIT_FAILURE;
  }
  return EXIT_SUCCESS;
}
