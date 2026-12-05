#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <regex>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "muon/daq/buffer/monotonic_event_signal.hh"
#include "muon/daq/core/daq_daemon.hh"
#include "muon/daq/hardware/fx3_stream_demuxer.hh"
#include "muon/daq/hardware/fx3_wire_codec.hh"
#include "muon/daq/persistence/raw_segment.hh"
#include "muon/daq/persistence/sha256.hh"
#include "muon/daq/stream/raw_stream_tap.hh"
#include "readerwriterqueue.h"

namespace {

namespace fs = std::filesystem;

using muon::daq::ByteSpan;
using muon::daq::Clock;
using muon::daq::ClockCorrelationRecord;
using muon::daq::DaqBoardMode;
using muon::daq::DaqDaemon;
using muon::daq::DaqDaemonConfig;
using muon::daq::DemuxFrameMeta;
using muon::daq::Fx3AcquisitionMode;
using muon::daq::Fx3StreamDemuxer;
using muon::daq::IDemuxSink;
using muon::daq::IRawSegmentSink;
using muon::daq::McapCompressionMode;
using muon::daq::McapRawSegmentReader;
using muon::daq::ParseDiagnosticsRecord;
using muon::daq::RawSegmentSummary;
using muon::daq::RawTapFrameHeader;
using muon::daq::ThresholdConvention;
using muon::daq::TimePoint;
using muon::daq::ZmqStreamSubscriber;

int PickFreeTcpPort() {
  int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return -1;
  }
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    ::close(fd);
    return -1;
  }
  socklen_t len = sizeof(addr);
  if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
    ::close(fd);
    return -1;
  }
  const int port = ntohs(addr.sin_port);
  ::close(fd);
  return port;
}

int ConnectLoopback(int port) {
  int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return -1;
  }
  timeval tv{5, 0};
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = htons(static_cast<std::uint16_t>(port));
  if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    ::close(fd);
    return -1;
  }
  return fd;
}

std::string HttpExchange(int port, const std::string& raw_req) {
  int fd = ConnectLoopback(port);
  if (fd < 0) {
    return {};
  }
  if (::send(fd, raw_req.data(), raw_req.size(), 0) < 0) {
    ::close(fd);
    return {};
  }
  std::string out;
  char buf[4096];
  for (;;) {
    const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
    if (n <= 0) {
      break;
    }
    out.append(buf, static_cast<std::size_t>(n));
  }
  ::close(fd);
  return out;
}

std::string HttpGet(int port, const std::string& path) {
  return HttpExchange(port,
                      "GET " + path +
                          " HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
}

std::string HttpPostJson(int port,
                         const std::string& path,
                         const std::string& json_body,
                         const std::string& extra_headers = {}) {
  return HttpExchange(
      port,
      "POST " + path +
          " HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\nContent-Length: " +
          std::to_string(json_body.size()) + "\r\n" + extra_headers +
          "Connection: close\r\n\r\n" + json_body);
}

std::string HttpBody(const std::string& raw_resp) {
  const auto pos = raw_resp.find("\r\n\r\n");
  if (pos == std::string::npos) {
    return {};
  }
  return raw_resp.substr(pos + 4);
}

std::vector<std::byte> ReadFileBytes(const std::string& path) {
  std::ifstream in(path, std::ios::binary | std::ios::ate);
  if (!in) {
    return {};
  }
  const auto sz = static_cast<std::size_t>(in.tellg());
  std::vector<std::byte> buf(sz);
  in.seekg(0, std::ios::beg);
  if (sz > 0) {
    in.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(sz));
  }
  return buf;
}

bool VerifyMonotonicSignalAndSpscQueue() {
  muon::daq::MonotonicEventSignal sig;
  if (!sig.valid()) {
    std::cerr << "MonotonicEventSignal eventfd creation failed\n";
    return false;
  }
  moodycamel::ReaderWriterQueue<std::uint64_t> q(128);

  // 1. Timed wait expires monotonically when queue remains empty.
  const auto t0 = std::chrono::steady_clock::now();
  const bool timed_out_got =
      sig.WaitFor(std::chrono::milliseconds(15), [&]() { return q.peek() != nullptr; });
  const auto elapsed_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
          .count();
  if (timed_out_got || elapsed_ms < 10) {
    std::cerr << "MonotonicEventSignal timed wait failed (got=" << timed_out_got
              << ", elapsed_ms=" << elapsed_ms << ")\n";
    return false;
  }

  // 2. Awake fast path: enqueueing a burst of 64 items while consumer is NOT sleeping triggers
  //    ZERO eventfd syscalls (strictly wait-free hot path on producer).
  const std::uint64_t syscalls_before_awake = sig.syscall_notify_count();
  for (std::uint64_t i = 1; i <= 64; ++i) {
    if (!q.try_enqueue(i)) {
      std::cerr << "ReaderWriterQueue try_enqueue failed during awake burst\n";
      return false;
    }
    sig.Notify();
  }
  if (sig.syscall_notify_count() != syscalls_before_awake) {
    std::cerr << "expected 0 eventfd writes while consumer awake, got "
              << (sig.syscall_notify_count() - syscalls_before_awake) << "\n";
    return false;
  }
  for (std::uint64_t i = 1; i <= 64; ++i) {
    std::uint64_t val = 0;
    if (!q.try_dequeue(val) || val != i) {
      std::cerr << "ReaderWriterQueue FIFO mismatch during awake burst\n";
      return false;
    }
  }

  // 3. Instant wake + burst coalescing: consumer sleeps on 500 ms timeout; producer enqueues a
  //    burst of 64 items after 10 ms -> consumer wakes almost immediately (< 150 ms) with at
  //    most 1 eventfd write coalescing the entire burst!
  const std::uint64_t syscalls_before_sleep = sig.syscall_notify_count();
  std::atomic<bool> consumer_entering{false};
  std::thread producer([&]() {
    while (!consumer_entering.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    for (std::uint64_t i = 100; i < 164; ++i) {
      (void)q.try_enqueue(i);
      sig.Notify();
    }
  });

  consumer_entering.store(true, std::memory_order_release);
  const auto wake_t0 = std::chrono::steady_clock::now();
  const bool woke =
      sig.WaitFor(std::chrono::milliseconds(500), [&]() { return q.peek() != nullptr; });
  const auto wake_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - wake_t0)
                           .count();
  producer.join();

  const std::uint64_t wake_syscalls = sig.syscall_notify_count() - syscalls_before_sleep;
  if (!woke || wake_ms >= 200 || wake_syscalls > 1U) {
    std::cerr << "MonotonicEventSignal instant wake / burst coalescing failed (woke=" << woke
              << ", wake_ms=" << wake_ms << ", syscalls=" << wake_syscalls << ")\n";
    return false;
  }
  for (std::uint64_t i = 100; i < 164; ++i) {
    std::uint64_t val = 0;
    if (!q.try_dequeue(val) || val != i) {
      std::cerr << "ReaderWriterQueue FIFO mismatch after coalesced wake\n";
      return false;
    }
  }
  return true;
}

struct ReplayAttachment {
  std::string name;
  std::string media_type;
  std::string payload;
};

struct ReplayCollector final : IRawSegmentSink {
  std::string header;
  std::vector<std::byte> data_bytes;
  std::vector<std::uint64_t> data_log_times;
  std::vector<ParseDiagnosticsRecord> diag_records;
  std::vector<std::vector<std::byte>> status_frames;
  std::vector<ClockCorrelationRecord> clock_records;
  std::vector<ReplayAttachment> attachments;

  void OnSegmentHeader(std::string_view metadata) override { header = std::string(metadata); }

  void OnRawDataChunk(ByteSpan bytes,
                      std::uint64_t host_mono_ns,
                      std::uint16_t,
                      std::uint16_t,
                      std::uint16_t) override {
    data_bytes.insert(data_bytes.end(), bytes.data, bytes.data + bytes.size);
    data_log_times.push_back(host_mono_ns);
  }

  void OnParseDiagnostics(const ParseDiagnosticsRecord& diag) override {
    diag_records.push_back(diag);
  }

  void OnStatusRecord(ByteSpan bytes, std::uint64_t) override {
    status_frames.emplace_back(bytes.data, bytes.data + bytes.size);
  }

  void OnClockCorrelation(const ClockCorrelationRecord& record) override {
    clock_records.push_back(record);
  }

  void OnAttachment(std::string_view name,
                    std::string_view media_type,
                    ByteSpan payload) override {
    ReplayAttachment att{};
    att.name = std::string(name);
    att.media_type = std::string(media_type);
    if (payload.data != nullptr && payload.size > 0) {
      att.payload.assign(reinterpret_cast<const char*>(payload.data), payload.size);
    }
    attachments.push_back(std::move(att));
  }
};

std::string ComputeBytesSha256(const std::vector<std::byte>& bytes) {
  muon::daq::Sha256Hasher h;
  h.Update(bytes.data(), bytes.size());
  return h.FinalHex();
}

bool VerifyAnomalyImmediateParseDiag(const std::vector<std::byte>& raw_f2,
                                     std::size_t expected_frame_count) {
  // Locate the 42nd USB frame in raw_f2 and flip 1 bit in its payload so its CRC fails,
  // well away from the 256-frame sample interval.
  std::vector<std::byte> corrupted = raw_f2;
  std::size_t frames_found = 0;
  std::uint16_t corrupted_frame_index = 0;
  for (std::size_t pos = 0; pos + 28U <= corrupted.size();) {
    const auto b0 = static_cast<std::uint8_t>(corrupted[pos]);
    if (b0 == 0xFAU && pos + 4U <= corrupted.size() &&
        static_cast<std::uint8_t>(corrupted[pos + 3U]) == 0xFEU) {
      pos += 4U;
      continue;
    }
    if (b0 == 0xFFU && static_cast<std::uint8_t>(corrupted[pos + 1U]) == 0xABU &&
        static_cast<std::uint8_t>(corrupted[pos + 2U]) == 0x53U) {
      const std::uint16_t adm_len_words = static_cast<std::uint16_t>(
          (static_cast<std::uint16_t>(static_cast<std::uint8_t>(corrupted[pos + 14U])) << 8U) |
          static_cast<std::uint16_t>(static_cast<std::uint8_t>(corrupted[pos + 15U])));
      const std::size_t frame_bytes = (6U + static_cast<std::size_t>(adm_len_words)) * 4U;
      if (pos + frame_bytes <= corrupted.size()) {
        ++frames_found;
        if (frames_found == 42U) {
          corrupted_frame_index = static_cast<std::uint16_t>(
              (static_cast<std::uint16_t>(static_cast<std::uint8_t>(corrupted[pos + 4U])) << 8U) |
              static_cast<std::uint16_t>(static_cast<std::uint8_t>(corrupted[pos + 5U])));
          // Flip a bit in the CRC word (8 bytes before end of USB frame) so structure stays
          // intact and demuxer/decoder both detect CRC mismatch on frame #42.
          corrupted[pos + frame_bytes - 8U] = static_cast<std::byte>(
              static_cast<std::uint8_t>(corrupted[pos + frame_bytes - 8U]) ^ 0x01U);
          break;
        }
        pos += frame_bytes;
        continue;
      }
    }
    ++pos;
  }
  if (frames_found != 42U) {
    std::cerr << "failed to locate frame #42 in f2_cosmic_t0.dat for anomaly test\n";
    return false;
  }

  const std::string pid_str = std::to_string(static_cast<long>(::getpid()));
  const std::string bad_fixture = "/tmp/muon_daq_anomaly_fixture_" + pid_str + ".dat";
  const std::string ipc_path = "/tmp/muon_daq_anomaly_" + pid_str + ".ipc";
  const std::string out_dir = "/tmp/muon_daq_anomaly_out_" + pid_str;
  {
    std::ofstream out(bad_fixture, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(corrupted.data()),
              static_cast<std::streamsize>(corrupted.size()));
  }
  struct LocalCleanup {
    std::string f;
    std::string ipc;
    std::string dir;
    ~LocalCleanup() {
      std::remove(f.c_str());
      std::remove(ipc.c_str());
      std::error_code ec;
      fs::remove_all(dir, ec);
    }
  } local_cleanup{bad_fixture, ipc_path, out_dir};

  const int port = PickFreeTcpPort();
  if (port <= 0) {
    return false;
  }

  DaqDaemonConfig cfg{};
  cfg.mode = DaqBoardMode::kMock;
  cfg.mock.fixture_path = bad_fixture;
  cfg.mock.chunk_bytes = 4096U;
  cfg.mock.chunk_interval_ms = 0U;
  cfg.http.bind_host = "127.0.0.1";
  cfg.http.port = port;
  cfg.http.worker_threads = 1;
  cfg.http.core_git_sha = "anom001";
  cfg.tap.endpoint = "ipc://" + ipc_path;
  cfg.output_dir = out_dir;
  cfg.storage_profile = "emmc_only";
  cfg.segment_max_raw_bytes = 0U;  // Single segment
  cfg.parse_diag_sample_interval_frames = 256U;
  cfg.parse_diag_interval_ms = 60000U;

  DaqDaemon daemon(cfg);
  if (!daemon.Start()) {
    return false;
  }
  for (int i = 0; i < 40; ++i) {
    int fd = ConnectLoopback(port);
    if (fd >= 0) {
      ::close(fd);
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
  }

  (void)HttpPostJson(port, "/api/v1/daq/commands/connect", R"({"request_id":"a1"})");
  (void)HttpPostJson(port, "/api/v1/daq/commands/configure", R"({"request_id":"a2"})");
  (void)HttpPostJson(port, "/api/v1/daq/commands/start", R"({"request_id":"a3"})");
  if (!daemon.mock_adapter()->WaitForReplayComplete(std::chrono::seconds(5))) {
    daemon.Stop();
    return false;
  }
  (void)HttpPostJson(port, "/api/v1/daq/commands/stop", R"({"request_id":"a4"})");
  const auto metrics = daemon.metrics_snapshot();
  const auto seg_paths = daemon.last_segment_paths();
  daemon.Stop();

  if (metrics.crc_errors != 1U || seg_paths.empty()) {
    std::cerr << "anomaly test expected crc_errors=1, got " << metrics.crc_errors << "\n";
    return false;
  }

  ReplayCollector col;
  const auto bytes = ReadFileBytes(seg_paths[0]);
  const RawSegmentSummary sum =
      McapRawSegmentReader::ReplayBytes(ByteSpan{bytes.data(), bytes.size()}, col);
  if (!sum.cleanly_sealed || sum.crc_errors != 0U) {
    std::cerr << "anomaly test MCAP container unexpectedly failed replay\n";
    return false;
  }
  // Clean frames must remain sampled (far fewer records than total frames), yet the corrupted
  // frame #42 MUST be emitted immediately with !crc_ok and kFx3ParseErrCrcMismatch!
  if (col.diag_records.size() >= expected_frame_count / 4U) {
    std::cerr << "anomaly test expected sampled /daq/parse_diag, got " << col.diag_records.size()
              << " of " << expected_frame_count << "\n";
    return false;
  }
  bool saw_corrupted = false;
  for (const auto& d : col.diag_records) {
    if (d.frame_index == corrupted_frame_index && !d.crc_ok &&
        (d.error_flags & muon::daq::kFx3ParseErrCrcMismatch) != 0U) {
      saw_corrupted = true;
    }
  }
  if (!saw_corrupted) {
    std::cerr << "anomaly test did NOT immediately emit /daq/parse_diag for corrupted frame_index="
              << corrupted_frame_index << " (total diag=" << col.diag_records.size() << ")\n";
    return false;
  }
  return true;
}

struct CleanupGuard {
  std::string ipc_path;
  std::string out_dir;
  ~CleanupGuard() {
    if (!ipc_path.empty()) {
      std::remove(ipc_path.c_str());
    }
    if (!out_dir.empty()) {
      std::error_code ec;
      fs::remove_all(out_dir, ec);
    }
  }
};

}  // namespace

int main() {
  // 1. Verify MonotonicEventSignal + unpatched moodycamel::ReaderWriterQueue handoff
  //    (monotonic timed wait, instant wake, awake zero-syscall fast path, burst coalescing).
  if (!VerifyMonotonicSignalAndSpscQueue()) {
    return EXIT_FAILURE;
  }

  const std::string f2_path =
      std::string(MUON_DAQ_TESTS_SOURCE_DIR) + "/fixtures/f2_cosmic_t0.dat";
  const std::vector<std::byte> raw_f2 = ReadFileBytes(f2_path);
  if (raw_f2.empty()) {
    std::cerr << "failed to read fixture " << f2_path << "\n";
    return EXIT_FAILURE;
  }

  // Build byte-exact reference acquisition bytes from f2_cosmic_t0.dat.
  std::vector<std::byte> expected_clean_data;
  std::size_t expected_frame_count = 0;
  std::size_t expected_inband_status = 0;
  {
    struct RefSink final : IDemuxSink {
      std::vector<std::byte>& clean;
      std::size_t& frames;
      std::size_t& statuses;
      RefSink(std::vector<std::byte>& c, std::size_t& f, std::size_t& s)
          : clean(c), frames(f), statuses(s) {}
      void OnControlStatusBytes(ByteSpan, TimePoint) override { ++statuses; }
      void OnAcquisitionFrame(ByteSpan frame, const DemuxFrameMeta&, TimePoint) override {
        clean.insert(clean.end(), frame.data, frame.data + frame.size);
        ++frames;
      }
    } ref_sink(expected_clean_data, expected_frame_count, expected_inband_status);
    Fx3StreamDemuxer ref_demux;
    ref_demux.IngestChunk(ByteSpan{raw_f2.data(), raw_f2.size()}, Clock::now(), ref_sink);
    ref_demux.FinishStream();
  }
  if (expected_frame_count == 0 || expected_clean_data.empty() || expected_inband_status != 3) {
    std::cerr << "unexpected f2_cosmic_t0.dat reference counts: frames=" << expected_frame_count
              << " status=" << expected_inband_status << "\n";
    return EXIT_FAILURE;
  }

  const int http_port = PickFreeTcpPort();
  if (http_port <= 0) {
    std::cerr << "failed to pick free TCP port\n";
    return EXIT_FAILURE;
  }

  const std::string pid_str = std::to_string(static_cast<long>(::getpid()));
  const std::string ipc_path = "/tmp/muon_daq_daemon_e2e_" + pid_str + ".ipc";
  const std::string out_dir = "/tmp/muon_daq_daemon_e2e_out_" + pid_str;
  std::remove(ipc_path.c_str());
  {
    std::error_code ec;
    fs::remove_all(out_dir, ec);
  }
  CleanupGuard cleanup{ipc_path, out_dir};

  // 2. Configure & start DaqDaemon with MockFx3BoardAdapter replaying f2_cosmic_t0.dat.
  //    Stamp deterministic synthetic RX timestamps so we verify exact RX-time host_mono_ns
  //    propagation into /daq/raw_frames, /daq/parse_diag, and /daq/clock_corr.
  constexpr std::uint64_t kSynthMonoStartNs = 9000000000ULL;
  constexpr std::uint64_t kSynthMonoStepNs = 2500000ULL;

  DaqDaemonConfig cfg{};
  cfg.mode = DaqBoardMode::kMock;
  cfg.mock.fixture_path = f2_path;
  cfg.mock.chunk_bytes = 4096U;
  cfg.mock.chunk_interval_ms = 2U;
  cfg.mock.loop_fixture = false;
  cfg.mock.synthetic_mono_start_ns = kSynthMonoStartNs;
  cfg.mock.synthetic_mono_step_ns = kSynthMonoStepNs;
  cfg.mock.board.threshold_convention = ThresholdConvention::kFieldRelative;
  cfg.mock.board.acquisition_mode = Fx3AcquisitionMode::kCosmic;
  cfg.mock.board.trigger_layers = 2U;

  cfg.http.bind_host = "127.0.0.1";
  cfg.http.port = http_port;
  cfg.http.worker_threads = 2;
  cfg.http.instance_id = "daq-e2e-0";
  cfg.http.core_git_sha = "e2e0001";

  cfg.tap.endpoint = "ipc://" + ipc_path;
  cfg.tap.topic = "muon.daq.raw";
  cfg.tap.sndhwm = 128;

  cfg.slab.slot_count = 128;
  cfg.slab.slot_bytes = 64U * 1024U;
  cfg.ring_capacity = 128;

  cfg.output_dir = out_dir;
  cfg.storage_profile = "emmc_only";
  cfg.mcap.compression = McapCompressionMode::kZstd;
  cfg.mcap.chunk_size_bytes = 32U * 1024U;
  cfg.mcap.enable_fdatasync = true;
  // Rotate aggressively (~129 KiB -> >= 4 segments) to stress background sealer FIFO ordering.
  cfg.segment_max_raw_bytes = 32U * 1024U;
  cfg.flush_interval_ms = 1000U;
  cfg.clock_corr_interval_frames = 128U;
  cfg.parse_diag_sample_interval_frames = 128U;
  cfg.parse_diag_interval_ms = 60000U;

  DaqDaemon daemon(cfg);
  if (!daemon.Start()) {
    std::cerr << "DaqDaemon::Start failed\n";
    return EXIT_FAILURE;
  }

  // Wait for HTTP server readiness.
  bool http_ready = false;
  for (int i = 0; i < 40; ++i) {
    int fd = ConnectLoopback(http_port);
    if (fd >= 0) {
      ::close(fd);
      http_ready = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
  }
  if (!http_ready) {
    std::cerr << "HTTP server did not become ready\n";
    return EXIT_FAILURE;
  }

  // 3. Connect live ZmqStreamSubscriber before starting acquisition.
  ZmqStreamSubscriber sub(daemon.zmq_endpoint(), "muon.daq.raw", 128);
  if (!sub.Connect()) {
    std::cerr << "ZmqStreamSubscriber::Connect failed\n";
    return EXIT_FAILURE;
  }
  // Allow ZMQ PUB/SUB subscription handshake to settle before streaming starts.
  std::this_thread::sleep_for(std::chrono::milliseconds(80));

  std::atomic<bool> stop_sub{false};
  std::atomic<std::uint64_t> sub_chunks{0};
  std::atomic<std::uint64_t> sub_bytes{0};
  std::atomic<bool> sub_header_error{false};
  std::thread sub_thread([&]() {
    std::uint64_t last_seq = 0;
    while (!stop_sub.load(std::memory_order_acquire)) {
      RawTapFrameHeader hdr{};
      std::vector<std::byte> payload;
      if (sub.Receive(hdr, payload, 50)) {
        if (hdr.magic != 0x54415031U || hdr.byte_length != payload.size() || payload.empty() ||
            (last_seq > 0 && hdr.sequence_no <= last_seq)) {
          sub_header_error.store(true, std::memory_order_release);
        }
        last_seq = hdr.sequence_no;
        sub_chunks.fetch_add(1U, std::memory_order_relaxed);
        sub_bytes.fetch_add(payload.size(), std::memory_order_relaxed);
      }
    }
  });

  // 4. Drive HTTP lifecycle: status -> reject invalid start -> connect -> configure -> start.
  {
    const std::string resp = HttpGet(http_port, "/api/v1/daq/status");
    const auto j = nlohmann::json::parse(HttpBody(resp));
    if (resp.find("200 OK") == std::string::npos || j.at("state") != "disconnected") {
      std::cerr << "initial status check failed: " << resp << "\n";
      stop_sub.store(true);
      sub_thread.join();
      return EXIT_FAILURE;
    }

    // Before any run starts, GET /api/v1/daq/runs/current returns RFC 9457 404 NO_ACTIVE_RUN.
    const std::string pre_run = HttpGet(http_port, "/api/v1/daq/runs/current");
    const auto pre_run_json = nlohmann::json::parse(HttpBody(pre_run));
    if (pre_run.find("404 Not Found") == std::string::npos ||
        pre_run.find("application/problem+json") == std::string::npos ||
        pre_run_json.at("error_code") != "NO_ACTIVE_RUN") {
      std::cerr << "expected 404 NO_ACTIVE_RUN before first run: " << pre_run << "\n";
      stop_sub.store(true);
      sub_thread.join();
      return EXIT_FAILURE;
    }

    const std::string bad_start =
        HttpPostJson(http_port, "/api/v1/daq/commands/start", R"({"request_id":"e2e-bad"})");
    if (bad_start.find("409 Conflict") == std::string::npos ||
        bad_start.find("application/problem+json") == std::string::npos) {
      std::cerr << "expected 409 RFC 9457 for premature start: " << bad_start << "\n";
      stop_sub.store(true);
      sub_thread.join();
      return EXIT_FAILURE;
    }

    const std::string conn =
        HttpPostJson(http_port, "/api/v1/daq/commands/connect", R"({"request_id":"e2e-conn"})");
    const auto cj = nlohmann::json::parse(HttpBody(conn));
    if (conn.find("200 OK") == std::string::npos || cj.at("state") != "standby") {
      std::cerr << "connect failed: " << conn << "\n";
      stop_sub.store(true);
      sub_thread.join();
      return EXIT_FAILURE;
    }

    const std::string conf =
        HttpPostJson(http_port, "/api/v1/daq/commands/configure", R"({"request_id":"e2e-conf"})");
    const auto fj = nlohmann::json::parse(HttpBody(conf));
    if (conf.find("200 OK") == std::string::npos || fj.at("state") != "ready") {
      std::cerr << "configure failed: " << conf << "\n";
      stop_sub.store(true);
      sub_thread.join();
      return EXIT_FAILURE;
    }

    const std::string start =
        HttpPostJson(http_port, "/api/v1/daq/commands/start", R"({"request_id":"e2e-start"})");
    const auto sj = nlohmann::json::parse(HttpBody(start));
    if (start.find("200 OK") == std::string::npos || sj.at("state") != "running") {
      std::cerr << "start failed: " << start << "\n";
      stop_sub.store(true);
      sub_thread.join();
      return EXIT_FAILURE;
    }

    // Mid-run GET /api/v1/daq/runs/current MUST return 200 OK with active RunManifest (no ended_at yet).
    const std::string mid_run = HttpGet(http_port, "/api/v1/daq/runs/current");
    const auto mid_run_json = nlohmann::json::parse(HttpBody(mid_run));
    if (mid_run.find("200 OK") == std::string::npos ||
        mid_run.find("application/json") == std::string::npos ||
        mid_run_json.at("schema_version") != 1 || mid_run_json.at("target") != "fx3/gen1" ||
        mid_run_json.at("run_id").get<std::string>().empty() ||
        !mid_run_json.contains("started_at") || mid_run_json.contains("ended_at") ||
        !mid_run_json.contains("provenance")) {
      std::cerr << "mid-run GET /api/v1/daq/runs/current failed: " << mid_run << "\n";
      stop_sub.store(true);
      sub_thread.join();
      return EXIT_FAILURE;
    }
  }

  // 5. Wait for complete replay of f2_cosmic_t0.dat, then drive HTTP stop.
  if (daemon.mock_adapter() == nullptr ||
      !daemon.mock_adapter()->WaitForReplayComplete(std::chrono::seconds(5))) {
    std::cerr << "MockFx3BoardAdapter did not finish replay within 5s\n";
    stop_sub.store(true);
    sub_thread.join();
    return EXIT_FAILURE;
  }

  const std::string stop_resp =
      HttpPostJson(http_port, "/api/v1/daq/commands/stop", R"({"request_id":"e2e-stop"})");
  const auto stop_json = nlohmann::json::parse(HttpBody(stop_resp));
  if (stop_resp.find("200 OK") == std::string::npos || stop_json.at("state") != "ready") {
    std::cerr << "stop failed: " << stop_resp << "\n";
    stop_sub.store(true);
    sub_thread.join();
    return EXIT_FAILURE;
  }

  // Post-stop GET /api/v1/daq/runs/current MUST return 200 OK with sealed segments + ended_at.
  const std::string post_run = HttpGet(http_port, "/api/v1/daq/runs/current");
  const auto post_run_json = nlohmann::json::parse(HttpBody(post_run));
  if (post_run.find("200 OK") == std::string::npos ||
      post_run.find("application/json") == std::string::npos ||
      !post_run_json.contains("ended_at") ||
      !post_run_json.at("segments").is_array() ||
      post_run_json.at("segments").size() < 2U) {
    std::cerr << "post-stop GET /api/v1/daq/runs/current failed: " << post_run << "\n";
    stop_sub.store(true);
    sub_thread.join();
    return EXIT_FAILURE;
  }

  // Allow ZMQ subscriber thread to collect trailing frames, then close subscriber.
  std::this_thread::sleep_for(std::chrono::milliseconds(80));
  stop_sub.store(true, std::memory_order_release);
  sub_thread.join();
  sub.Close();

  if (sub_header_error.load(std::memory_order_acquire) || sub_chunks.load() == 0 ||
      sub_bytes.load() == 0) {
    std::cerr << "ZmqStreamSubscriber verification failed (chunks=" << sub_chunks.load()
              << ", bytes=" << sub_bytes.load()
              << ", header_error=" << sub_header_error.load() << ")\n";
    return EXIT_FAILURE;
  }

  // 6. Verify OpenMetrics /metrics exposition.
  daemon.SyncTelemetryNow();
  const std::string metrics_resp = HttpGet(http_port, "/metrics");
  if (metrics_resp.find("200 OK") == std::string::npos ||
      metrics_resp.find("application/openmetrics-text; version=1.0.0; charset=utf-8") ==
          std::string::npos ||
      metrics_resp.find("muon_daq_valid_frames_total " + std::to_string(expected_frame_count)) ==
          std::string::npos ||
      metrics_resp.find("muon_daq_crc_errors_total 0") == std::string::npos ||
      metrics_resp.find("# EOF\n") == std::string::npos) {
    std::cerr << "OpenMetrics /metrics verification failed:\n" << metrics_resp << "\n";
    return EXIT_FAILURE;
  }

  // 7. Verify run_manifest.json conforms to run_manifest.schema.json with SHA-256 digests.
  const std::string manifest_path = daemon.last_manifest_path();
  const std::string run_dir = daemon.last_run_dir();
  if (manifest_path.empty() || !fs::exists(manifest_path)) {
    std::cerr << "run_manifest.json missing at " << manifest_path << "\n";
    return EXIT_FAILURE;
  }

  nlohmann::json manifest;
  {
    std::ifstream mf(manifest_path);
    manifest = nlohmann::json::parse(mf);
  }
  const std::regex sha256_re("^[0-9a-f]{64}$");
  if (manifest.at("schema_version") != 1 || manifest.at("target") != "fx3/gen1" ||
      manifest.at("storage_profile") != "emmc_only" || !manifest.contains("started_at") ||
      !manifest.contains("ended_at") || !manifest.contains("provenance") ||
      !manifest.contains("segments")) {
    std::cerr << "run_manifest.json missing required fields: " << manifest.dump(2) << "\n";
    return EXIT_FAILURE;
  }
  const auto& prov = manifest.at("provenance");
  if (prov.at("core_git_sha").get<std::string>().size() < 7U ||
      !std::regex_match(prov.at("conditions_content_sha256").get<std::string>(), sha256_re)) {
    std::cerr << "run_manifest.json provenance invalid: " << prov.dump(2) << "\n";
    return EXIT_FAILURE;
  }

  const auto& segs = manifest.at("segments");
  if (!segs.is_array() || segs.size() < 4U) {
    std::cerr << "expected >= 4 rotated MCAP segments in manifest, got " << segs.size() << "\n";
    return EXIT_FAILURE;
  }

  // 8. Replay every sealed MCAP segment and verify exact incremental SHA-256 parity, ordered
  //    segment_index, byte-exact /daq/raw_frames, sampled /daq/parse_diag, /daq/status_frames,
  //    and RX-time /daq/clock_corr.
  ReplayCollector combined;
  std::uint64_t total_manifest_raw_bytes = 0;
  for (std::size_t idx = 0; idx < segs.size(); ++idx) {
    const auto& seg = segs[idx];
    if (seg.at("segment_index").get<std::size_t>() != idx || seg.at("format_id") != "mcap.v1" ||
        !seg.at("cleanly_sealed").get<bool>() || seg.at("backup_committed").get<bool>() ||
        seg.at("stored_bytes").get<std::uint64_t>() == 0 ||
        !std::regex_match(seg.at("sha256").get<std::string>(), sha256_re)) {
      std::cerr << "invalid manifest segment entry " << idx << ": " << seg.dump() << "\n";
      return EXIT_FAILURE;
    }

    const std::string seg_path = (fs::path(run_dir) / seg.at("filename").get<std::string>()).string();
    const std::vector<std::byte> mcap_bytes = ReadFileBytes(seg_path);
    if (mcap_bytes.size() != seg.at("stored_bytes").get<std::uint64_t>()) {
      std::cerr << "segment file size mismatch for " << seg_path << "\n";
      return EXIT_FAILURE;
    }
    const std::string actual_file_sha256 = ComputeBytesSha256(mcap_bytes);
    if (actual_file_sha256 != seg.at("sha256").get<std::string>()) {
      std::cerr << "incremental SHA-256 mismatch for " << seg_path << ": manifest="
                << seg.at("sha256").get<std::string>() << " actual=" << actual_file_sha256 << "\n";
      return EXIT_FAILURE;
    }

    const RawSegmentSummary sum = McapRawSegmentReader::ReplayBytes(
        ByteSpan{mcap_bytes.data(), mcap_bytes.size()}, combined);
    if (!sum.is_mcap_container || !sum.cleanly_sealed || sum.truncated_tail ||
        sum.crc_errors != 0 || sum.attachment_records != 1U) {
      std::cerr << "MCAP replay failed for " << seg_path << " (sealed=" << sum.cleanly_sealed
                << ", truncated=" << sum.truncated_tail << ", crc_errors=" << sum.crc_errors
                << ", attachments=" << sum.attachment_records << ")\n";
      return EXIT_FAILURE;
    }
    total_manifest_raw_bytes += seg.at("raw_data_bytes").get<std::uint64_t>();
  }

  if (combined.attachments.size() != segs.size()) {
    std::cerr << "expected 1 trigger_threshold_config attachment per segment, got "
              << combined.attachments.size() << " for " << segs.size() << " segments\n";
    return EXIT_FAILURE;
  }
  for (const auto& att : combined.attachments) {
    const auto att_json = nlohmann::json::parse(att.payload);
    if (att.name != muon::daq::kMcapAttachmentTriggerThresholdConfig ||
        att.media_type != "application/json" || att_json.at("trigger_layers") != 2 ||
        att_json.at("firmware_convention") != "field_relative" ||
        !std::regex_match(att_json.at("trigger_threshold_config_sha256").get<std::string>(),
                          sha256_re)) {
      std::cerr << "invalid muon.trigger_threshold_config attachment: " << att.payload << "\n";
      return EXIT_FAILURE;
    }
  }

  if (combined.data_bytes != expected_clean_data ||
      total_manifest_raw_bytes != expected_clean_data.size()) {
    std::cerr << "MCAP /daq/raw_frames byte mismatch: replayed=" << combined.data_bytes.size()
              << " manifest_raw=" << total_manifest_raw_bytes
              << " expected=" << expected_clean_data.size() << "\n";
    return EXIT_FAILURE;
  }

  // Clean stream emits /daq/parse_diag on frame 1 + every 128 frames (strictly < total frames).
  if (combined.diag_records.size() < 2U || combined.diag_records.size() >= expected_frame_count) {
    std::cerr << "MCAP /daq/parse_diag sampled count unexpected: got="
              << combined.diag_records.size() << " total_frames=" << expected_frame_count << "\n";
    return EXIT_FAILURE;
  }
  auto is_on_synth_rx_grid = [&](std::uint64_t ts_ns) {
    return ts_ns >= kSynthMonoStartNs &&
           ((ts_ns - kSynthMonoStartNs) % kSynthMonoStepNs) == 0U &&
           ts_ns < kSynthMonoStartNs + 1000ULL * kSynthMonoStepNs;
  };
  for (std::uint64_t log_ts : combined.data_log_times) {
    if (!is_on_synth_rx_grid(log_ts)) {
      std::cerr << "MCAP /daq/raw_frames logTime did not propagate RX host_mono_ns: " << log_ts
                << "\n";
      return EXIT_FAILURE;
    }
  }
  for (const auto& d : combined.diag_records) {
    if (!d.crc_ok || !d.sync_ok || d.error_flags != 0U || d.chip_frame_count == 0U ||
        !is_on_synth_rx_grid(d.observed_at_mono_ns)) {
      std::cerr << "invalid ParseDiagnosticsRecord in MCAP (frame_index=" << d.frame_index
                << ", error_flags=" << d.error_flags
                << ", observed_at_mono_ns=" << d.observed_at_mono_ns << ")\n";
      return EXIT_FAILURE;
    }
  }

  if (combined.status_frames.size() < expected_inband_status) {
    std::cerr << "MCAP /daq/status_frames too few: got=" << combined.status_frames.size()
              << " expected>=" << expected_inband_status << "\n";
    return EXIT_FAILURE;
  }

  if (combined.clock_records.size() < 2U ||
      combined.clock_records.back().source_ticks <= combined.clock_records.front().source_ticks) {
    std::cerr << "MCAP /daq/clock_corr verification failed (count="
              << combined.clock_records.size() << ")\n";
    return EXIT_FAILURE;
  }
  for (const auto& cc : combined.clock_records) {
    if (!is_on_synth_rx_grid(cc.mono_ns)) {
      std::cerr << "MCAP /daq/clock_corr mono_ns did not propagate RX host_mono_ns: " << cc.mono_ns
                << "\n";
      return EXIT_FAILURE;
    }
  }

  // 9. Drive HTTP disconnect, stop daemon, and verify SlabStore::active_slots() == 0.
  const std::string disc =
      HttpPostJson(http_port, "/api/v1/daq/commands/disconnect", R"({"request_id":"e2e-disc"})");
  const auto dj = nlohmann::json::parse(HttpBody(disc));
  if (disc.find("200 OK") == std::string::npos || dj.at("state") != "disconnected") {
    std::cerr << "disconnect failed: " << disc << "\n";
    return EXIT_FAILURE;
  }

  daemon.Stop();

  const auto slab_st = daemon.slab_stats();
  if (slab_st.active_slots != 0U || slab_st.total_acquires != slab_st.total_releases ||
      slab_st.total_acquires == 0U) {
    std::cerr << "SlabStore leak or zero usage detected: active=" << slab_st.active_slots
              << " acquires=" << slab_st.total_acquires
              << " releases=" << slab_st.total_releases << "\n";
    return EXIT_FAILURE;
  }

  // 10. Verify immediate /daq/parse_diag anomaly emission while clean frames stay sampled.
  if (!VerifyAnomalyImmediateParseDiag(raw_f2, expected_frame_count)) {
    return EXIT_FAILURE;
  }

  // 11. Verify dynamic `configure` CommandRequest.parameters (baseline <-> cosmic mode switching,
  //     per-channel threshold_file loading, inline thresholds, trigger_layers/threshold_count
  //     reconfiguration, recording_enabled toggle, and 400 Bad Request on invalid parameters).
  {
    const int dyn_port = PickFreeTcpPort();
    if (dyn_port <= 0) {
      std::cerr << "failed to pick TCP port for dynamic configure test\n";
      return EXIT_FAILURE;
    }
    const fs::path dyn_dir = fs::temp_directory_path() /
                             ("muon_daq_dyn_cfg_test_" + std::to_string(::getpid()));
    fs::remove_all(dyn_dir);
    fs::create_directories(dyn_dir);

    // Write a 3-ADM x 6-chip (2,304 ch) wire-domain CSV threshold file with unique marker at
    // (adm=1, chip=2, ch=37) -> wire=0x0C37 (abs=0x4C37).
    const fs::path th_csv = dyn_dir / "thresholds_4sigma.csv";
    {
      std::ofstream out(th_csv);
      out << "adm,chip,ch,wire_threshold\n";
      for (std::size_t adm = 0; adm < 3; ++adm) {
        for (std::size_t chip = 0; chip < 6; ++chip) {
          for (std::size_t ch = 0; ch < 128; ++ch) {
            std::uint32_t w = 0x0900U;
            if (adm == 1 && chip == 2 && ch == 37) {
              w = 0x0C37U;
            }
            out << adm << "," << chip << "," << ch << "," << w << "\n";
          }
        }
      }
    }

    DaqDaemonConfig dyn_cfg{};
    dyn_cfg.mode = DaqBoardMode::kMock;
    dyn_cfg.http.bind_host = "127.0.0.1";
    dyn_cfg.http.port = dyn_port;
    dyn_cfg.tap.endpoint =
        "ipc:///tmp/muon_daq_dyn_cfg_test_" + std::to_string(::getpid()) + ".ipc";
    dyn_cfg.output_dir = (dyn_dir / "runs").string();
    dyn_cfg.storage_profile = "emmc_only";
    dyn_cfg.mock.fixture_path = f2_path;
    dyn_cfg.mock.chunk_bytes = 8192U;
    dyn_cfg.mock.board.threshold_convention = ThresholdConvention::kFieldRelative;
    dyn_cfg.mock.board.acquisition_mode = Fx3AcquisitionMode::kBaseline;
    dyn_cfg.mock.board.chips_per_adm = 6U;
    dyn_cfg.mock.board.threshold_count = 2U;
    dyn_cfg.mock.board.trigger_layers = 2U;

    DaqDaemon dyn_daemon(dyn_cfg);
    if (!dyn_daemon.Start()) {
      std::cerr << "dyn_daemon.Start failed\n";
      return EXIT_FAILURE;
    }

    // Connect -> standby.
    const std::string c_resp = HttpPostJson(
        dyn_port, "/api/v1/daq/commands/connect", R"({"request_id":"dyn-conn"})");
    if (c_resp.find("200 OK") == std::string::npos) {
      std::cerr << "dyn connect failed: " << c_resp << "\n";
      return EXIT_FAILURE;
    }

    // Invalid configure parameters (unknown key + nonexistent threshold_file) -> 400 Bad Request,
    // state MUST stay standby!
    const std::string bad_resp = HttpPostJson(
        dyn_port,
        "/api/v1/daq/commands/configure",
        R"({"request_id":"dyn-bad","command":"config_req","parameters":{"unknown_knob":42}})");
    if (bad_resp.find("400 Bad Request") == std::string::npos ||
        bad_resp.find("application/problem+json") == std::string::npos ||
        dyn_daemon.state_snapshot().lifecycle != muon::daq::LifecycleState::kStandby) {
      std::cerr << "expected 400 Bad Request on unknown configure param: " << bad_resp << "\n";
      return EXIT_FAILURE;
    }

    // Configure #1: baseline (0x0F), recording_enabled=false, trigger_layers=1, threshold_count=3.
    dyn_daemon.mock_adapter()->ClearSentCommands();
    const nlohmann::json cfg1_body = {
        {"request_id", "dyn-cfg-1"},
        {"command", "config_req"},
        {"parameters",
         {
             {"work_mode", 0x0F},
             {"threshold_count", 3},
             {"trigger_layers", 1},
             {"recording_enabled", false},
         }},
    };
    const std::string cfg1_resp =
        HttpPostJson(dyn_port, "/api/v1/daq/commands/configure", cfg1_body.dump());
    if (cfg1_resp.find("200 OK") == std::string::npos ||
        dyn_daemon.state_snapshot().lifecycle != muon::daq::LifecycleState::kReady ||
        dyn_daemon.state_snapshot().storage_state != muon::daq::StorageState::kDisabled) {
      std::cerr << "dyn configure #1 failed: " << cfg1_resp << "\n";
      return EXIT_FAILURE;
    }

    // Verify encoded wire commands for configure #1: 0x05=0x03, 0x06=0x00 (baseline), 0x81=0x01.
    bool saw_th_cnt_3 = false;
    bool saw_mode_base = false;
    bool saw_trig_1 = false;
    for (const auto& cmd : dyn_daemon.mock_adapter()->sent_commands()) {
      if (cmd.size() == 4U && static_cast<std::uint8_t>(cmd[2]) == 0x05U &&
          static_cast<std::uint8_t>(cmd[3]) == 0x03U) {
        saw_th_cnt_3 = true;
      }
      if (cmd.size() == 4U && static_cast<std::uint8_t>(cmd[2]) == 0x06U &&
          static_cast<std::uint8_t>(cmd[3]) == 0x00U) {
        saw_mode_base = true;
      }
      if (cmd.size() == 4U && static_cast<std::uint8_t>(cmd[2]) == 0x81U &&
          static_cast<std::uint8_t>(cmd[3]) == 0x01U) {
        saw_trig_1 = true;
      }
    }
    if (!saw_th_cnt_3 || !saw_mode_base || !saw_trig_1) {
      std::cerr << "dyn configure #1 wire commands mismatch (th3=" << saw_th_cnt_3
                << ", base=" << saw_mode_base << ", trig1=" << saw_trig_1 << ")\n";
      return EXIT_FAILURE;
    }

    // Configure #2 (from ready): switch to cosmic (0x0B), load CSV threshold_file,
    // use short trigger names fired_strips=7 & trigger_layers=3, plus campaign provenance.
    dyn_daemon.mock_adapter()->ClearSentCommands();
    const std::string kExplicitTrigSha =
        "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    const nlohmann::json cfg2_body = {
        {"request_id", "dyn-cfg-2"},
        {"command", "config_req"},
        {"parameters",
         {
             {"work_mode", "cosmic"},
             {"fired_strips", 7},
             {"trigger_layers", 3},
             {"threshold_file", th_csv.string()},
             {"recording_enabled", true},
             {"conditions_snapshot_id", "cond-4sigma-test"},
             {"campaign_id", "camp-e2e-2026"},
             {"run_type", "cosmic"},
             {"trigger_threshold_config_sha256", kExplicitTrigSha},
             {"threshold_epoch_id", 7},
         }},
    };
    const std::string cfg2_resp =
        HttpPostJson(dyn_port, "/api/v1/daq/commands/configure", cfg2_body.dump());
    if (cfg2_resp.find("200 OK") == std::string::npos ||
        dyn_daemon.state_snapshot().lifecycle != muon::daq::LifecycleState::kReady ||
        dyn_daemon.state_snapshot().storage_state != muon::daq::StorageState::kReady) {
      std::cerr << "dyn configure #2 failed: " << cfg2_resp << "\n";
      return EXIT_FAILURE;
    }

    // Verify wire command for ADM 1 (bit 0x02), chip 2, channel 37 carries 0x000C37!
    bool saw_marker_th = false;
    bool saw_mode_cosmic = false;
    bool saw_trig_3 = false;
    for (const auto& cmd : dyn_daemon.mock_adapter()->sent_commands()) {
      if (cmd.size() == 516U && static_cast<std::uint8_t>(cmd[1]) == 0x02U &&
          static_cast<std::uint8_t>(cmd[2]) == 0x04U &&
          static_cast<std::uint8_t>(cmd[3]) == 2U) {
        const std::size_t off = 4U + (37U * 4U);
        const std::uint8_t ch_id = static_cast<std::uint8_t>(cmd[off]);
        const std::uint32_t wire_val =
            (static_cast<std::uint32_t>(static_cast<std::uint8_t>(cmd[off + 1U])) << 16U) |
            (static_cast<std::uint32_t>(static_cast<std::uint8_t>(cmd[off + 2U])) << 8U) |
            static_cast<std::uint32_t>(static_cast<std::uint8_t>(cmd[off + 3U]));
        if (ch_id == 37U && wire_val == 0x000C37U) {
          saw_marker_th = true;
        }
      }
      if (cmd.size() == 4U && static_cast<std::uint8_t>(cmd[2]) == 0x06U &&
          static_cast<std::uint8_t>(cmd[3]) == 0x01U) {
        saw_mode_cosmic = true;
      }
      if (cmd.size() == 4U && static_cast<std::uint8_t>(cmd[2]) == 0x81U &&
          static_cast<std::uint8_t>(cmd[3]) == 0x03U) {
        saw_trig_3 = true;
      }
    }
    if (!saw_marker_th || !saw_mode_cosmic || !saw_trig_3) {
      std::cerr << "dyn configure #2 wire commands mismatch (marker=" << saw_marker_th
                << ", cosmic=" << saw_mode_cosmic << ", trig3=" << saw_trig_3 << ")\n";
      return EXIT_FAILURE;
    }

    // Start + Stop and verify run_manifest.json records resolved conditions & threshold_file SHA.
    const std::string s_resp =
        HttpPostJson(dyn_port, "/api/v1/daq/commands/start", R"({"request_id":"dyn-start"})");
    if (s_resp.find("200 OK") == std::string::npos) {
      std::cerr << "dyn start failed: " << s_resp << "\n";
      return EXIT_FAILURE;
    }
    (void)dyn_daemon.mock_adapter()->WaitForReplayComplete(std::chrono::milliseconds(5000));
    const std::string st_resp =
        HttpPostJson(dyn_port, "/api/v1/daq/commands/stop", R"({"request_id":"dyn-stop"})");
    if (st_resp.find("200 OK") == std::string::npos) {
      std::cerr << "dyn stop failed: " << st_resp << "\n";
      return EXIT_FAILURE;
    }
    const std::string cur_run = HttpGet(dyn_port, "/api/v1/daq/runs/current");
    const auto rm = nlohmann::json::parse(HttpBody(cur_run));
    const auto& rc = rm.at("provenance").at("resolved_conditions");
    if (rm.at("provenance").at("conditions_snapshot_id") != "cond-4sigma-test" ||
        rm.at("provenance").at("campaign_id") != "camp-e2e-2026" ||
        rm.at("provenance").at("run_type") != "cosmic" ||
        rm.at("provenance").at("trigger_threshold_config_sha256") != kExplicitTrigSha ||
        rm.at("provenance").at("threshold_epoch_id") != 7 ||
        rc.at("threshold_epoch_id") != 7 ||
        rc.at("acquisition_mode") != "cosmic" || rc.at("fired_strips") != 7 ||
        rc.at("threshold_count") != 7 || rc.at("trigger_layers") != 3 ||
        rc.at("campaign_id") != "camp-e2e-2026" || rc.at("run_type") != "cosmic" ||
        !rc.at("per_channel_thresholds_loaded").get<bool>() ||
        rc.at("threshold_content_sha256").get<std::string>().size() != 64U) {
      std::cerr << "dyn run_manifest resolved_conditions invalid: " << rm.dump(2) << "\n";
      return EXIT_FAILURE;
    }

    // Verify self-describing MCAP muon.trigger_threshold_config attachment carries exact
    // fired_strips, trigger_layers, provenance, and per-chip Th_data marker (adm=1, chip=2, ch=37).
    const auto dyn_segs = dyn_daemon.last_segment_paths();
    if (dyn_segs.empty()) {
      std::cerr << "dyn run produced no MCAP segments\n";
      return EXIT_FAILURE;
    }
    ReplayCollector dyn_col;
    const RawSegmentSummary dyn_sum = McapRawSegmentReader::ReplayFile(dyn_segs[0], dyn_col);
    if (!dyn_sum.cleanly_sealed || dyn_col.attachments.size() != 1U) {
      std::cerr << "dyn MCAP attachment missing (count=" << dyn_col.attachments.size() << ")\n";
      return EXIT_FAILURE;
    }
    const auto att_doc = nlohmann::json::parse(dyn_col.attachments[0].payload);
    if (dyn_col.attachments[0].name != muon::daq::kMcapAttachmentTriggerThresholdConfig ||
        att_doc.at("fired_strips") != 7 || att_doc.at("trigger_layers") != 3 ||
        att_doc.at("firmware_convention") != "field_relative" ||
        att_doc.at("campaign_id") != "camp-e2e-2026" || att_doc.at("run_type") != "cosmic" ||
        att_doc.at("trigger_threshold_config_sha256") != kExplicitTrigSha ||
        att_doc.at("threshold_epoch_id") != 7 ||
        !att_doc.at("th_data").is_array() || att_doc.at("th_data").size() != 18U) {
      std::cerr << "dyn MCAP trigger_threshold_config attachment invalid: "
                << dyn_col.attachments[0].payload << "\n";
      return EXIT_FAILURE;
    }
    // Check marker chip slot adm=1, chip=2 (index 8), channel 37 == wire 0x0C37.
    const auto& chip8 = att_doc.at("th_data").at(8);
    if (chip8.at("adm") != 1 || chip8.at("chip") != 2 ||
        chip8.at("wire_values").at(37) != 0x0C37U) {
      std::cerr << "dyn MCAP attachment Th_data marker mismatch: " << chip8.dump() << "\n";
      return EXIT_FAILURE;
    }

    // 12. Verify optional monotonic Control Lease (423 Locked enforcement, renew, release, expiry).
    {
      const auto init_lease = nlohmann::json::parse(HttpBody(HttpGet(dyn_port, "/api/v1/daq/lease")));
      if (init_lease.at("active").get<bool>()) {
        std::cerr << "expected inactive lease initially: " << init_lease.dump() << "\n";
        return EXIT_FAILURE;
      }

      const std::string acq_resp = HttpPostJson(
          dyn_port,
          "/api/v1/daq/lease",
          R"({"action":"acquire","owner":"muon-instrumentd","ttl_seconds":60})");
      const auto acq_json = nlohmann::json::parse(HttpBody(acq_resp));
      if (acq_resp.find("200 OK") == std::string::npos || !acq_json.at("active").get<bool>() ||
          acq_json.at("owner") != "muon-instrumentd" ||
          acq_json.at("lease_id").get<std::string>().empty() ||
          acq_json.at("remaining_seconds").get<std::uint64_t>() == 0U) {
        std::cerr << "lease acquire failed: " << acq_resp << "\n";
        return EXIT_FAILURE;
      }
      const std::string lease_id = acq_json.at("lease_id").get<std::string>();

      // Competing acquire must fail with RFC 9457 423 Locked.
      const std::string steal_resp = HttpPostJson(
          dyn_port,
          "/api/v1/daq/lease",
          R"({"action":"acquire","owner":"rogue-client","ttl_seconds":60})");
      const auto steal_json = nlohmann::json::parse(HttpBody(steal_resp));
      if (steal_resp.find("423 Locked") == std::string::npos ||
          steal_resp.find("application/problem+json") == std::string::npos ||
          steal_json.at("error_code") != "CONTROL_LEASE_LOCKED" ||
          steal_json.at("detail").get<std::string>().find("muon-instrumentd") ==
              std::string::npos) {
        std::cerr << "expected 423 Locked on competing lease acquire: " << steal_resp << "\n";
        return EXIT_FAILURE;
      }

      // Mutating command without lease header/body must fail with RFC 9457 423 Locked.
      const std::string locked_cmd =
          HttpPostJson(dyn_port, "/api/v1/daq/commands/reset", R"({"request_id":"lease-no-hdr"})");
      const auto locked_json = nlohmann::json::parse(HttpBody(locked_cmd));
      if (locked_cmd.find("423 Locked") == std::string::npos ||
          locked_json.at("error_code") != "CONTROL_LEASE_LOCKED" ||
          locked_json.at("detail").get<std::string>().find("muon-instrumentd") ==
              std::string::npos) {
        std::cerr << "expected 423 Locked on command without lease_id: " << locked_cmd << "\n";
        return EXIT_FAILURE;
      }

      // Mutating command WITH matching X-Muon-Lease-Id header must succeed (ready -> standby).
      const std::string ok_cmd = HttpPostJson(
          dyn_port,
          "/api/v1/daq/commands/reset",
          R"({"request_id":"lease-ok-hdr"})",
          "X-Muon-Lease-Id: " + lease_id + "\r\n");
      if (ok_cmd.find("200 OK") == std::string::npos ||
          nlohmann::json::parse(HttpBody(ok_cmd)).at("state") != "standby") {
        std::cerr << "command with matching X-Muon-Lease-Id failed: " << ok_cmd << "\n";
        return EXIT_FAILURE;
      }

      // Renew & release lease.
      const std::string ren_resp = HttpPostJson(
          dyn_port,
          "/api/v1/daq/lease",
          nlohmann::json{{"action", "renew"}, {"lease_id", lease_id}, {"ttl_seconds", 30}}.dump());
      if (ren_resp.find("200 OK") == std::string::npos ||
          !nlohmann::json::parse(HttpBody(ren_resp)).at("active").get<bool>()) {
        std::cerr << "lease renew failed: " << ren_resp << "\n";
        return EXIT_FAILURE;
      }

      const std::string rel_resp = HttpPostJson(
          dyn_port,
          "/api/v1/daq/lease",
          nlohmann::json{{"action", "release"}, {"lease_id", lease_id}}.dump());
      if (rel_resp.find("200 OK") == std::string::npos ||
          nlohmann::json::parse(HttpBody(rel_resp)).at("active").get<bool>()) {
        std::cerr << "lease release failed: " << rel_resp << "\n";
        return EXIT_FAILURE;
      }

      // Verify monotonic TTL expiry automatically unlocks commands.
      const std::string exp_acq = HttpPostJson(
          dyn_port,
          "/api/v1/daq/lease",
          R"({"action":"acquire","owner":"short-ttl-owner","ttl_seconds":0.2})");
      if (exp_acq.find("200 OK") == std::string::npos) {
        std::cerr << "short-TTL lease acquire failed: " << exp_acq << "\n";
        return EXIT_FAILURE;
      }
      const std::string still_locked = HttpPostJson(
          dyn_port, "/api/v1/daq/commands/disconnect", R"({"request_id":"lease-pre-exp"})");
      if (still_locked.find("423 Locked") == std::string::npos) {
        std::cerr << "expected 423 Locked before short-TTL expiry: " << still_locked << "\n";
        return EXIT_FAILURE;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(300));
      const auto post_exp_lease =
          nlohmann::json::parse(HttpBody(HttpGet(dyn_port, "/api/v1/daq/lease")));
      if (post_exp_lease.at("active").get<bool>()) {
        std::cerr << "expected lease to expire after 300ms: " << post_exp_lease.dump() << "\n";
        return EXIT_FAILURE;
      }
      const std::string unlocked_disc = HttpPostJson(
          dyn_port, "/api/v1/daq/commands/disconnect", R"({"request_id":"lease-post-exp"})");
      if (unlocked_disc.find("200 OK") == std::string::npos) {
        std::cerr << "expected command to succeed after lease expiry: " << unlocked_disc << "\n";
        return EXIT_FAILURE;
      }
    }

    dyn_daemon.Stop();
    fs::remove_all(dyn_dir);
  }

  std::cout << "daq_daemon_e2e_test ok (frames=" << expected_frame_count
            << ", segments=" << segs.size()
            << ", diag_records=" << combined.diag_records.size()
            << ", zmq_chunks=" << sub_chunks.load()
            << ", status_records=" << combined.status_frames.size()
            << ", clock_records=" << combined.clock_records.size()
            << ", slab_active=" << slab_st.active_slots << ")\n";
  return EXIT_SUCCESS;
}
