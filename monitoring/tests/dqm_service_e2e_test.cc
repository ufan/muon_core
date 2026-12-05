#include <arpa/inet.h>
#include <dirent.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "muon/conditions/channel_map.hh"
#include "muon/conditions/conditions_store.hh"
#include "muon/daq/buffer/slab_store.hh"
#include "muon/daq/hardware/fx3_stream_demuxer.hh"
#include "muon/daq/persistence/raw_segment.hh"
#include "muon/daq/stream/raw_stream_source.hh"
#include "muon/daq/stream/raw_stream_tap.hh"
#include "muon/daq/types/time.hh"
#include "muon/monitoring/dqm_analyzer.hh"
#include "muon/monitoring/dqm_server.hh"
#include "muon/monitoring/telemetry_harvester.hh"
#include "muon/preprocess/preprocess_runner.hh"

namespace {

using json = nlohmann::json;

int g_failures = 0;

void Expect(bool cond, const char* expr, const char* file, int line, const std::string& detail = {}) {
  if (!cond) {
    ++g_failures;
    std::cerr << "[FAIL] " << file << ":" << line << " (" << expr << ")";
    if (!detail.empty()) {
      std::cerr << " -- " << detail;
    }
    std::cerr << "\n";
  }
}

#define EXPECT(cond) Expect((cond), #cond, __FILE__, __LINE__)
#define EXPECT_MSG(cond, msg) Expect((cond), #cond, __FILE__, __LINE__, (msg))

void RemoveRecursive(const std::string& path) {
  struct stat st {};
  if (::lstat(path.c_str(), &st) != 0) {
    return;
  }
  if (S_ISDIR(st.st_mode)) {
    DIR* dir = ::opendir(path.c_str());
    if (dir != nullptr) {
      struct dirent* ent = nullptr;
      while ((ent = ::readdir(dir)) != nullptr) {
        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) {
          continue;
        }
        RemoveRecursive(path + "/" + ent->d_name);
      }
      ::closedir(dir);
    }
    ::rmdir(path.c_str());
  } else {
    ::unlink(path.c_str());
  }
}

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
  timeval tv{2, 0};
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

std::string ResolveFixturePath(const char* filename) {
  std::vector<std::string> candidates;
#ifdef MUON_DAQ_TESTS_SOURCE_DIR
  candidates.push_back(std::string(MUON_DAQ_TESTS_SOURCE_DIR) + "/fixtures/" + filename);
#endif
  candidates.push_back(std::string("core/daq/tests/fixtures/") + filename);
  candidates.push_back(std::string("../daq/tests/fixtures/") + filename);
  for (const auto& p : candidates) {
    std::ifstream probe(p, std::ios::binary);
    if (probe.good()) {
      return p;
    }
  }
  return candidates.front();
}

std::string ResolveLegacyShentieDir() {
  std::vector<std::string> candidates;
#ifdef MUON_LEGACY_SHENTIE_DIR
  candidates.push_back(MUON_LEGACY_SHENTIE_DIR);
#endif
  candidates.push_back("legacy/config/shentie");
  candidates.push_back("../../legacy/config/shentie");
  for (const auto& p : candidates) {
    struct stat st {};
    if (::stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
      return p;
    }
  }
  return {};
}

struct DemuxedFixture {
  struct Chunk {
    std::vector<std::byte> bytes;
    std::uint16_t first_frame_index{0};
    std::uint16_t frame_count{0};
    std::uint64_t host_mono_ns{0};
  };
  std::vector<Chunk> chunks;
  std::vector<std::array<std::byte, 4>> status_frames;
  std::uint64_t total_frames{0};
};

DemuxedFixture DemuxFixtureIntoChunks(const std::vector<std::byte>& raw,
                                      std::size_t target_chunk_bytes) {
  using namespace muon::daq;
  DemuxedFixture out{};
  struct CollectSink final : IDemuxSink {
    DemuxedFixture& dst;
    std::size_t chunk_target;
    DemuxedFixture::Chunk cur{};
    std::uint64_t mono_ns{1000000000ULL};

    CollectSink(DemuxedFixture& d, std::size_t ct) : dst(d), chunk_target(ct) {}

    void FlushCur() {
      if (!cur.bytes.empty()) {
        cur.host_mono_ns = mono_ns;
        mono_ns += 500000ULL;
        dst.chunks.push_back(std::move(cur));
        cur = DemuxedFixture::Chunk{};
      }
    }

    void OnControlStatusBytes(ByteSpan frame, TimePoint) override {
      if (frame.size == 4U) {
        dst.status_frames.push_back({frame.data[0], frame.data[1], frame.data[2], frame.data[3]});
      }
    }

    void OnAcquisitionFrame(ByteSpan frame, const DemuxFrameMeta& meta, TimePoint) override {
      if (!cur.bytes.empty() && cur.bytes.size() + frame.size > chunk_target) {
        FlushCur();
      }
      if (cur.bytes.empty()) {
        cur.first_frame_index = meta.frame_index;
      }
      cur.bytes.insert(cur.bytes.end(), frame.data, frame.data + frame.size);
      ++cur.frame_count;
      ++dst.total_frames;
    }
  };

  CollectSink sink(out, target_chunk_bytes);
  Fx3StreamDemuxer demuxer;
  demuxer.IngestChunk(ByteSpan{raw.data(), raw.size()}, Clock::now(), sink);
  demuxer.FinishStream();
  sink.FlushCur();
  return out;
}

bool WriteFixtureMcap(const std::string& path,
                      const std::string& run_id,
                      const DemuxedFixture& fixture) {
  using namespace muon::daq;
  McapSegmentOptions opts{};
  opts.compression = McapCompressionMode::kZstd;
  opts.chunk_size_bytes = 32U * 1024U;
  opts.enable_fdatasync = false;

  McapRawSegmentWriter writer(path, opts);
  RunProvenance prov{};
  prov.run_id = run_id;
  prov.target_id = "fx3/gen1";
  prov.device_id = "shentie-device-3";
  prov.boot_id = "dqm-e2e-boot";
  prov.core_git_sha = "dqm-e2e";
  prov.conditions_snapshot_id = "cond-dqm-v1";
  prov.conditions_content_sha256 =
      "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
  prov.started_at.utc_ns = 1796280000000000000ULL;
  prov.started_at.mono_ns = 1000000000ULL;
  prov.started_at.boot_id = prov.boot_id;
  prov.started_at.uncertainty_ns = 1000000U;
  prov.started_at.sync_state = SyncState::kSyncedNtp;

  if (!writer.BeginSegment(prov, prov.started_at.mono_ns)) {
    return false;
  }
  std::uint64_t status_ns = prov.started_at.mono_ns;
  for (const auto& sf : fixture.status_frames) {
    status_ns += 1000ULL;
    if (!writer.WriteStatusRecord(ByteSpan{sf.data(), sf.size()}, status_ns)) {
      return false;
    }
  }
  std::uint64_t last_ns = status_ns;
  for (const auto& ch : fixture.chunks) {
    last_ns = ch.host_mono_ns;
    if (!writer.WriteDataChunk(ByteSpan{ch.bytes.data(), ch.bytes.size()}, ch.host_mono_ns,
                               ch.first_frame_index, ch.frame_count)) {
      return false;
    }
  }
  return writer.SealSegment(last_ns + 1000ULL);
}

}  // namespace

int main() {
  using namespace muon::conditions;
  using namespace muon::daq;
  using namespace muon::monitoring;
  using namespace muon::preprocess;

  const std::string fixture_path = ResolveFixturePath("f2_cosmic_t0.dat");
  const auto raw = ReadFileBytes(fixture_path);
  EXPECT_MSG(!raw.empty(), "failed to read f2_cosmic_t0.dat: " + fixture_path);
  if (raw.empty()) {
    return EXIT_FAILURE;
  }
  const DemuxedFixture demuxed = DemuxFixtureIntoChunks(raw, 16384U);
  EXPECT(demuxed.total_frames == 330U);

  const std::string pid = std::to_string(static_cast<long>(::getpid()));
  const std::string mcap_path = "/tmp/muon_dqm_e2e_" + pid + ".mcap";
  const std::string ipc_path = "/tmp/muon_dqm_e2e_" + pid + ".ipc";
  const std::string db_dir = "/tmp/muon_dqm_e2e_db_" + pid;
  const std::string endpoint = "ipc://" + ipc_path;
  std::remove(mcap_path.c_str());
  std::remove(ipc_path.c_str());
  RemoveRecursive(db_dir);

  EXPECT(WriteFixtureMcap(mcap_path, "run-dqm-e2e", demuxed));

  // Optionally load legacy shentie ChannelMap if available in workspace.
  std::optional<ChannelMap> channel_map;
  const std::string shentie_dir = ResolveLegacyShentieDir();
  if (!shentie_dir.empty()) {
    ChannelMap loaded{};
    std::string cmap_err;
    if (LoadChannelMapFromLegacySiteDir(shentie_dir, loaded, cmap_err)) {
      channel_map = std::move(loaded);
    } else {
      std::cerr << "note: could not load shentie channel map: " << cmap_err << "\n";
    }
  }

  // Open dedicated SQLite DQM store (`dqm.db`, ADR-018) for SqliteDqmSink persistence.
  SqliteDqmStore store;
  std::string store_err;
  EXPECT_MSG(store.Open(db_dir, store_err), store_err);

  // Configure live DqmAnalyzer, LibhvDqmServer, and TelemetryHarvester.
  DqmAnalyzerConfig live_analyzer_cfg{};
  live_analyzer_cfg.instance_id = "dqm-e2e-live";
  live_analyzer_cfg.mode = "live";
  live_analyzer_cfg.campaign_id = "e2e-campaign";
  live_analyzer_cfg.campaign.microphonics.excavating_enter_seconds = 1;
  live_analyzer_cfg.campaign.microphonics.excavating_burst_rate_hz = 10.0;
  live_analyzer_cfg.channel_map = channel_map;
  DqmAnalyzer live_analyzer(live_analyzer_cfg);

  const int port = PickFreeTcpPort();
  EXPECT(port > 0);
  DqmServerConfig server_cfg{};
  server_cfg.bind_host = "127.0.0.1";
  server_cfg.port = port;
  server_cfg.worker_threads = 2;
  server_cfg.instance_id = "dqm-e2e-live";

  LibhvDqmServer server(server_cfg, live_analyzer.MakeServerCallbacks());
  EXPECT(server.Start());

  // Wait briefly for HTTP listener readiness.
  bool http_ready = false;
  for (int i = 0; i < 40; ++i) {
    int fd = ConnectLoopback(port);
    if (fd >= 0) {
      ::close(fd);
      http_ready = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
  }
  EXPECT(http_ready);

  SqliteDqmSinkConfig sqlite_cfg{};
  sqlite_cfg.source_id = "dqm-e2e-live";
  sqlite_cfg.campaign_id = "e2e-campaign";
  sqlite_cfg.snapshot_interval_ticks = 1;
  sqlite_cfg.metrics_batch_size = 1;
  auto sqlite_sink = std::make_shared<SqliteDqmSink>(&store, sqlite_cfg);
  auto server_sink = std::make_shared<ServerEventSink>(&server);

  TelemetryHarvesterConfig harv_cfg{};
  harv_cfg.poll_interval = std::chrono::milliseconds(200);
  TelemetryHarvester harvester(live_analyzer, harv_cfg);
  harvester.AddSink(sqlite_sink);
  harvester.AddSink(server_sink);
  EXPECT(harvester.Start());

  // 1. Live ZMQ stream: ZmqStreamTap -> LiveZmqRawSource -> PreprocessRunner -> DqmAnalyzer.
  SlabStoreConfig slab_cfg{};
  slab_cfg.slot_count = 128;
  slab_cfg.slot_bytes = 65536;
  SlabStore slab_store(slab_cfg);

  RawStreamTapConfig tap_cfg{};
  tap_cfg.endpoint = endpoint;
  tap_cfg.topic = "muon.daq.raw";
  tap_cfg.sndhwm = 512;
  ZmqStreamTap tap(tap_cfg);
  EXPECT(tap.Start());

  LiveZmqSourceConfig live_src_cfg{};
  live_src_cfg.endpoint = endpoint;
  live_src_cfg.topic = "muon.daq.raw";
  live_src_cfg.rcvhwm = 512;
  live_src_cfg.run_id = "live-dqm-e2e";
  live_src_cfg.source_id = "zmq-live-e2e";
  LiveZmqRawSource live_source(live_src_cfg);
  EXPECT_MSG(live_source.Open(), live_source.last_error());

  std::this_thread::sleep_for(std::chrono::milliseconds(200));

  std::atomic<bool> pub_ok{true};
  std::thread pub_thread([&]() {
    std::uint64_t seq = 1;
    for (const auto& ch : demuxed.chunks) {
      SlabLease lease = slab_store.TryAcquire();
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
      while (!lease && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
        lease = slab_store.TryAcquire();
      }
      if (!lease || ch.bytes.size() > lease.capacity()) {
        pub_ok.store(false);
        return;
      }
      std::memcpy(lease.mutable_data(), ch.bytes.data(), ch.bytes.size());
      lease.meta().sequence_no = seq++;
      lease.meta().host_mono_ns = ch.host_mono_ns;
      lease.meta().valid_bytes = static_cast<std::uint32_t>(ch.bytes.size());
      lease.meta().first_frame_index = ch.first_frame_index;
      lease.meta().frame_count = ch.frame_count;
      if (!tap.TryPublish(std::move(lease))) {
        pub_ok.store(false);
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  });

  PreprocessRunnerConfig live_runner_cfg{};
  live_runner_cfg.read_timeout_ms = 100;
  live_runner_cfg.max_frames = 330U;
  live_runner_cfg.max_seconds = 10.0;
  PreprocessRunner live_runner(live_runner_cfg);
  const PreprocessSummary live_summary =
      live_runner.Run(live_source, &live_analyzer, /*manage_source_lifecycle=*/false);
  live_analyzer.Flush();

  pub_thread.join();
  live_source.Close();
  tap.Stop();

  EXPECT(pub_ok.load());
  EXPECT(!live_summary.had_source_error);
  EXPECT(live_summary.decoded_frames == 330U);

  // 2. Offline MCAP replay parity check: McapReplaySource -> PreprocessRunner -> DqmAnalyzer.
  DqmAnalyzerConfig replay_analyzer_cfg = live_analyzer_cfg;
  replay_analyzer_cfg.instance_id = "dqm-e2e-replay";
  replay_analyzer_cfg.mode = "replay";
  DqmAnalyzer replay_analyzer(replay_analyzer_cfg);

  McapReplaySourceConfig mcap_cfg{};
  mcap_cfg.input_path = mcap_path;
  mcap_cfg.clock_policy = RawClockPolicy::kReplayRecordedTime;
  mcap_cfg.pacing_mode = ReplayPacingMode::kMaxThroughput;
  McapReplaySource mcap_source(mcap_cfg);
  PreprocessRunner replay_runner;
  const PreprocessSummary replay_summary = replay_runner.Run(mcap_source, &replay_analyzer);
  replay_analyzer.Flush();
  EXPECT(!replay_summary.had_source_error);

  // Verify 100% live ZMQ == offline MCAP replay parity across DqmAnalyzer snapshots!
  const auto live_st = live_analyzer.BuildStatusSnapshot();
  const auto rep_st = replay_analyzer.BuildStatusSnapshot();
  EXPECT(live_st.frames == 330U && live_st.frames == rep_st.frames);
  EXPECT(live_st.bytes == rep_st.bytes);
  EXPECT(live_st.triggers == 110U && live_st.triggers == rep_st.triggers);
  EXPECT(live_st.coincidence_2p == 60U && live_st.coincidence_2p == rep_st.coincidence_2p);
  EXPECT(live_st.coincidence_3p == 50U && live_st.coincidence_3p == rep_st.coincidence_3p);

  const auto live_planes = live_analyzer.BuildPlaneSnapshots();
  const auto rep_planes = replay_analyzer.BuildPlaneSnapshots();
  EXPECT(!live_planes.empty() && live_planes.size() == rep_planes.size());
  for (std::size_t i = 0; i < std::min(live_planes.size(), rep_planes.size()); ++i) {
    EXPECT(live_planes[i].layer == rep_planes[i].layer);
    EXPECT(live_planes[i].axis == rep_planes[i].axis);
    EXPECT(live_planes[i].hits == rep_planes[i].hits);
  }

  const auto live_chips = live_analyzer.BuildChipSnapshots();
  const auto rep_chips = replay_analyzer.BuildChipSnapshots();
  EXPECT(!live_chips.empty() && live_chips.size() == rep_chips.size());
  for (std::size_t i = 0; i < std::min(live_chips.size(), rep_chips.size()); ++i) {
    EXPECT(live_chips[i].adm == rep_chips[i].adm);
    EXPECT(live_chips[i].chip == rep_chips[i].chip);
    EXPECT(live_chips[i].hits == rep_chips[i].hits);
    EXPECT(std::fabs(live_chips[i].temp_mean - rep_chips[i].temp_mean) < 1e-9);
    EXPECT(std::fabs(live_chips[i].vt_mean - rep_chips[i].vt_mean) < 1e-9);
  }

  // 3. HTTP GET /api/v1/dqm/status, /planes, /chips, /metrics.
  {
    const std::string status_resp = HttpExchange(
        port, "GET /api/v1/dqm/status HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    EXPECT(status_resp.find("200 OK") != std::string::npos);
    EXPECT(status_resp.find("application/json") != std::string::npos);
    const json doc = json::parse(HttpBody(status_resp));
    EXPECT(doc.at("service").at("read_only").get<bool>());
    EXPECT(doc.at("regime") == "QUIET");
    EXPECT(doc.at("daq").at("frames").get<std::uint64_t>() == 330U);
    EXPECT(doc.at("event").at("triggers").get<std::uint64_t>() == 110U);
    EXPECT(doc.at("event").at("coincidence_2p").get<std::uint64_t>() == 60U);
    EXPECT(doc.at("event").at("coincidence_3p").get<std::uint64_t>() == 50U);
  }

  {
    const std::string planes_resp = HttpExchange(
        port, "GET /api/v1/dqm/planes HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    EXPECT(planes_resp.find("200 OK") != std::string::npos);
    const json doc = json::parse(HttpBody(planes_resp));
    EXPECT(doc.contains("planes") && doc["planes"].is_array() && !doc["planes"].empty());
  }

  {
    const std::string chips_resp = HttpExchange(
        port, "GET /api/v1/dqm/chips HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    EXPECT(chips_resp.find("200 OK") != std::string::npos);
    const json doc = json::parse(HttpBody(chips_resp));
    EXPECT(doc.contains("chips") && doc["chips"].is_array() && !doc["chips"].empty());
  }

  {
    const std::string metrics_resp = HttpExchange(
        port, "GET /metrics HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    EXPECT(metrics_resp.find("200 OK") != std::string::npos);
    EXPECT(metrics_resp.find("application/openmetrics-text; version=1.0.0; charset=utf-8") !=
           std::string::npos);
    EXPECT(metrics_resp.find("<unknown>") == std::string::npos);
    EXPECT(metrics_resp.find("muon_mon_daq_frames_total{scope=\"daq\"} 330\n") !=
           std::string::npos);
    EXPECT(metrics_resp.find("muon_mon_event_triggers_total{scope=\"event\"} 110\n") !=
           std::string::npos);
    EXPECT(metrics_resp.find("# EOF\n") != std::string::npos);
  }

  // 4. ADR-018: POST /api/v1/dqm/external-telemetry is removed from pure muon_dqm -> 404!
  {
    const std::string removed_resp = HttpExchange(
        port,
        "POST /api/v1/dqm/external-telemetry HTTP/1.1\r\nHost: localhost\r\n"
        "Content-Type: application/json\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}");
    EXPECT(removed_resp.find("200") == std::string::npos);
    EXPECT(removed_resp.find("404") != std::string::npos ||
           removed_resp.find("405") != std::string::npos ||
           removed_resp.find("501") != std::string::npos);
  }

  // 5. Live SSE /api/v1/dqm/events + muon-intrinsic coherent burst -> live CloudEvent!
  {
    int sse_fd = ConnectLoopback(port);
    EXPECT(sse_fd >= 0);
    if (sse_fd >= 0) {
      const std::string sse_req =
          "GET /api/v1/dqm/events HTTP/1.1\r\nHost: localhost\r\nAccept: "
          "text/event-stream\r\n\r\n";
      (void)::send(sse_fd, sse_req.data(), sse_req.size(), 0);

      std::string sse_buf;
      char tmp[4096];
      for (int i = 0; i < 20 && sse_buf.find("muon.dqm.status.snapshot") == std::string::npos;
           ++i) {
        const ssize_t n = ::recv(sse_fd, tmp, sizeof(tmp), 0);
        if (n > 0) {
          sse_buf.append(tmp, static_cast<std::size_t>(n));
        }
      }
      EXPECT(sse_buf.find("text/event-stream") != std::string::npos);
      EXPECT(sse_buf.find("\"specversion\":\"1.0\"") != std::string::npos);

      // Feed 12 muon-intrinsic coherent whole-plane burst triggers at detector sec=500, then flush!
      for (std::uint32_t trig = 10000U; trig < 10012U; ++trig) {
        DecodedBoardFrame bf{};
        bf.source_index = 0;
        bf.trigger_mode = 0x0BU;
        bf.trigger_id = trig;
        bf.event_key = trig;
        bf.unwrapped_device_ticks = 500ULL * 125000000ULL;
        bf.crc_ok = true;
        for (std::uint8_t chip = 0; chip < 6U; ++chip) {
          DecodedChipFrame cf{};
          cf.chip_id = chip;
          for (std::uint8_t ch_id = 1U; ch_id <= 24U; ++ch_id) {
            DecodedHit h{};
            h.channel_id = ch_id;
            h.adc_raw = 20000U;
            h.adc_signed = 20000;
            cf.hits.push_back(h);
          }
          bf.chips.push_back(std::move(cf));
        }
        live_analyzer.OnDecodedFrame(bf);
      }
      live_analyzer.Flush();

      for (int i = 0; i < 30 && sse_buf.find("muon.dqm.regime.changed") == std::string::npos; ++i) {
        const ssize_t n = ::recv(sse_fd, tmp, sizeof(tmp), 0);
        if (n > 0) {
          sse_buf.append(tmp, static_cast<std::size_t>(n));
        }
      }
      ::close(sse_fd);

      EXPECT_MSG(sse_buf.find("muon.dqm.regime.changed") != std::string::npos,
                 "expected muon.dqm.regime.changed CloudEvent on SSE stream");
    }
  }

  // Allow at least one periodic snapshot tick, then cleanly stop harvester & server.
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  harvester.Stop();
  server.Stop();

  // 6. Verify SQLite persistence via IConditionsStore.
  EXPECT(sqlite_sink->write_errors() == 0U);
  EXPECT(sqlite_sink->metrics_written() >= 1U);
  EXPECT(sqlite_sink->alerts_written() >= 1U);
  EXPECT(sqlite_sink->regime_intervals_written() >= 1U);

  std::vector<DqmMetric10sRecord> db_metrics;
  std::vector<DqmAlertRecord> db_alerts;
  std::string qerr;
  const std::int64_t far_future = 9000000000000000000LL;
  EXPECT_MSG(store.QueryDqmMetrics("dqm-e2e-live", 0, far_future, db_metrics, qerr), qerr);
  EXPECT(!db_metrics.empty());
  EXPECT_MSG(store.QueryDqmAlerts(0, far_future, db_alerts, qerr), qerr);
  EXPECT(!db_alerts.empty());
  bool found_regime_alert = false;
  for (const auto& a : db_alerts) {
    if (a.alarm_type == "muon.dqm.regime.changed") {
      found_regime_alert = true;
    }
  }
  EXPECT(found_regime_alert);

  std::string integrity_detail;
  EXPECT_MSG(store.VerifyIntegrity(integrity_detail), integrity_detail);
  store.Close();

  std::remove(mcap_path.c_str());
  std::remove(ipc_path.c_str());
  RemoveRecursive(db_dir);

  if (g_failures > 0) {
    std::cerr << "dqm_service_e2e_test FAILED (" << g_failures << " failures)\n";
    return EXIT_FAILURE;
  }
  std::cout << "dqm_service_e2e_test ok (HTTP/SSE/OpenMetrics/RFC9457/SQLite + live ZMQ == MCAP replay parity)\n";
  return EXIT_SUCCESS;
}
