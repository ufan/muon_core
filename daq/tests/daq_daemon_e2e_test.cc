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

#include "muon/daq/core/daq_daemon.hh"
#include "muon/daq/hardware/fx3_stream_demuxer.hh"
#include "muon/daq/persistence/raw_segment.hh"
#include "muon/daq/stream/raw_stream_tap.hh"
#include "readerwritercircularbuffer.h"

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

std::string HttpPostJson(int port, const std::string& path, const std::string& json_body) {
  return HttpExchange(
      port,
      "POST " + path +
          " HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\nContent-Length: " +
          std::to_string(json_body.size()) + "\r\nConnection: close\r\n\r\n" + json_body);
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

bool VerifyPatchedReaderWriterQueue() {
  moodycamel::BlockingReaderWriterCircularBuffer<std::uint64_t> q(4);
  std::uint64_t out = 0;
  const auto t0 = std::chrono::steady_clock::now();
  const bool timed_out_got = q.wait_dequeue_timed(out, std::chrono::milliseconds(15));
  const auto elapsed_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
          .count();
  if (timed_out_got || elapsed_ms < 10) {
    std::cerr << "patched readerwriterqueue timed wait failed (got=" << timed_out_got
              << ", elapsed_ms=" << elapsed_ms << ")\n";
    return false;
  }
  if (!q.try_enqueue(0xDEADBEEFULL)) {
    return false;
  }
  if (!q.wait_dequeue_timed(out, std::chrono::milliseconds(50)) || out != 0xDEADBEEFULL) {
    return false;
  }
  return true;
}

struct ReplayCollector final : IRawSegmentSink {
  std::string header;
  std::vector<std::byte> data_bytes;
  std::vector<ParseDiagnosticsRecord> diag_records;
  std::vector<std::vector<std::byte>> status_frames;
  std::vector<ClockCorrelationRecord> clock_records;

  void OnSegmentHeader(std::string_view metadata) override { header = std::string(metadata); }

  void OnRawDataChunk(ByteSpan bytes,
                      std::uint64_t,
                      std::uint16_t,
                      std::uint16_t,
                      std::uint16_t) override {
    data_bytes.insert(data_bytes.end(), bytes.data, bytes.data + bytes.size);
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
};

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
  // 1. Verify patched moodycamel::BlockingReaderWriterCircularBuffer (CLOCK_MONOTONIC sem_clockwait).
  if (!VerifyPatchedReaderWriterQueue()) {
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
  DaqDaemonConfig cfg{};
  cfg.mode = DaqBoardMode::kMock;
  cfg.mock.fixture_path = f2_path;
  cfg.mock.chunk_bytes = 4096U;
  cfg.mock.chunk_interval_ms = 2U;
  cfg.mock.loop_fixture = false;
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
  // Rotate mid-fixture (~129 KiB -> 2 segments) to exercise multi-segment rotation + manifest.
  cfg.segment_max_raw_bytes = 64U * 1024U;
  cfg.flush_interval_ms = 1000U;
  cfg.clock_corr_interval_frames = 128U;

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
  if (!segs.is_array() || segs.size() < 2U) {
    std::cerr << "expected >= 2 rotated MCAP segments in manifest, got " << segs.size() << "\n";
    return EXIT_FAILURE;
  }

  // 8. Replay every sealed MCAP segment and verify byte-exact /daq/raw_frames,
  //    /daq/parse_diag, /daq/status_frames, and /daq/clock_corr.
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

    const RawSegmentSummary sum = McapRawSegmentReader::ReplayBytes(
        ByteSpan{mcap_bytes.data(), mcap_bytes.size()}, combined);
    if (!sum.is_mcap_container || !sum.cleanly_sealed || sum.truncated_tail ||
        sum.crc_errors != 0) {
      std::cerr << "MCAP replay failed for " << seg_path << " (sealed=" << sum.cleanly_sealed
                << ", truncated=" << sum.truncated_tail << ", crc_errors=" << sum.crc_errors
                << ")\n";
      return EXIT_FAILURE;
    }
    total_manifest_raw_bytes += seg.at("raw_data_bytes").get<std::uint64_t>();
  }

  if (combined.data_bytes != expected_clean_data ||
      total_manifest_raw_bytes != expected_clean_data.size()) {
    std::cerr << "MCAP /daq/raw_frames byte mismatch: replayed=" << combined.data_bytes.size()
              << " manifest_raw=" << total_manifest_raw_bytes
              << " expected=" << expected_clean_data.size() << "\n";
    return EXIT_FAILURE;
  }

  if (combined.diag_records.size() != expected_frame_count) {
    std::cerr << "MCAP /daq/parse_diag count mismatch: got=" << combined.diag_records.size()
              << " expected=" << expected_frame_count << "\n";
    return EXIT_FAILURE;
  }
  for (const auto& d : combined.diag_records) {
    if (!d.crc_ok || !d.sync_ok || d.error_flags != 0U || d.chip_frame_count == 0U) {
      std::cerr << "invalid ParseDiagnosticsRecord in MCAP (frame_index=" << d.frame_index
                << ", error_flags=" << d.error_flags << ")\n";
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

  std::cout << "daq_daemon_e2e_test ok (frames=" << expected_frame_count
            << ", segments=" << segs.size()
            << ", zmq_chunks=" << sub_chunks.load()
            << ", status_records=" << combined.status_frames.size()
            << ", clock_records=" << combined.clock_records.size()
            << ", slab_active=" << slab_st.active_slots << ")\n";
  return EXIT_SUCCESS;
}
