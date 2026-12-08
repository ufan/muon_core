#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>

#include <CLI/CLI.hpp>

#include "muon/conditions/channel_map.hh"
#include "muon/conditions/conditions_store.hh"
#include "muon/preprocess/hit_calibrator.hh"
#include "muon/preprocess/preprocess_runner.hh"
#include "muon/preprocess/raw_chunk_source.hh"
#ifdef MUON_WITH_IO_MCAP
#include "muon/io/mcap_io.hh"
#endif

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

}  // namespace

int main(int argc, char** argv) {
  using namespace muon::preprocess;

  std::string input_path;
  PreprocessRunnerConfig runner_cfg{};
  std::string summary_json_path;
  std::string conditions_db_dir;
  std::string channel_map_path;
  std::string calib_mode_str = "online";
  ConditionsMode calib_mode = ConditionsMode::kOnlineCausal;
  std::int64_t run_start_utc_ns = 0;

  CLI::App app{"muon_preprocess — Hardware-free Level-2 FX3 preprocess consumer & DQM analyzer"};
  app.set_config("--cli-config", "", "Read CLI11 options from TOML/INI file", false);
  app.add_option("--input", input_path, "Raw FX3 .dat capture path")
      ->required()
      ->envname("MUON_PREPROCESS_INPUT");
  app.add_option("--telemetry-jsonl", runner_cfg.telemetry_jsonl_path,
                 "Periodic JSONL telemetry output path");
  app.add_option("--telemetry-interval-s", runner_cfg.telemetry_interval_s,
                 "Telemetry interval in seconds")
      ->check(CLI::PositiveNumber);
  app.add_option("--summary-json", summary_json_path, "Write final JSON summary to file")
      ->envname("MUON_PREPROCESS_SUMMARY_JSON");
  app.add_option("--max-frames", runner_cfg.max_frames,
                 "Stop after N decoded USB frames (0 = unlimited)");
  app.add_option("--max-seconds", runner_cfg.max_seconds,
                 "Stop after S wall-clock seconds (0 = unlimited)")
      ->check(CLI::NonNegativeNumber);
  app.add_option("--burst-threshold-hz", runner_cfg.burst_rate_threshold_hz,
                 "1-second trigger burst threshold in Hz");
  app.add_option("--read-timeout-ms", runner_cfg.read_timeout_ms,
                 "Read chunk timeout in ms [1..60000]")
      ->check(CLI::Range(1, 60000));
  app.add_option("--conditions-db", conditions_db_dir,
                 "Read-only conditions.db dir for HitCalibrator")
      ->envname("MUON_PREPROCESS_CONDITIONS_DB");
  app.add_option("--channel-map", channel_map_path,
                 "ChannelMap path for strip neighbor seeding")
      ->envname("MUON_PREPROCESS_CHANNEL_MAP");
  app.add_option("--calib-mode", calib_mode_str,
                 "HitCalibrator IOV mode (online|online_causal|offline|offline_bracketed)")
      ->check(CLI::IsMember({"online", "online_causal", "offline", "offline_bracketed"}))
      ->envname("MUON_PREPROCESS_CALIB_MODE");
  app.add_option("--run-start-utc-ns", run_start_utc_ns,
                 "UTC anchor (ns) for HitCalibrator frame time")
      ->check(CLI::NonNegativeNumber);

  CLI11_PARSE(app, argc, argv);

  if (calib_mode_str == "offline" || calib_mode_str == "offline_bracketed") {
    calib_mode = ConditionsMode::kOfflineBracketed;
  } else {
    calib_mode = ConditionsMode::kOnlineCausal;
  }

  std::signal(SIGINT, HandleShutdownSignal);
  std::signal(SIGTERM, HandleShutdownSignal);
  runner_cfg.external_stop_flag = &g_stop_requested;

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
