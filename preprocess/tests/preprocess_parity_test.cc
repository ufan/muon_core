#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "muon/daq/buffer/slab_store.hh"
#include "muon/daq/hardware/fx3_stream_demuxer.hh"
#include "muon/daq/persistence/raw_segment.hh"
#include "muon/daq/stream/raw_stream_source.hh"
#include "muon/daq/stream/raw_stream_tap.hh"
#include "muon/daq/types/time.hh"
#include "muon/preprocess/preprocess_runner.hh"

namespace {

using json = nlohmann::json;
using muon::daq::ByteSpan;
using muon::daq::Clock;
using muon::daq::DemuxFrameMeta;
using muon::daq::Fx3StreamDemuxer;
using muon::daq::IDemuxSink;
using muon::daq::LiveZmqRawSource;
using muon::daq::LiveZmqSourceConfig;
using muon::daq::McapCompressionMode;
using muon::daq::McapRawSegmentWriter;
using muon::daq::McapReplaySource;
using muon::daq::McapReplaySourceConfig;
using muon::daq::McapSegmentOptions;
using muon::daq::RawClockPolicy;
using muon::daq::RawStreamTapConfig;
using muon::daq::ReplayPacingMode;
using muon::daq::RunProvenance;
using muon::daq::SlabLease;
using muon::daq::SlabStore;
using muon::daq::SlabStoreConfig;
using muon::daq::SyncState;
using muon::daq::TimePoint;
using muon::daq::ZmqStreamTap;
using muon::preprocess::kChannelsPerChip;
using muon::preprocess::kMaxPreprocessAdms;
using muon::preprocess::kMaxPreprocessChipsPerAdm;
using muon::preprocess::PreprocessRunner;
using muon::preprocess::PreprocessRunnerConfig;
using muon::preprocess::PreprocessSummary;
using muon::preprocess::PreprocessSummaryToJson;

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
  McapSegmentOptions opts{};
  opts.compression = McapCompressionMode::kZstd;
  opts.chunk_size_bytes = 32U * 1024U;
  opts.enable_fdatasync = false;

  McapRawSegmentWriter writer(path, opts);
  RunProvenance prov{};
  prov.run_id = run_id;
  prov.target_id = "fx3/gen1";
  prov.device_id = "shentie-device-3";
  prov.boot_id = "parity-test-boot";
  prov.core_git_sha = "parity-test";
  prov.conditions_snapshot_id = "cond-parity-v1";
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

bool AssertSummariesParity(const std::string& label,
                           const PreprocessSummary& a,
                           const PreprocessSummary& b) {
  if (a.canonical_sha256.size() != 64U || a.canonical_sha256 != b.canonical_sha256) {
    std::cerr << label << ": canonical_sha256 mismatch: a=" << a.canonical_sha256
              << " b=" << b.canonical_sha256 << "\n";
    return false;
  }
  if (a.decoded_frames != b.decoded_frames || a.valid_frames != b.valid_frames ||
      a.invalid_frames != b.invalid_frames || a.total_chips != b.total_chips ||
      a.total_hits != b.total_hits || a.underflow_hits != b.underflow_hits ||
      a.crc_errors != b.crc_errors || a.sync_mismatches != b.sync_mismatches ||
      a.index_gaps != b.index_gaps || a.chip_errors != b.chip_errors ||
      a.channel_errors != b.channel_errors || a.timestamp_wraps != b.timestamp_wraps ||
      a.triggers != b.triggers || a.coincidence_0p != b.coincidence_0p ||
      a.coincidence_1p != b.coincidence_1p || a.coincidence_2p != b.coincidence_2p ||
      a.coincidence_3p != b.coincidence_3p ||
      a.complete_frame_triggers != b.complete_frame_triggers ||
      a.peak_trigger_rate_hz != b.peak_trigger_rate_hz || a.burst_count != b.burst_count ||
      a.adm_frame_counts != b.adm_frame_counts) {
    std::cerr << label << ": aggregate counters mismatch (frames " << a.decoded_frames << " vs "
              << b.decoded_frames << ", hits " << a.total_hits << " vs " << b.total_hits
              << ", triggers " << a.triggers << " vs " << b.triggers << ")\n";
    return false;
  }

  for (std::size_t adm = 0; adm < kMaxPreprocessAdms; ++adm) {
    for (std::size_t chip = 0; chip < kMaxPreprocessChipsPerAdm; ++chip) {
      const auto& ca = a.chip_stats[adm][chip];
      const auto& cb = b.chip_stats[adm][chip];
      if (ca.frames != cb.frames || ca.hits != cb.hits ||
          ca.underflow_hits != cb.underflow_hits || ca.error_frames != cb.error_frames ||
          ca.temp.count != cb.temp.count || ca.vt.count != cb.vt.count ||
          std::fabs(ca.temp.mean - cb.temp.mean) > 1e-12 ||
          std::fabs(ca.temp.stddev() - cb.temp.stddev()) > 1e-12 ||
          std::fabs(ca.vt.mean - cb.vt.mean) > 1e-12 ||
          std::fabs(ca.vt.stddev() - cb.vt.stddev()) > 1e-12 ||
          ca.channel_hit_counts != cb.channel_hit_counts) {
        std::cerr << label << ": chip_stats mismatch at adm=" << adm << " chip=" << chip << "\n";
        return false;
      }
    }
  }
  return true;
}

bool RunParityCase(const char* fixture_name,
                   const std::string& tag,
                   std::uint64_t expected_frames,
                   std::uint64_t expected_hits,
                   std::uint64_t expected_triggers,
                   std::uint64_t expected_2p,
                   std::uint64_t expected_3p) {
  const std::string fixture_path = ResolveFixturePath(fixture_name);
  const auto raw = ReadFileBytes(fixture_path);
  if (raw.empty()) {
    std::cerr << "failed to read fixture " << fixture_path << "\n";
    return false;
  }

  const DemuxedFixture demuxed = DemuxFixtureIntoChunks(raw, 16384U);
  if (demuxed.total_frames != expected_frames) {
    std::cerr << tag << ": expected " << expected_frames << " frames, demuxed "
              << demuxed.total_frames << "\n";
    return false;
  }

  const std::string pid = std::to_string(static_cast<long>(::getpid()));
  const std::string mcap_path = "/tmp/muon_preprocess_parity_" + pid + "_" + tag + ".mcap";
  const std::string ipc_path = "/tmp/muon_preprocess_parity_" + pid + "_" + tag + ".ipc";
  const std::string telemetry_path = "/tmp/muon_preprocess_parity_" + pid + "_" + tag + ".jsonl";
  const std::string endpoint = "ipc://" + ipc_path;
  std::remove(mcap_path.c_str());
  std::remove(ipc_path.c_str());
  std::remove(telemetry_path.c_str());

  if (!WriteFixtureMcap(mcap_path, "run-parity-" + tag, demuxed)) {
    std::cerr << tag << ": WriteFixtureMcap failed\n";
    return false;
  }

  // 1. Live ZMQ capture path (ZmqStreamTap -> LiveZmqRawSource -> PreprocessRunner).
  SlabStoreConfig slab_cfg{};
  slab_cfg.slot_count = 128;
  slab_cfg.slot_bytes = 65536;
  SlabStore store(slab_cfg);

  RawStreamTapConfig tap_cfg{};
  tap_cfg.endpoint = endpoint;
  tap_cfg.topic = "muon.daq.raw";
  tap_cfg.sndhwm = 512;
  ZmqStreamTap tap(tap_cfg);
  if (!tap.Start()) {
    std::cerr << tag << ": ZmqStreamTap::Start failed\n";
    std::remove(mcap_path.c_str());
    return false;
  }

  LiveZmqSourceConfig live_cfg{};
  live_cfg.endpoint = endpoint;
  live_cfg.topic = "muon.daq.raw";
  live_cfg.rcvhwm = 512;
  live_cfg.run_id = "live-parity-" + tag;
  live_cfg.source_id = "zmq-live-parity";
  LiveZmqRawSource live_source(live_cfg);
  if (!live_source.Open()) {
    std::cerr << tag << ": LiveZmqRawSource::Open failed: " << live_source.last_error() << "\n";
    tap.Stop();
    std::remove(mcap_path.c_str());
    std::remove(ipc_path.c_str());
    return false;
  }

  // Allow local ipc:// ZMQ SUB subscription handshake to settle before chunk 1.
  std::this_thread::sleep_for(std::chrono::milliseconds(200));

  std::atomic<bool> publish_ok{true};
  std::thread pub_thread([&]() {
    std::uint64_t seq = 1;
    for (const auto& ch : demuxed.chunks) {
      SlabLease lease = store.TryAcquire();
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
      while (!lease && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
        lease = store.TryAcquire();
      }
      if (!lease || ch.bytes.size() > lease.capacity()) {
        publish_ok.store(false);
        return;
      }
      std::memcpy(lease.mutable_data(), ch.bytes.data(), ch.bytes.size());
      lease.meta().sequence_no = seq++;
      lease.meta().host_mono_ns = ch.host_mono_ns + 7777777ULL;  // Intentionally shifted clock!
      lease.meta().valid_bytes = static_cast<std::uint32_t>(ch.bytes.size());
      lease.meta().first_frame_index = ch.first_frame_index;
      lease.meta().frame_count = ch.frame_count;
      if (!tap.TryPublish(std::move(lease))) {
        publish_ok.store(false);
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  });

  PreprocessRunnerConfig live_runner_cfg{};
  live_runner_cfg.read_timeout_ms = 100;
  live_runner_cfg.max_frames = expected_frames;
  live_runner_cfg.max_seconds = 10.0;
  live_runner_cfg.telemetry_jsonl_path = telemetry_path;
  live_runner_cfg.telemetry_interval_s = 1.0;

  PreprocessRunner live_runner(live_runner_cfg);
  const PreprocessSummary live_summary =
      live_runner.Run(live_source, nullptr, /*manage_source_lifecycle=*/false);

  pub_thread.join();
  live_source.Close();
  tap.Stop();

  // 2. Offline MCAP replay with kReplayRecordedTime.
  McapReplaySourceConfig mcap_rec_cfg{};
  mcap_rec_cfg.input_path = mcap_path;
  mcap_rec_cfg.clock_policy = RawClockPolicy::kReplayRecordedTime;
  mcap_rec_cfg.pacing_mode = ReplayPacingMode::kMaxThroughput;
  McapReplaySource mcap_rec_source(mcap_rec_cfg);
  PreprocessRunner mcap_rec_runner;
  const PreprocessSummary mcap_rec_summary = mcap_rec_runner.Run(mcap_rec_source);

  // 3. Offline MCAP replay with kReplayHostNow.
  McapReplaySourceConfig mcap_host_cfg{};
  mcap_host_cfg.input_path = mcap_path;
  mcap_host_cfg.clock_policy = RawClockPolicy::kReplayHostNow;
  mcap_host_cfg.pacing_mode = ReplayPacingMode::kMaxThroughput;
  McapReplaySource mcap_host_source(mcap_host_cfg);
  PreprocessRunner mcap_host_runner;
  const PreprocessSummary mcap_host_summary = mcap_host_runner.Run(mcap_host_source);

  // 4. Offline bare legacy .dat replay via McapReplaySource.
  McapReplaySourceConfig dat_cfg{};
  dat_cfg.input_path = fixture_path;
  dat_cfg.clock_policy = RawClockPolicy::kReplayHostNow;
  dat_cfg.pacing_mode = ReplayPacingMode::kMaxThroughput;
  McapReplaySource dat_source(dat_cfg);
  PreprocessRunner dat_runner;
  const PreprocessSummary dat_summary = dat_runner.Run(dat_source);

  // Check telemetry JSONL output and summary JSON formatting before cleaning up.
  bool json_ok = true;
  {
    std::ifstream tin(telemetry_path);
    std::string line;
    std::size_t lines = 0;
    while (std::getline(tin, line)) {
      if (line.empty()) {
        continue;
      }
      const json parsed = json::parse(line, nullptr, false);
      if (parsed.is_discarded() || !parsed.contains("decoded_frames") ||
          !parsed.contains("chip_telemetry")) {
        json_ok = false;
      }
      ++lines;
    }
    if (lines == 0U) {
      json_ok = false;
    }

    const json summary_doc =
        json::parse(PreprocessSummaryToJson(live_summary, false), nullptr, false);
    if (summary_doc.is_discarded() ||
        summary_doc.value("canonical_sha256", std::string{}) != live_summary.canonical_sha256 ||
        summary_doc.value("decoded_frames", std::uint64_t{0}) != expected_frames ||
        summary_doc.value("triggers", std::uint64_t{0}) != expected_triggers ||
        summary_doc.value("coincidence_2p", std::uint64_t{0}) != expected_2p ||
        summary_doc.value("coincidence_3p", std::uint64_t{0}) != expected_3p ||
        !summary_doc.contains("chip_telemetry") || !summary_doc.contains("decode_rate_khz")) {
      json_ok = false;
    }
  }

  std::remove(mcap_path.c_str());
  std::remove(ipc_path.c_str());
  std::remove(telemetry_path.c_str());

  if (!publish_ok.load()) {
    std::cerr << tag << ": ZMQ publisher thread encountered an error\n";
    return false;
  }
  if (store.stats().active_slots != 0U) {
    std::cerr << tag << ": SlabStore leak detected after ZmqStreamTap::Stop\n";
    return false;
  }
  if (!json_ok) {
    std::cerr << tag << ": summary JSON or telemetry JSONL verification failed\n";
    return false;
  }
  if (live_summary.had_source_error || mcap_rec_summary.had_source_error ||
      mcap_host_summary.had_source_error || dat_summary.had_source_error) {
    std::cerr << tag << ": unexpected source error (live='" << live_summary.last_error
              << "', mcap='" << mcap_rec_summary.last_error << "', dat='" << dat_summary.last_error
              << "')\n";
    return false;
  }
  if (live_summary.decoded_frames != expected_frames || live_summary.total_hits != expected_hits ||
      live_summary.triggers != expected_triggers || live_summary.coincidence_2p != expected_2p ||
      live_summary.coincidence_3p != expected_3p || live_summary.crc_errors != 0U ||
      live_summary.index_gaps != 0U) {
    std::cerr << tag << ": live summary mismatch (frames=" << live_summary.decoded_frames
              << ", hits=" << live_summary.total_hits << ", triggers=" << live_summary.triggers
              << ", 2p=" << live_summary.coincidence_2p << ", 3p=" << live_summary.coincidence_3p
              << ")\n";
    return false;
  }

  if (!AssertSummariesParity(tag + " live vs mcap_recorded", live_summary, mcap_rec_summary)) {
    return false;
  }
  if (!AssertSummariesParity(tag + " live vs mcap_host", live_summary, mcap_host_summary)) {
    return false;
  }
  if (!AssertSummariesParity(tag + " live vs legacy_dat", live_summary, dat_summary)) {
    return false;
  }

  return true;
}

// Covers P1-10: verify zero false CRC errors when a run stops mid-frame (leaving partial FX3 bytes
// in stash_) and a new run starts with kRawTapFlagRunStart, OR when ZMQ drops chunks mid-frame.
bool RunBoundaryAndDropResetTest() {
  const auto f1 = ReadFileBytes(ResolveFixturePath("f1_baseline_t0.dat"));
  const auto f2 = ReadFileBytes(ResolveFixturePath("f2_cosmic_t0.dat"));
  if (f1.size() < 4096U || f2.size() < 4096U) {
    std::cerr << "boundary test: failed to load fixtures\n";
    return false;
  }

  class ScriptedChunkSource final : public muon::daq::IRawStreamSource {
   public:
    explicit ScriptedChunkSource(std::vector<muon::daq::RawStreamChunk> chunks)
        : chunks_(std::move(chunks)) {}
    bool Open() override {
      idx_ = 0;
      return true;
    }
    muon::daq::RawReadStatus Read(muon::daq::RawStreamChunk& out, int) override {
      if (idx_ >= chunks_.size()) return muon::daq::RawReadStatus::kEndOfStream;
      out = chunks_[idx_++];
      return muon::daq::RawReadStatus::kChunk;
    }
    void Close() noexcept override {}
    muon::daq::RawSourceMetadata metadata() const override {
      muon::daq::RawSourceMetadata m{};
      m.mode = "live";
      m.run_id = "run-boundary-test";
      m.source_id = "scripted";
      return m;
    }
    std::string last_error() const override { return {}; }

   private:
    std::vector<muon::daq::RawStreamChunk> chunks_;
    std::size_t idx_{0};
  };

  // Chunk 0: valid F1 baseline prefix truncated intentionally mid-frame (1500 bytes).
  muon::daq::RawStreamChunk c0{};
  c0.sequence_no = 1;
  c0.flags = muon::daq::kRawTapFlagRunStart;
  c0.bytes.assign(f1.begin(), f1.begin() + 1500);

  // Chunk 1: new run starts with F2 cosmic carrying kRawTapFlagRunStart -> must reset stash!
  muon::daq::RawStreamChunk c1{};
  c1.sequence_no = 2;
  c1.flags = muon::daq::kRawTapFlagRunStart;
  c1.bytes.assign(f2.begin(), f2.begin() + 1500);  // also truncated mid-frame at tail

  // Chunk 2: simulates a ZMQ drop (seq 2 -> 6, gap=3) followed by partial mid-frame F2 prefix.
  muon::daq::RawStreamChunk c2{};
  c2.sequence_no = 6;
  c2.dropped_chunks_before = 3;
  c2.bytes.assign(f2.begin(), f2.begin() + 1500);

  // Chunk 3: consecutive smaller ZMQ drop (seq 6 -> 9, gap=2 < prev 3) followed by clean F2 stream.
  muon::daq::RawStreamChunk c3{};
  c3.sequence_no = 9;
  c3.dropped_chunks_before = 2;
  c3.bytes = f2;

  std::vector<muon::daq::RawStreamChunk> chunks;
  chunks.push_back(std::move(c0));
  chunks.push_back(std::move(c1));
  chunks.push_back(std::move(c2));
  chunks.push_back(std::move(c3));
  ScriptedChunkSource src(std::move(chunks));
  PreprocessRunner runner;
  const PreprocessSummary sum = runner.Run(src);

  if (sum.crc_errors != 0U || sum.invalid_frames != 0U || sum.decoded_frames < 330U ||
      sum.dropped_chunks_reported != 5U) {
    std::cerr << "P1-10 boundary/drop reset test failed: decoded=" << sum.decoded_frames
              << " crc_errors=" << sum.crc_errors << " invalid=" << sum.invalid_frames
              << " dropped=" << sum.dropped_chunks_reported << "\n";
    return false;
  }
  return true;
}

}  // namespace

int main() {
  if (!RunParityCase("f2_cosmic_t0.dat", "cosmic", 330U, 18937U, 110U, 60U, 50U)) {
    return EXIT_FAILURE;
  }
  if (!RunParityCase("f1_baseline_t0.dat", "baseline", 198U, 198U * 6U * 128U, 66U, 0U, 66U)) {
    return EXIT_FAILURE;
  }
  if (!RunBoundaryAndDropResetTest()) {
    return EXIT_FAILURE;
  }
  std::cout << "preprocess_parity_test ok (100% live ZMQ == MCAP recorded == MCAP host == legacy .dat parity on F1 & F2 + P1-10 run-boundary/drop reset)\n";
  return EXIT_SUCCESS;
}
