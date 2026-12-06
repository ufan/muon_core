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

#include "muon/conditions/campaign_config.hh"
#include "muon/conditions/channel_map.hh"
#include "muon/conditions/conditions_store.hh"
#include "muon/conditions/schema_validator.hh"
#include "muon/conditions/tabular_csv.hh"
#include "muon/daq/stream/raw_stream_source.hh"
#include "muon/monitoring/dqm_analyzer.hh"
#include "muon/monitoring/dqm_server.hh"
#include "muon/monitoring/telemetry_harvester.hh"
#include "muon/preprocess/preprocess_runner.hh"

namespace {

volatile std::sig_atomic_t g_stop_requested = 0;

void HandleShutdownSignal(int) noexcept { g_stop_requested = 1; }

void PrintUsage(std::ostream& out, const char* prog) {
  out << "Usage: " << prog << " [options]\n\n"
      << "Read-only online/offline Muon DQM service (ADR-017, core:ADR-003).\n\n"
      << "Options:\n"
      << "  --mode <live|replay>              Operating mode (default: live)\n"
      << "  --endpoint <uri>                  ZeroMQ PUB endpoint for --mode live\n"
      << "                                    (default: ipc:///tmp/muon_daq_raw.ipc)\n"
      << "  --topic <topic>                   ZeroMQ topic prefix (default: muon.daq.raw)\n"
      << "  --rcvhwm <n>                      ZeroMQ subscriber RCVHWM (default: 512)\n"
      << "  --http-host <host>                HTTP bind host in live mode (default: 127.0.0.1)\n"
      << "  --http-port <port>                HTTP bind port in live mode (default: 8081; 0 disables)\n"
      << "  --input <path>                    Run dir, .mcap, or legacy .dat for --mode replay\n"
      << "  --pacing <max|original|scaled>    Replay pacing policy (default: max)\n"
      << "  --scale <float>                   Time scale factor for --pacing scaled (default: 1.0)\n"
      << "  --channel-map <legacy_dir|csv>    Optional channel map (legacy site dir, canonical dir, or .csv)\n"
      << "  --campaign-config <toml|json>     Optional CampaignConfig file (.toml or .json)\n"
      << "  --dqm-db <dir>                    Optional SQLite DQM rolling store directory (dqm.db)\n"
      << "  --conditions-db <dir>             Alias for --dqm-db\n"
      << "  --contracts-dir <dir>             Contracts directory for schema validation\n"
      << "  --report-out <json_path>          Write final JSON DQM report to file (optional)\n"
      << "  --instance-id <id>                Service instance ID (default: muon-dqm-0)\n"
      << "  --max-frames <n>                  Stop after N decoded frames (0 = unlimited)\n"
      << "  --max-seconds <seconds>           Stop after S wall-clock seconds (0 = unlimited)\n"
      << "  --read-timeout-ms <ms>            Source Read() poll timeout in ms (default: 250)\n"
      << "  --help, -h                        Show this help message and exit\n";
}

bool MatchesOption(std::string_view arg, std::string_view flag) {
  if (arg == flag) {
    return true;
  }
  return arg.size() > flag.size() && arg.substr(0, flag.size()) == flag && arg[flag.size()] == '=';
}

bool ExtractOption(int argc,
                   char** argv,
                   int& index,
                   std::string_view flag,
                   std::string& value_out) {
  const std::string_view arg(argv[index]);
  if (arg == flag) {
    if (index + 1 >= argc) {
      std::cerr << "error: missing value for " << flag << "\n";
      return false;
    }
    value_out = argv[++index];
    return true;
  }
  const std::string prefix = std::string(flag) + "=";
  if (arg.size() >= prefix.size() && arg.substr(0, prefix.size()) == prefix) {
    value_out = std::string(arg.substr(prefix.size()));
    return true;
  }
  return false;
}

bool ParseUnsigned64(const std::string& value, std::uint64_t& out) {
  if (value.empty() || value[0] == '-') {
    return false;
  }
  char* end = nullptr;
  const unsigned long long parsed = std::strtoull(value.c_str(), &end, 0);
  if (end == nullptr || *end != '\0') {
    return false;
  }
  out = static_cast<std::uint64_t>(parsed);
  return true;
}

bool ParseDouble(const std::string& value, double& out) {
  if (value.empty()) {
    return false;
  }
  char* end = nullptr;
  const double parsed = std::strtod(value.c_str(), &end);
  if (end == nullptr || *end != '\0' || !std::isfinite(parsed)) {
    return false;
  }
  out = parsed;
  return true;
}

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
  using namespace muon::daq;
  using namespace muon::monitoring;
  using namespace muon::preprocess;

  std::string mode = "live";
  LiveZmqSourceConfig live_cfg{};
  McapReplaySourceConfig replay_cfg{};
  PreprocessRunnerConfig runner_cfg{};
  DqmServerConfig server_cfg{};
  std::string channel_map_path;
  std::string campaign_config_path;
  std::string conditions_db_dir;
  std::string contracts_dir = DefaultContractsDir();
  std::string report_out_path;

  for (int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "--help" || arg == "-h") {
      PrintUsage(std::cout, argv[0]);
      return EXIT_SUCCESS;
    }

    std::string val;
    if (MatchesOption(arg, "--mode")) {
      if (!ExtractOption(argc, argv, i, "--mode", val)) return EXIT_FAILURE;
      if (val != "live" && val != "replay") {
        std::cerr << "error: invalid --mode '" << val << "' (expected live or replay)\n";
        return EXIT_FAILURE;
      }
      mode = val;
    } else if (MatchesOption(arg, "--endpoint")) {
      if (!ExtractOption(argc, argv, i, "--endpoint", val)) return EXIT_FAILURE;
      live_cfg.endpoint = val;
    } else if (MatchesOption(arg, "--topic")) {
      if (!ExtractOption(argc, argv, i, "--topic", val)) return EXIT_FAILURE;
      live_cfg.topic = val;
    } else if (MatchesOption(arg, "--rcvhwm")) {
      if (!ExtractOption(argc, argv, i, "--rcvhwm", val)) return EXIT_FAILURE;
      std::uint64_t hwm = 0;
      if (!ParseUnsigned64(val, hwm) || hwm == 0U || hwm > 1000000ULL) {
        std::cerr << "error: invalid --rcvhwm '" << val << "'\n";
        return EXIT_FAILURE;
      }
      live_cfg.rcvhwm = static_cast<int>(hwm);
    } else if (MatchesOption(arg, "--http-host")) {
      if (!ExtractOption(argc, argv, i, "--http-host", val)) return EXIT_FAILURE;
      server_cfg.bind_host = val;
    } else if (MatchesOption(arg, "--http-port")) {
      if (!ExtractOption(argc, argv, i, "--http-port", val)) return EXIT_FAILURE;
      std::uint64_t port = 0;
      if (!ParseUnsigned64(val, port) || port > 65535ULL) {
        std::cerr << "error: invalid --http-port '" << val << "'\n";
        return EXIT_FAILURE;
      }
      server_cfg.port = static_cast<int>(port);
    } else if (MatchesOption(arg, "--input")) {
      if (!ExtractOption(argc, argv, i, "--input", val)) return EXIT_FAILURE;
      replay_cfg.input_path = val;
    } else if (MatchesOption(arg, "--pacing")) {
      if (!ExtractOption(argc, argv, i, "--pacing", val)) return EXIT_FAILURE;
      if (val == "max" || val == "max_throughput") {
        replay_cfg.pacing_mode = ReplayPacingMode::kMaxThroughput;
      } else if (val == "original" || val == "original_time") {
        replay_cfg.pacing_mode = ReplayPacingMode::kOriginalTime;
      } else if (val == "scaled" || val == "scaled_time") {
        replay_cfg.pacing_mode = ReplayPacingMode::kScaledTime;
      } else {
        std::cerr << "error: invalid --pacing '" << val << "'\n";
        return EXIT_FAILURE;
      }
    } else if (MatchesOption(arg, "--scale")) {
      if (!ExtractOption(argc, argv, i, "--scale", val)) return EXIT_FAILURE;
      double sc = 0.0;
      if (!ParseDouble(val, sc) || sc <= 0.0) {
        std::cerr << "error: invalid --scale '" << val << "'\n";
        return EXIT_FAILURE;
      }
      replay_cfg.pacing_scale = sc;
    } else if (MatchesOption(arg, "--channel-map")) {
      if (!ExtractOption(argc, argv, i, "--channel-map", val)) return EXIT_FAILURE;
      channel_map_path = val;
    } else if (MatchesOption(arg, "--campaign-config")) {
      if (!ExtractOption(argc, argv, i, "--campaign-config", val)) return EXIT_FAILURE;
      campaign_config_path = val;
    } else if (MatchesOption(arg, "--dqm-db")) {
      if (!ExtractOption(argc, argv, i, "--dqm-db", val)) return EXIT_FAILURE;
      conditions_db_dir = val;
    } else if (MatchesOption(arg, "--conditions-db")) {
      if (!ExtractOption(argc, argv, i, "--conditions-db", val)) return EXIT_FAILURE;
      conditions_db_dir = val;
    } else if (MatchesOption(arg, "--contracts-dir")) {
      if (!ExtractOption(argc, argv, i, "--contracts-dir", val)) return EXIT_FAILURE;
      contracts_dir = val;
    } else if (MatchesOption(arg, "--report-out")) {
      if (!ExtractOption(argc, argv, i, "--report-out", val)) return EXIT_FAILURE;
      report_out_path = val;
    } else if (MatchesOption(arg, "--instance-id")) {
      if (!ExtractOption(argc, argv, i, "--instance-id", val)) return EXIT_FAILURE;
      server_cfg.instance_id = val;
    } else if (MatchesOption(arg, "--max-frames")) {
      if (!ExtractOption(argc, argv, i, "--max-frames", val)) return EXIT_FAILURE;
      if (!ParseUnsigned64(val, runner_cfg.max_frames)) {
        std::cerr << "error: invalid --max-frames '" << val << "'\n";
        return EXIT_FAILURE;
      }
    } else if (MatchesOption(arg, "--max-seconds")) {
      if (!ExtractOption(argc, argv, i, "--max-seconds", val)) return EXIT_FAILURE;
      double secs = 0.0;
      if (!ParseDouble(val, secs) || secs < 0.0) {
        std::cerr << "error: invalid --max-seconds '" << val << "'\n";
        return EXIT_FAILURE;
      }
      runner_cfg.max_seconds = secs;
    } else if (MatchesOption(arg, "--read-timeout-ms")) {
      if (!ExtractOption(argc, argv, i, "--read-timeout-ms", val)) return EXIT_FAILURE;
      std::uint64_t ms = 0;
      if (!ParseUnsigned64(val, ms) || ms == 0U || ms > 60000ULL) {
        std::cerr << "error: invalid --read-timeout-ms '" << val << "'\n";
        return EXIT_FAILURE;
      }
      runner_cfg.read_timeout_ms = static_cast<int>(ms);
    } else {
      std::cerr << "error: unknown option '" << arg << "'\n";
      PrintUsage(std::cerr, argv[0]);
      return EXIT_FAILURE;
    }
  }

  if (mode == "replay" && replay_cfg.input_path.empty()) {
    std::cerr << "error: --input <run_dir|mcap|dat> is required when --mode replay\n";
    return EXIT_FAILURE;
  }

  DqmAnalyzerConfig analyzer_cfg{};
  analyzer_cfg.instance_id = server_cfg.instance_id;
  analyzer_cfg.mode = mode;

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

  std::unique_ptr<LibhvDqmServer> server;
  TelemetryHarvester harvester(analyzer);
  if (sqlite_sink) {
    harvester.AddSink(sqlite_sink);
  }

  if (mode == "live" && server_cfg.port > 0) {
    server = std::make_unique<LibhvDqmServer>(server_cfg, analyzer.MakeServerCallbacks());
    if (!server->Start()) {
      std::cerr << "error: failed to start DQM HTTP server on " << server_cfg.bind_host << ":"
                << server_cfg.port << "\n";
      return EXIT_FAILURE;
    }
    harvester.AddSink(std::make_shared<ServerEventSink>(server.get()));
    (void)harvester.Start();
  }

  std::unique_ptr<IRawStreamSource> source;
  if (mode == "live") {
    source = std::make_unique<LiveZmqRawSource>(live_cfg);
  } else {
    source = std::make_unique<McapReplaySource>(replay_cfg);
  }

  PreprocessRunner runner(runner_cfg);
  const PreprocessSummary summary = runner.Run(*source, &analyzer);
  analyzer.RecordDroppedChunks(summary.dropped_chunks_reported);
  analyzer.Flush();

  if (harvester.running()) {
    harvester.Stop();
  } else if (sqlite_sink) {
    harvester.PollOnce(/*emit_snapshot=*/true);
  }
  if (server) {
    server->Stop();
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

  if (mode == "replay") {
    std::cout << report_json << std::endl;
  }

  if (summary.had_source_error) {
    std::cerr << "error: muon_dqm source error: " << summary.last_error << "\n";
    return EXIT_FAILURE;
  }
  return EXIT_SUCCESS;
}
