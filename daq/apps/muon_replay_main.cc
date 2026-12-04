#include <algorithm>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>

#include <nlohmann/json.hpp>

#include "muon/daq/buffer/slab_store.hh"
#include "muon/daq/stream/raw_stream_source.hh"
#include "muon/daq/stream/raw_stream_tap.hh"

namespace {

volatile std::sig_atomic_t g_stop_requested = 0;

void HandleSignal(int) noexcept { g_stop_requested = 1; }

void PrintUsage(std::ostream& out, const char* prog) {
  out << "Usage: " << prog << " --input <run_dir|file.mcap|file.dat> [options]\n\n"
      << "Options:\n"
      << "  --input <path>               Run directory, .mcap segment, or bare FX3 .dat file (required)\n"
      << "  --endpoint <uri>             ZeroMQ PUB endpoint (default: ipc:///tmp/muon_daq_raw.ipc)\n"
      << "  --topic <topic>              ZeroMQ PUB topic (default: muon.daq.raw)\n"
      << "  --pacing <mode>              max|original|scaled (default: max)\n"
      << "  --scale <double>             Time scale factor for --pacing scaled (default: 1.0)\n"
      << "  --clock <policy>             recorded|host (default: recorded)\n"
      << "  --startup-delay-ms <int>     Wait before publishing for ZMQ slow-joiner connect (default: 200)\n"
      << "  --quiet                      Suppress stderr progress logs (JSON summary still printed on stdout)\n"
      << "  --help, -h                   Show this help message and exit\n";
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

bool ParseInt(const std::string& value, int& out) {
  if (value.empty()) {
    return false;
  }
  char* end = nullptr;
  const long parsed = std::strtol(value.c_str(), &end, 10);
  if (end == nullptr || *end != '\0') {
    return false;
  }
  out = static_cast<int>(parsed);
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

  McapReplaySourceConfig src_cfg{};
  src_cfg.clock_policy = RawClockPolicy::kReplayRecordedTime;
  src_cfg.pacing_mode = ReplayPacingMode::kMaxThroughput;
  src_cfg.pacing_scale = 1.0;
  src_cfg.queue_capacity = 64;

  RawStreamTapConfig tap_cfg{};
  tap_cfg.endpoint = "ipc:///tmp/muon_daq_raw.ipc";
  tap_cfg.topic = "muon.daq.raw";
  tap_cfg.sndhwm = 1024;
  tap_cfg.io_threads = 1;

  int startup_delay_ms = 200;
  bool quiet = false;

  for (int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "--help" || arg == "-h") {
      PrintUsage(std::cout, argv[0]);
      return EXIT_SUCCESS;
    }
    if (arg == "--quiet") {
      quiet = true;
      continue;
    }

    std::string val;
    if (MatchesOption(arg, "--input")) {
      if (!ExtractOption(argc, argv, i, "--input", val)) return EXIT_FAILURE;
      src_cfg.input_path = val;
    } else if (MatchesOption(arg, "--endpoint")) {
      if (!ExtractOption(argc, argv, i, "--endpoint", val)) return EXIT_FAILURE;
      tap_cfg.endpoint = val;
    } else if (MatchesOption(arg, "--topic")) {
      if (!ExtractOption(argc, argv, i, "--topic", val)) return EXIT_FAILURE;
      tap_cfg.topic = val;
    } else if (MatchesOption(arg, "--pacing")) {
      if (!ExtractOption(argc, argv, i, "--pacing", val)) return EXIT_FAILURE;
      if (val == "max" || val == "max_throughput") {
        src_cfg.pacing_mode = ReplayPacingMode::kMaxThroughput;
      } else if (val == "original" || val == "original_time") {
        src_cfg.pacing_mode = ReplayPacingMode::kOriginalTime;
      } else if (val == "scaled" || val == "scaled_time") {
        src_cfg.pacing_mode = ReplayPacingMode::kScaledTime;
      } else {
        std::cerr << "error: invalid --pacing '" << val
                  << "' (expected max, original, or scaled)\n";
        return EXIT_FAILURE;
      }
    } else if (MatchesOption(arg, "--scale")) {
      if (!ExtractOption(argc, argv, i, "--scale", val)) return EXIT_FAILURE;
      double sc = 1.0;
      if (!ParseDouble(val, sc) || !(sc > 0.0)) {
        std::cerr << "error: invalid --scale '" << val << "' (must be finite > 0)\n";
        return EXIT_FAILURE;
      }
      src_cfg.pacing_scale = sc;
    } else if (MatchesOption(arg, "--clock")) {
      if (!ExtractOption(argc, argv, i, "--clock", val)) return EXIT_FAILURE;
      if (val == "recorded" || val == "replay_recorded_time") {
        src_cfg.clock_policy = RawClockPolicy::kReplayRecordedTime;
      } else if (val == "host" || val == "replay_host_now") {
        src_cfg.clock_policy = RawClockPolicy::kReplayHostNow;
      } else if (val == "live" || val == "live_edge") {
        src_cfg.clock_policy = RawClockPolicy::kLiveEdge;
      } else {
        std::cerr << "error: invalid --clock '" << val << "' (expected recorded or host)\n";
        return EXIT_FAILURE;
      }
    } else if (MatchesOption(arg, "--startup-delay-ms")) {
      if (!ExtractOption(argc, argv, i, "--startup-delay-ms", val)) return EXIT_FAILURE;
      int delay = 0;
      if (!ParseInt(val, delay) || delay < 0) {
        std::cerr << "error: invalid --startup-delay-ms '" << val << "' (must be >= 0)\n";
        return EXIT_FAILURE;
      }
      startup_delay_ms = delay;
    } else {
      std::cerr << "error: unknown option '" << arg << "'\n";
      PrintUsage(std::cerr, argv[0]);
      return EXIT_FAILURE;
    }
  }

  if (src_cfg.input_path.empty()) {
    std::cerr << "error: --input <run_dir|file.mcap|file.dat> is required\n";
    PrintUsage(std::cerr, argv[0]);
    return EXIT_FAILURE;
  }

  std::signal(SIGINT, HandleSignal);
  std::signal(SIGTERM, HandleSignal);

  McapReplaySource source(src_cfg);
  if (!source.Open()) {
    std::cerr << "error: failed to open replay input '" << src_cfg.input_path
              << "': " << source.last_error() << "\n";
    return EXIT_FAILURE;
  }

  SlabStoreConfig slab_cfg{};
  slab_cfg.slot_count = 128;
  slab_cfg.slot_bytes = 256U * 1024U;
  SlabStore slab_store(slab_cfg);

  ZmqStreamTap tap(tap_cfg);
  if (!tap.Start()) {
    std::cerr << "error: failed to bind ZeroMQ PUB tap on '" << tap_cfg.endpoint << "'\n";
    source.Close();
    return EXIT_FAILURE;
  }

  const RawSourceMetadata init_meta = source.metadata();
  if (!quiet) {
    std::cerr << "muon_replay publishing"
              << " input=" << src_cfg.input_path
              << " files=" << init_meta.resolved_files.size()
              << " run_id=" << init_meta.run_id
              << " endpoint=" << tap_cfg.endpoint
              << " topic=" << tap_cfg.topic
              << " pacing=" << ReplayPacingModeName(src_cfg.pacing_mode)
              << " scale=" << src_cfg.pacing_scale
              << " clock=" << RawClockPolicyName(src_cfg.clock_policy)
              << " startup_delay_ms=" << startup_delay_ms
              << std::endl;
  }

  // Allow slow-joiner ZeroMQ subscribers to establish subscriptions before publishing chunk 1.
  if (startup_delay_ms > 0) {
    const auto delay_end =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(startup_delay_ms);
    while (g_stop_requested == 0 && std::chrono::steady_clock::now() < delay_end) {
      const auto remain = std::chrono::duration_cast<std::chrono::milliseconds>(
          delay_end - std::chrono::steady_clock::now());
      const auto step = std::min<long long>(remain.count(), 10LL);
      if (step > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(step));
      } else {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    }
  }

  const auto replay_start = std::chrono::steady_clock::now();
  std::uint64_t chunks_read = 0;
  std::uint64_t publish_seq = 0;
  bool read_error = false;
  std::string error_msg;

  auto publish_slice = [&](const std::byte* data,
                           std::size_t len,
                           std::uint64_t mono_ns,
                           std::uint16_t first_frame_index,
                           std::uint16_t frame_count) -> bool {
    const std::uint64_t seq = ++publish_seq;
    while (g_stop_requested == 0) {
      SlabLease lease = slab_store.TryAcquire();
      if (!lease) {
        std::this_thread::sleep_for(std::chrono::microseconds(200));
        continue;
      }
      if (len > 0 && data != nullptr) {
        std::memcpy(lease.mutable_data(), data, len);
      }
      lease.meta().valid_bytes = static_cast<std::uint32_t>(len);
      lease.meta().sequence_no = seq;
      lease.meta().host_mono_ns = mono_ns;
      lease.meta().first_frame_index = first_frame_index;
      lease.meta().frame_count = frame_count;
      lease.meta().flags = kRawSegFlagNone;

      if (tap.TryPublish(std::move(lease))) {
        return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
  };

  RawStreamChunk chunk{};
  while (g_stop_requested == 0) {
    const RawReadStatus st = source.Read(chunk, 100);
    if (st == RawReadStatus::kTimeout) {
      continue;
    }
    if (st == RawReadStatus::kEndOfStream) {
      break;
    }
    if (st == RawReadStatus::kError) {
      read_error = true;
      error_msg = source.last_error();
      break;
    }

    ++chunks_read;
    const std::size_t max_slice = slab_store.slot_bytes();
    if (chunk.bytes.empty()) {
      if (!publish_slice(nullptr, 0, chunk.observed_mono_ns, chunk.first_frame_index,
                         chunk.frame_count)) {
        break;
      }
      continue;
    }

    std::size_t off = 0;
    while (off < chunk.bytes.size() && g_stop_requested == 0) {
      const std::size_t step = std::min(max_slice, chunk.bytes.size() - off);
      const std::uint16_t ffi = (off == 0) ? chunk.first_frame_index : 0U;
      const std::uint16_t fc = (off == 0) ? chunk.frame_count : 0U;
      if (!publish_slice(chunk.bytes.data() + off, step, chunk.observed_mono_ns, ffi, fc)) {
        break;
      }
      off += step;
    }
  }

  // Wait for libzmq's I/O thread to release all zero-copy slabs before stopping (LINGER=0).
  const auto drain_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (slab_store.active_slots() > 0 && std::chrono::steady_clock::now() < drain_deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  if (g_stop_requested == 0 && !read_error) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }

  const auto replay_end = std::chrono::steady_clock::now();
  const double elapsed_ms =
      std::chrono::duration<double, std::milli>(replay_end - replay_start).count();

  const RawSourceMetadata final_meta = source.metadata();
  const McapReplayStats rstats = source.stats();
  const RawStreamTapStats tstats = tap.stats();

  source.Close();
  tap.Stop();

  nlohmann::json summary = {
      {"ok", !read_error},
      {"input", src_cfg.input_path},
      {"run_id", final_meta.run_id},
      {"source_id", final_meta.source_id},
      {"endpoint", tap_cfg.endpoint},
      {"topic", tap_cfg.topic},
      {"clock_policy", RawClockPolicyName(final_meta.clock_policy)},
      {"pacing_mode", ReplayPacingModeName(final_meta.pacing_mode)},
      {"pacing_scale", final_meta.pacing_scale},
      {"files_resolved", final_meta.resolved_files.size()},
      {"files_read", rstats.files_read},
      {"chunks_read", chunks_read},
      {"chunks_published", tstats.published_chunks},
      {"chunks_dropped", tstats.dropped_chunks},
      {"bytes_published", tstats.published_bytes},
      {"status_records", rstats.status_records},
      {"clock_records", rstats.clock_records},
      {"parse_diag_records", rstats.parse_diag_records},
      {"container_crc_errors", rstats.container_crc_errors},
      {"truncated_tail_seen", rstats.truncated_tail_seen},
      {"interrupted", g_stop_requested != 0},
      {"elapsed_ms", elapsed_ms},
  };
  if (!error_msg.empty()) {
    summary["error"] = error_msg;
  }

  std::cout << summary.dump(2) << std::endl;
  return read_error ? EXIT_FAILURE : EXIT_SUCCESS;
}
