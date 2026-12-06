#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>

#include "muon/daq/core/daq_daemon.hh"
#include "muon/daq/hardware/fx3_threshold_loader.hh"

namespace {

volatile std::sig_atomic_t g_stop_requested = 0;

void HandleShutdownSignal(int) noexcept { g_stop_requested = 1; }

void PrintUsage(std::ostream& out, const char* prog) {
  out << "Usage: " << prog << " [options]\n\n"
      << "Options:\n"
      << "  --mode=fx3|mock                       Board transport mode (default: fx3)\n"
      << "  --mock-file=<path>                    Fixture .dat file for --mode=mock\n"
      << "  --http-host=<addr>                    HTTP/WS/SSE bind host (default: 127.0.0.1)\n"
      << "  --http-port=<port>                    HTTP/WS/SSE bind port (default: 8080)\n"
      << "  --auth-token=<token>                  Bearer token for mutating POSTs (or MUON_AUTH_TOKEN)\n"
      << "  --zmq-endpoint=<uri>                  ZeroMQ raw tap endpoint (default: ipc:///tmp/muon_daq_raw.ipc)\n"
      << "  --output-dir=<dir>                    Output directory for MCAP segments + run_manifest.json (empty = disabled)\n"
      << "  --storage-profile=<profile>           disabled|emmc_only|external_ssd (default: emmc_only when --output-dir set)\n"
      << "  --threshold-mode=field_relative|lab_absolute\n"
      << "                                        Threshold wire convention (default: field_relative)\n"
      << "  --threshold-file=<path>               Optional JSON/CSV per-channel threshold table (adm,chip,ch,threshold)\n"
      << "  --default-threshold=<val>             Default absolute ADC threshold (decimal or 0x hex, default: 0x4A00)\n"
      << "  --acq-mode=cosmic|baseline            Acquisition mode (default: cosmic)\n"
      << "  --trigger-layers=<n>                  Back-end trigger layer count for opcode 0x81 (default: 3)\n"
      << "  --chips-per-adm=<n>                   Chips per ADM board (default: 6)\n"
      << "  --threshold-count=<n>                 Threshold count for opcode 0x05 (default: 2)\n"
      << "  --adm-select=<mask>                   Optional ADM bitmask override, e.g. 0x07 (0 = auto from Check 0x01)\n"
      << "  --device-id=<id>                      Device identifier for run provenance (default: shentie-device-3)\n"
      << "  --mock-chunk-bytes=<n>                Mock replay chunk size in bytes (default: 16384)\n"
      << "  --mock-chunk-interval-ms=<ms>         Mock replay inter-chunk interval in ms (default: 0)\n"
      << "  --mock-loop                           Loop mock fixture continuously until stop\n"
      << "  --help, -h                            Show this help message and exit\n";
}

bool ParseUnsigned(const std::string& value, unsigned long& out) {
  if (value.empty()) {
    return false;
  }
  char* end = nullptr;
  const unsigned long parsed = std::strtoul(value.c_str(), &end, 0);
  if (end == nullptr || *end != '\0') {
    return false;
  }
  out = parsed;
  return true;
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

bool MatchesOption(std::string_view arg, std::string_view flag) {
  if (arg == flag) {
    return true;
  }
  return arg.size() > flag.size() && arg.substr(0, flag.size()) == flag && arg[flag.size()] == '=';
}

}  // namespace

int main(int argc, char** argv) {
  using namespace muon::daq;

  DaqDaemonConfig cfg{};
  cfg.mode = DaqBoardMode::kFx3;
  cfg.http.bind_host = "127.0.0.1";
  cfg.http.port = 8080;
  if (const char* env_tok = std::getenv("MUON_AUTH_TOKEN"); env_tok != nullptr) {
    cfg.http.auth_token = env_tok;
  }
  cfg.tap.endpoint = "ipc:///tmp/muon_daq_raw.ipc";
  cfg.fx3.threshold_convention = ThresholdConvention::kFieldRelative;
  cfg.fx3.acquisition_mode = Fx3AcquisitionMode::kCosmic;
  cfg.mock.board.threshold_convention = ThresholdConvention::kFieldRelative;
  cfg.mock.board.acquisition_mode = Fx3AcquisitionMode::kCosmic;
  bool storage_profile_explicit = false;
  std::string threshold_file_arg;

  for (int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "--help" || arg == "-h") {
      PrintUsage(std::cout, argv[0]);
      return EXIT_SUCCESS;
    }
    if (arg == "--mock-loop") {
      cfg.mock.loop_fixture = true;
      continue;
    }

    std::string val;
    if (MatchesOption(arg, "--mode")) {
      if (!ExtractOption(argc, argv, i, "--mode", val)) return EXIT_FAILURE;
      if (val == "fx3") {
        cfg.mode = DaqBoardMode::kFx3;
      } else if (val == "mock") {
        cfg.mode = DaqBoardMode::kMock;
      } else {
        std::cerr << "error: invalid --mode '" << val << "' (expected fx3 or mock)\n";
        return EXIT_FAILURE;
      }
    } else if (MatchesOption(arg, "--mock-file")) {
      if (!ExtractOption(argc, argv, i, "--mock-file", val)) return EXIT_FAILURE;
      cfg.mock.fixture_path = val;
    } else if (MatchesOption(arg, "--http-host")) {
      if (!ExtractOption(argc, argv, i, "--http-host", val)) return EXIT_FAILURE;
      cfg.http.bind_host = val;
    } else if (MatchesOption(arg, "--http-port")) {
      if (!ExtractOption(argc, argv, i, "--http-port", val)) return EXIT_FAILURE;
      unsigned long port = 0;
      if (!ParseUnsigned(val, port) || port == 0 || port > 65535UL) {
        std::cerr << "error: invalid --http-port '" << val << "'\n";
        return EXIT_FAILURE;
      }
      cfg.http.port = static_cast<int>(port);
    } else if (MatchesOption(arg, "--auth-token")) {
      if (!ExtractOption(argc, argv, i, "--auth-token", val)) return EXIT_FAILURE;
      cfg.http.auth_token = val;
    } else if (MatchesOption(arg, "--zmq-endpoint")) {
      if (!ExtractOption(argc, argv, i, "--zmq-endpoint", val)) return EXIT_FAILURE;
      cfg.tap.endpoint = val;
    } else if (MatchesOption(arg, "--output-dir")) {
      if (!ExtractOption(argc, argv, i, "--output-dir", val)) return EXIT_FAILURE;
      cfg.output_dir = val;
    } else if (MatchesOption(arg, "--storage-profile")) {
      if (!ExtractOption(argc, argv, i, "--storage-profile", val)) return EXIT_FAILURE;
      if (val != "disabled" && val != "emmc_only" && val != "external_ssd") {
        std::cerr << "error: invalid --storage-profile '" << val << "'\n";
        return EXIT_FAILURE;
      }
      cfg.storage_profile = val;
      storage_profile_explicit = true;
    } else if (MatchesOption(arg, "--threshold-mode")) {
      if (!ExtractOption(argc, argv, i, "--threshold-mode", val)) return EXIT_FAILURE;
      ThresholdConvention conv = ThresholdConvention::kFieldRelative;
      if (val == "field_relative") {
        conv = ThresholdConvention::kFieldRelative;
      } else if (val == "lab_absolute") {
        conv = ThresholdConvention::kLabAbsolute;
      } else {
        std::cerr << "error: invalid --threshold-mode '" << val
                  << "' (expected field_relative or lab_absolute)\n";
        return EXIT_FAILURE;
      }
      cfg.fx3.threshold_convention = conv;
      cfg.mock.board.threshold_convention = conv;
    } else if (MatchesOption(arg, "--threshold-file")) {
      if (!ExtractOption(argc, argv, i, "--threshold-file", val)) return EXIT_FAILURE;
      threshold_file_arg = val;
    } else if (MatchesOption(arg, "--default-threshold")) {
      if (!ExtractOption(argc, argv, i, "--default-threshold", val)) return EXIT_FAILURE;
      unsigned long th = 0;
      if (!ParseUnsigned(val, th) || th > 0xFFFFFFFFUL) {
        std::cerr << "error: invalid --default-threshold '" << val << "'\n";
        return EXIT_FAILURE;
      }
      cfg.fx3.default_absolute_threshold = static_cast<std::uint32_t>(th);
      cfg.mock.board.default_absolute_threshold = static_cast<std::uint32_t>(th);
    } else if (MatchesOption(arg, "--acq-mode")) {
      if (!ExtractOption(argc, argv, i, "--acq-mode", val)) return EXIT_FAILURE;
      Fx3AcquisitionMode mode = Fx3AcquisitionMode::kCosmic;
      if (val == "cosmic") {
        mode = Fx3AcquisitionMode::kCosmic;
      } else if (val == "baseline") {
        mode = Fx3AcquisitionMode::kBaseline;
      } else {
        std::cerr << "error: invalid --acq-mode '" << val
                  << "' (expected cosmic or baseline)\n";
        return EXIT_FAILURE;
      }
      cfg.fx3.acquisition_mode = mode;
      cfg.mock.board.acquisition_mode = mode;
    } else if (MatchesOption(arg, "--trigger-layers")) {
      if (!ExtractOption(argc, argv, i, "--trigger-layers", val)) return EXIT_FAILURE;
      unsigned long layers = 0;
      if (!ParseUnsigned(val, layers) || layers > 255UL) {
        std::cerr << "error: invalid --trigger-layers '" << val << "'\n";
        return EXIT_FAILURE;
      }
      cfg.fx3.trigger_layers = static_cast<std::uint8_t>(layers);
      cfg.mock.board.trigger_layers = static_cast<std::uint8_t>(layers);
    } else if (MatchesOption(arg, "--chips-per-adm")) {
      if (!ExtractOption(argc, argv, i, "--chips-per-adm", val)) return EXIT_FAILURE;
      unsigned long chips = 0;
      if (!ParseUnsigned(val, chips) || chips == 0 || chips > 255UL) {
        std::cerr << "error: invalid --chips-per-adm '" << val << "'\n";
        return EXIT_FAILURE;
      }
      cfg.fx3.chips_per_adm = static_cast<std::size_t>(chips);
      cfg.mock.board.chips_per_adm = static_cast<std::size_t>(chips);
    } else if (MatchesOption(arg, "--threshold-count")) {
      if (!ExtractOption(argc, argv, i, "--threshold-count", val)) return EXIT_FAILURE;
      unsigned long cnt = 0;
      if (!ParseUnsigned(val, cnt) || cnt > 255UL) {
        std::cerr << "error: invalid --threshold-count '" << val << "'\n";
        return EXIT_FAILURE;
      }
      cfg.fx3.threshold_count = static_cast<std::uint8_t>(cnt);
      cfg.mock.board.threshold_count = static_cast<std::uint8_t>(cnt);
    } else if (MatchesOption(arg, "--adm-select")) {
      if (!ExtractOption(argc, argv, i, "--adm-select", val)) return EXIT_FAILURE;
      unsigned long mask = 0;
      if (!ParseUnsigned(val, mask) || mask > 255UL) {
        std::cerr << "error: invalid --adm-select '" << val << "'\n";
        return EXIT_FAILURE;
      }
      cfg.fx3.adm_select_override = static_cast<std::uint8_t>(mask);
      cfg.mock.board.adm_select_override = static_cast<std::uint8_t>(mask);
    } else if (MatchesOption(arg, "--device-id")) {
      if (!ExtractOption(argc, argv, i, "--device-id", val)) return EXIT_FAILURE;
      cfg.device_id = val;
    } else if (MatchesOption(arg, "--mock-chunk-bytes")) {
      if (!ExtractOption(argc, argv, i, "--mock-chunk-bytes", val)) return EXIT_FAILURE;
      unsigned long chunk_bytes = 0;
      if (!ParseUnsigned(val, chunk_bytes) || chunk_bytes == 0) {
        std::cerr << "error: invalid --mock-chunk-bytes '" << val << "'\n";
        return EXIT_FAILURE;
      }
      cfg.mock.chunk_bytes = static_cast<std::size_t>(chunk_bytes);
    } else if (MatchesOption(arg, "--mock-chunk-interval-ms")) {
      if (!ExtractOption(argc, argv, i, "--mock-chunk-interval-ms", val)) return EXIT_FAILURE;
      unsigned long ms = 0;
      if (!ParseUnsigned(val, ms)) {
        std::cerr << "error: invalid --mock-chunk-interval-ms '" << val << "'\n";
        return EXIT_FAILURE;
      }
      cfg.mock.chunk_interval_ms = static_cast<std::uint32_t>(ms);
    } else {
      std::cerr << "error: unknown option '" << arg << "'\n";
      PrintUsage(std::cerr, argv[0]);
      return EXIT_FAILURE;
    }
  }

  if (cfg.mode == DaqBoardMode::kMock && cfg.mock.fixture_path.empty()) {
    std::cerr << "error: --mock-file=<path> is required when --mode=mock\n";
    return EXIT_FAILURE;
  }
  if (!storage_profile_explicit) {
    cfg.storage_profile = cfg.output_dir.empty() ? "disabled" : "emmc_only";
  }
  {
    std::uint32_t wire_check = 0;
    if (!ConvertFx3ThresholdToWire(
            cfg.fx3.default_absolute_threshold, cfg.fx3.threshold_convention, wire_check)) {
      std::cerr << "error: --default-threshold is out of valid range for --threshold-mode\n";
      return EXIT_FAILURE;
    }
  }
  if (!threshold_file_arg.empty()) {
    const auto loaded = LoadFx3ThresholdsFromFile(
        threshold_file_arg, cfg.fx3.chips_per_adm, cfg.fx3.threshold_convention,
        cfg.fx3.default_absolute_threshold);
    if (!loaded.ok) {
      std::cerr << "error: failed to load --threshold-file '" << threshold_file_arg
                << "': " << loaded.error << "\n";
      return EXIT_FAILURE;
    }
    cfg.fx3.chip_thresholds = loaded.chip_thresholds;
    cfg.mock.board.chip_thresholds = loaded.chip_thresholds;
    cfg.threshold_file = threshold_file_arg;
    cfg.threshold_content_sha256 = loaded.content_sha256;
  }

  std::signal(SIGINT, HandleShutdownSignal);
  std::signal(SIGTERM, HandleShutdownSignal);

  DaqDaemon daemon(cfg);
  if (!daemon.Start()) {
    std::cerr << "error: failed to start muon_daqd (http=" << cfg.http.bind_host << ":"
              << cfg.http.port << ", zmq=" << cfg.tap.endpoint << ")\n";
    return EXIT_FAILURE;
  }

  std::cout << "muon_daqd started"
            << " mode=" << (cfg.mode == DaqBoardMode::kMock ? "mock" : "fx3")
            << " http=" << cfg.http.bind_host << ":" << daemon.http_bound_port()
            << " zmq=" << daemon.zmq_endpoint()
            << " output_dir=" << (cfg.output_dir.empty() ? "<disabled>" : cfg.output_dir)
            << std::endl;

  while (g_stop_requested == 0) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }

  std::cout << "muon_daqd shutting down..." << std::endl;
  daemon.Stop();
  return EXIT_SUCCESS;
}
