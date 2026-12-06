#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>

#include "muon/conditions/channel_map.hh"
#include "muon/conditions/conditions_store.hh"
#include "muon/daq/stream/raw_stream_source.hh"
#include "muon/preprocess/hit_calibrator.hh"
#include "muon/preprocess/preprocess_runner.hh"

namespace {

volatile std::sig_atomic_t g_stop_requested = 0;

void HandleShutdownSignal(int) noexcept { g_stop_requested = 1; }

void PrintUsage(std::ostream& out, const char* prog) {
  out << "Usage: " << prog << " [options]\n\n"
      << "Unified live/replay Level-2 FX3 preprocess consumer & DQM analyzer.\n\n"
      << "Options:\n"
      << "  --mode <live|replay>                  Source mode (default: replay)\n"
      << "  --endpoint <uri>                      ZeroMQ PUB endpoint for --mode live\n"
      << "                                        (default: ipc:///tmp/muon_daq_raw.ipc)\n"
      << "  --topic <topic>                       ZeroMQ topic prefix (default: muon.daq.raw)\n"
      << "  --rcvhwm <n>                          ZeroMQ subscriber RCVHWM (default: 512)\n"
      << "  --input <path>                        Run dir, .mcap file, or legacy .dat for --mode replay\n"
      << "  --pacing <max|original|scaled>        Replay pacing policy (default: max)\n"
      << "  --scale <float>                       Time scale factor for --pacing scaled (default: 1.0)\n"
      << "  --clock <recorded|host>               Replay clock policy (default: recorded)\n"
      << "  --telemetry-jsonl <path>              Periodic JSONL telemetry output path (optional)\n"
      << "  --telemetry-interval-s <seconds>      Telemetry interval in seconds (default: 10)\n"
      << "  --summary-json <path>                 Write final JSON summary to file (optional)\n"
      << "  --max-frames <n>                      Stop after N decoded USB frames (0 = unlimited)\n"
      << "  --max-seconds <seconds>               Stop after S wall-clock seconds (0 = unlimited)\n"
      << "  --burst-threshold-hz <n>              1-second trigger burst threshold in Hz (default: 100)\n"
      << "  --read-timeout-ms <ms>                Source Read() poll timeout in ms (default: 250)\n"
      << "  --conditions-db <dir>                 Read-only conditions.db dir for HitCalibrator (optional)\n"
      << "  --channel-map <dir|csv>               ChannelMap path for strip neighbor seeding (optional)\n"
      << "  --calib-mode <online|offline>         HitCalibrator IOV mode (default: online)\n"
      << "  --run-start-utc-ns <ns>               UTC anchor (ns) for HitCalibrator frame time\n"
      << "  --help, -h                            Show this help message and exit\n";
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

}  // namespace

int main(int argc, char** argv) {
  using namespace muon::daq;
  using namespace muon::preprocess;

  std::string mode = "replay";
  LiveZmqSourceConfig live_cfg{};
  McapReplaySourceConfig replay_cfg{};
  PreprocessRunnerConfig runner_cfg{};
  std::string summary_json_path;
  std::string conditions_db_dir;
  std::string channel_map_path;
  ConditionsMode calib_mode = ConditionsMode::kOnlineCausal;
  std::int64_t run_start_utc_ns = 0;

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
      if (!ParseUnsigned64(val, hwm) || hwm == 0 || hwm > 1000000ULL) {
        std::cerr << "error: invalid --rcvhwm '" << val << "'\n";
        return EXIT_FAILURE;
      }
      live_cfg.rcvhwm = static_cast<int>(hwm);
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
        std::cerr << "error: invalid --pacing '" << val
                  << "' (expected max, original, or scaled)\n";
        return EXIT_FAILURE;
      }
    } else if (MatchesOption(arg, "--scale")) {
      if (!ExtractOption(argc, argv, i, "--scale", val)) return EXIT_FAILURE;
      double sc = 0.0;
      if (!ParseDouble(val, sc) || sc <= 0.0) {
        std::cerr << "error: invalid --scale '" << val << "' (must be > 0)\n";
        return EXIT_FAILURE;
      }
      replay_cfg.pacing_scale = sc;
    } else if (MatchesOption(arg, "--clock")) {
      if (!ExtractOption(argc, argv, i, "--clock", val)) return EXIT_FAILURE;
      if (val == "recorded" || val == "replay_recorded_time") {
        replay_cfg.clock_policy = RawClockPolicy::kReplayRecordedTime;
      } else if (val == "host" || val == "replay_host_now") {
        replay_cfg.clock_policy = RawClockPolicy::kReplayHostNow;
      } else {
        std::cerr << "error: invalid --clock '" << val << "' (expected recorded or host)\n";
        return EXIT_FAILURE;
      }
    } else if (MatchesOption(arg, "--telemetry-jsonl")) {
      if (!ExtractOption(argc, argv, i, "--telemetry-jsonl", val)) return EXIT_FAILURE;
      runner_cfg.telemetry_jsonl_path = val;
    } else if (MatchesOption(arg, "--telemetry-interval-s")) {
      if (!ExtractOption(argc, argv, i, "--telemetry-interval-s", val)) return EXIT_FAILURE;
      double interval = 0.0;
      if (!ParseDouble(val, interval) || interval <= 0.0) {
        std::cerr << "error: invalid --telemetry-interval-s '" << val << "'\n";
        return EXIT_FAILURE;
      }
      runner_cfg.telemetry_interval_s = interval;
    } else if (MatchesOption(arg, "--summary-json")) {
      if (!ExtractOption(argc, argv, i, "--summary-json", val)) return EXIT_FAILURE;
      summary_json_path = val;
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
    } else if (MatchesOption(arg, "--burst-threshold-hz")) {
      if (!ExtractOption(argc, argv, i, "--burst-threshold-hz", val)) return EXIT_FAILURE;
      if (!ParseUnsigned64(val, runner_cfg.burst_rate_threshold_hz)) {
        std::cerr << "error: invalid --burst-threshold-hz '" << val << "'\n";
        return EXIT_FAILURE;
      }
    } else if (MatchesOption(arg, "--read-timeout-ms")) {
      if (!ExtractOption(argc, argv, i, "--read-timeout-ms", val)) return EXIT_FAILURE;
      std::uint64_t ms = 0;
      if (!ParseUnsigned64(val, ms) || ms == 0 || ms > 60000ULL) {
        std::cerr << "error: invalid --read-timeout-ms '" << val << "'\n";
        return EXIT_FAILURE;
      }
      runner_cfg.read_timeout_ms = static_cast<int>(ms);
    } else if (MatchesOption(arg, "--conditions-db")) {
      if (!ExtractOption(argc, argv, i, "--conditions-db", conditions_db_dir)) return EXIT_FAILURE;
    } else if (MatchesOption(arg, "--channel-map")) {
      if (!ExtractOption(argc, argv, i, "--channel-map", channel_map_path)) return EXIT_FAILURE;
    } else if (MatchesOption(arg, "--calib-mode")) {
      if (!ExtractOption(argc, argv, i, "--calib-mode", val)) return EXIT_FAILURE;
      if (val == "online" || val == "online_causal") {
        calib_mode = ConditionsMode::kOnlineCausal;
      } else if (val == "offline" || val == "offline_bracketed") {
        calib_mode = ConditionsMode::kOfflineBracketed;
      } else {
        std::cerr << "error: invalid --calib-mode '" << val << "'\n";
        return EXIT_FAILURE;
      }
    } else if (MatchesOption(arg, "--run-start-utc-ns")) {
      if (!ExtractOption(argc, argv, i, "--run-start-utc-ns", val)) return EXIT_FAILURE;
      std::uint64_t ns = 0;
      if (!ParseUnsigned64(val, ns)) {
        std::cerr << "error: invalid --run-start-utc-ns '" << val << "'\n";
        return EXIT_FAILURE;
      }
      run_start_utc_ns = static_cast<std::int64_t>(ns);
    } else {
      std::cerr << "error: unknown option '" << arg << "'\n";
      PrintUsage(std::cerr, argv[0]);
      return EXIT_FAILURE;
    }
  }

  if (mode == "replay" && replay_cfg.input_path.empty()) {
    std::cerr << "error: --input <run_dir|file.mcap|file.dat> is required when --mode replay\n";
    return EXIT_FAILURE;
  }

  std::signal(SIGINT, HandleShutdownSignal);
  std::signal(SIGTERM, HandleShutdownSignal);
  runner_cfg.external_stop_flag = &g_stop_requested;

  std::unique_ptr<IRawStreamSource> source;
  if (mode == "live") {
    source = std::make_unique<LiveZmqRawSource>(live_cfg);
  } else {
    source = std::make_unique<McapReplaySource>(replay_cfg);
  }

  std::unique_ptr<muon::conditions::SqliteConditionsStore> ro_store;
  std::optional<muon::conditions::ChannelMap> cmap;
  std::unique_ptr<HitCalibrator> calibrator;
  std::unique_ptr<CalibratingFrameSink> calib_sink;

  if (!channel_map_path.empty()) {
    muon::conditions::ChannelMap loaded{};
    std::string cmap_err;
    if (muon::conditions::LoadChannelMapFromLegacySiteDir(channel_map_path, loaded, cmap_err) ||
        muon::conditions::ChannelMap::LoadFromDirectory(channel_map_path, nullptr, loaded,
                                                        cmap_err)) {
      cmap = std::move(loaded);
    } else {
      std::cerr << "error: failed to load --channel-map '" << channel_map_path << "': " << cmap_err
                << "\n";
      return EXIT_FAILURE;
    }
  }

  if (!conditions_db_dir.empty()) {
    ro_store = std::make_unique<muon::conditions::SqliteConditionsStore>();
    std::string db_err;
    if (!ro_store->OpenReadOnly(conditions_db_dir, db_err)) {
      std::cerr << "error: failed to open read-only --conditions-db '" << conditions_db_dir
                << "': " << db_err << "\n";
      return EXIT_FAILURE;
    }
    HitCalibratorOptions hc_opts{};
    hc_opts.thresholds.conditions_mode = calib_mode;
    hc_opts.run_start_utc_ns = run_start_utc_ns;
    calibrator = std::make_unique<HitCalibrator>(hc_opts, ro_store.get(), std::move(cmap));
    calib_sink = std::make_unique<CalibratingFrameSink>(*calibrator, run_start_utc_ns);
  }

  PreprocessRunner runner(runner_cfg);
  const PreprocessSummary summary = runner.Run(*source, calib_sink.get());

  std::string summary_json = PreprocessSummaryToJson(summary, /*pretty=*/true);
  if (calibrator) {
    const auto pos = summary_json.rfind('}');
    if (pos != std::string::npos) {
      std::string extra = ",\n  \"hit_calibrator\": {\n"
                          "    \"frames_calibrated\": " +
                          std::to_string(calibrator->frames_calibrated()) +
                          ",\n    \"raw_hits_seen\": " +
                          std::to_string(calibrator->raw_hits_seen()) +
                          ",\n    \"frames_without_pedestal_iov\": " +
                          std::to_string(calibrator->frames_without_pedestal_iov()) +
                          ",\n    \"calibrated_hits_selected\": " +
                          std::to_string(calibrator->calibrated_hits_selected()) +
                          ",\n    \"errors\": " +
                          std::to_string(calib_sink ? calib_sink->error_count() : 0U) + "\n  }\n}";
      summary_json.replace(pos, 1U, extra);
    }
  }
  if (!summary_json_path.empty()) {
    std::ofstream out(summary_json_path, std::ios::out | std::ios::trunc);
    if (!out.is_open()) {
      std::cerr << "error: failed to write --summary-json '" << summary_json_path << "'\n";
      return EXIT_FAILURE;
    }
    out << summary_json << '\n';
    out.flush();
  }

  std::cout << summary_json << std::endl;

  if (summary.had_source_error) {
    std::cerr << "error: preprocess failed: " << summary.last_error << "\n";
    return EXIT_FAILURE;
  }
  return EXIT_SUCCESS;
}
