#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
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

namespace {

namespace fs = std::filesystem;
using SteadyClock = std::chrono::steady_clock;

using muon::daq::ByteSpan;
using muon::daq::Clock;
using muon::daq::ClockCorrelationRecord;
using muon::daq::DemuxFrameMeta;
using muon::daq::Fx3StreamDemuxer;
using muon::daq::IDemuxSink;
using muon::daq::IRawSegmentSink;
using muon::daq::LiveZmqRawSource;
using muon::daq::LiveZmqSourceConfig;
using muon::daq::McapCompressionMode;
using muon::daq::McapRawSegmentReader;
using muon::daq::McapRawSegmentWriter;
using muon::daq::McapReplaySource;
using muon::daq::McapReplaySourceConfig;
using muon::daq::McapReplayStats;
using muon::daq::McapSegmentOptions;
using muon::daq::ParseDiagnosticsRecord;
using muon::daq::RawClockPolicy;
using muon::daq::RawReadStatus;
using muon::daq::RawSegmentSummary;
using muon::daq::RawSourceMetadata;
using muon::daq::RawStreamChunk;
using muon::daq::RawStreamTapConfig;
using muon::daq::ReplayPacingMode;
using muon::daq::RunProvenance;
using muon::daq::SlabLease;
using muon::daq::SlabStore;
using muon::daq::SlabStoreConfig;
using muon::daq::SyncState;
using muon::daq::TimePoint;
using muon::daq::ZmqStreamTap;

struct ScopedTempDir {
  fs::path path;
  explicit ScopedTempDir(fs::path p) : path(std::move(p)) {
    std::error_code ec;
    fs::remove_all(path, ec);
    fs::create_directories(path, ec);
  }
  ~ScopedTempDir() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }
};

std::uint64_t NowMonoNs() noexcept {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          SteadyClock::now().time_since_epoch())
          .count());
}

std::vector<std::byte> ReadFileBytes(const fs::path& path) {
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

bool WriteFileBytes(const fs::path& path, const std::vector<std::byte>& data) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) {
    return false;
  }
  if (!data.empty()) {
    out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
  }
  return static_cast<bool>(out);
}

struct ReplayCollector final : IRawSegmentSink {
  std::string header;
  std::vector<std::byte> data_bytes;
  std::vector<std::uint64_t> chunk_timestamps;
  std::vector<ParseDiagnosticsRecord> diag_records;
  std::vector<std::vector<std::byte>> status_frames;
  std::vector<ClockCorrelationRecord> clock_records;

  void OnSegmentHeader(std::string_view metadata) override { header = std::string(metadata); }

  void OnRawDataChunk(ByteSpan bytes,
                      std::uint64_t host_mono_ns,
                      std::uint16_t,
                      std::uint16_t,
                      std::uint16_t) override {
    chunk_timestamps.push_back(host_mono_ns);
    if (bytes.data != nullptr && bytes.size > 0) {
      data_bytes.insert(data_bytes.end(), bytes.data, bytes.data + bytes.size);
    }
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

RunProvenance MakeProvenance(const std::string& run_id) {
  RunProvenance prov{};
  prov.run_id = run_id;
  prov.target_id = "fx3/gen1";
  prov.device_id = "shentie-device-3";
  prov.boot_id = "replay-test-boot";
  prov.core_git_sha = "abcdef1";
  prov.conditions_snapshot_id = "cond-replay-v1";
  prov.conditions_content_sha256 =
      "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
  prov.started_at.utc_ns = 1796280000000000000ULL;
  prov.started_at.mono_ns = 1000000000ULL;
  prov.started_at.boot_id = prov.boot_id;
  prov.started_at.uncertainty_ns = 5000000U;
  prov.started_at.sync_state = SyncState::kSyncedNtp;
  return prov;
}

bool WriteSyntheticMcap(const fs::path& path,
                        const std::string& run_id,
                        const std::vector<std::pair<std::uint64_t, std::vector<std::byte>>>& chunks,
                        McapCompressionMode compression = McapCompressionMode::kZstd,
                        bool write_aux_records = false) {
  McapSegmentOptions opts{};
  opts.compression = compression;
  opts.chunk_size_bytes = 32U * 1024U;
  opts.enable_fdatasync = false;

  McapRawSegmentWriter writer(path.string(), opts);
  const RunProvenance prov = MakeProvenance(run_id);
  if (!writer.BeginSegment(prov, prov.started_at.mono_ns)) {
    return false;
  }

  if (write_aux_records) {
    const std::array<std::byte, 4> st = {
        std::byte{0xAA}, std::byte{0x01}, std::byte{0x02}, std::byte{0x55}};
    if (!writer.WriteStatusRecord(ByteSpan{st.data(), st.size()}, 1000000100ULL)) {
      return false;
    }
    ParseDiagnosticsRecord diag{};
    diag.frame_index = 7;
    diag.observed_at_mono_ns = 1000000200ULL;
    if (!writer.WriteParseDiagnostics(diag)) {
      return false;
    }
    ClockCorrelationRecord cc{};
    cc.source_ticks = 123456;
    cc.mono_ns = 1000000300ULL;
    cc.utc_ns = 1796280000000000300ULL;
    cc.sync_state = SyncState::kSyncedNtp;
    if (!writer.WriteClockCorrelation(cc)) {
      return false;
    }
  }

  for (const auto& [ts, payload] : chunks) {
    if (!writer.WriteDataChunk(ByteSpan{payload.data(), payload.size()}, ts)) {
      return false;
    }
  }
  return writer.SealSegment(chunks.empty() ? 1000000500ULL : chunks.back().first + 1000ULL);
}

std::vector<std::byte> MakePatternBytes(std::size_t count, std::uint8_t seed) {
  std::vector<std::byte> out(count);
  for (std::size_t i = 0; i < count; ++i) {
    out[i] = static_cast<std::byte>((seed + i * 31U) & 0xFFU);
  }
  return out;
}

// Test 1: ReplayFile byte parity vs ReplayBytes on both sealed MCAP and bare .dat,
// plus truncated-tail recovery and onChunk CRC-32 corruption check via ReplayFile.
bool TestReplayFileParity(const fs::path& tmp_dir, const fs::path& f2_dat_path) {
  const std::vector<std::byte> raw_f2 = ReadFileBytes(f2_dat_path);
  if (raw_f2.empty()) {
    std::cerr << "[TestReplayFileParity] failed to read " << f2_dat_path << "\n";
    return false;
  }

  // 1a. Bare legacy .dat: ReplayFile vs ReplayBytes.
  ReplayCollector dat_by_bytes;
  const RawSegmentSummary dat_bytes_sum =
      McapRawSegmentReader::ReplayBytes(ByteSpan{raw_f2.data(), raw_f2.size()}, dat_by_bytes);

  ReplayCollector dat_by_file;
  const RawSegmentSummary dat_file_sum =
      McapRawSegmentReader::ReplayFile(f2_dat_path.string(), dat_by_file);

  if (dat_file_sum.is_mcap_container || !dat_file_sum.cleanly_sealed ||
      dat_file_sum.truncated_tail || dat_file_sum.crc_errors != 0 ||
      dat_file_sum.data_chunks != dat_bytes_sum.data_chunks ||
      dat_file_sum.total_raw_bytes != dat_bytes_sum.total_raw_bytes ||
      dat_file_sum.status_records != dat_bytes_sum.status_records ||
      dat_by_file.data_bytes != dat_by_bytes.data_bytes ||
      dat_by_file.status_frames != dat_by_bytes.status_frames) {
    std::cerr << "[TestReplayFileParity] legacy .dat ReplayFile vs ReplayBytes mismatch\n";
    return false;
  }

  // 1b. Sealed Zstd MCAP built from f2_cosmic_t0.dat clean frames: ReplayFile vs ReplayBytes.
  const fs::path mcap_path = tmp_dir / "f2_sealed.mcap";
  std::vector<std::pair<std::uint64_t, std::vector<std::byte>>> mcap_chunks;
  {
    std::size_t off = 0;
    std::uint64_t ts = 2000000000ULL;
    while (off < dat_by_bytes.data_bytes.size()) {
      const std::size_t step = std::min<std::size_t>(1024U, dat_by_bytes.data_bytes.size() - off);
      std::vector<std::byte> slice(dat_by_bytes.data_bytes.begin() + static_cast<std::ptrdiff_t>(off),
                                   dat_by_bytes.data_bytes.begin() +
                                       static_cast<std::ptrdiff_t>(off + step));
      mcap_chunks.emplace_back(ts, std::move(slice));
      off += step;
      ts += 100000ULL;
    }
  }
  if (!WriteSyntheticMcap(mcap_path, "run-parity-001", mcap_chunks, McapCompressionMode::kZstd,
                          true)) {
    std::cerr << "[TestReplayFileParity] failed to write sealed MCAP\n";
    return false;
  }

  const std::vector<std::byte> mcap_bytes = ReadFileBytes(mcap_path);
  ReplayCollector mcap_by_bytes;
  const RawSegmentSummary mcap_bytes_sum = McapRawSegmentReader::ReplayBytes(
      ByteSpan{mcap_bytes.data(), mcap_bytes.size()}, mcap_by_bytes);

  ReplayCollector mcap_by_file;
  const RawSegmentSummary mcap_file_sum =
      McapRawSegmentReader::ReplayFile(mcap_path.string(), mcap_by_file);

  if (!mcap_file_sum.is_mcap_container || !mcap_file_sum.cleanly_sealed ||
      mcap_file_sum.truncated_tail || mcap_file_sum.crc_errors != 0 ||
      mcap_file_sum.data_chunks != mcap_bytes_sum.data_chunks ||
      mcap_file_sum.total_raw_bytes != mcap_bytes_sum.total_raw_bytes ||
      mcap_file_sum.status_records != 1 || mcap_file_sum.clock_records != 1 ||
      mcap_file_sum.parse_diag_records != 1 ||
      mcap_by_file.header != mcap_by_bytes.header ||
      mcap_by_file.data_bytes != mcap_by_bytes.data_bytes ||
      mcap_by_file.chunk_timestamps != mcap_by_bytes.chunk_timestamps ||
      mcap_by_file.status_frames != mcap_by_bytes.status_frames) {
    std::cerr << "[TestReplayFileParity] sealed MCAP ReplayFile vs ReplayBytes mismatch\n";
    return false;
  }

  // 1c. Uncompressed MCAP bit-flip CRC-32 detection via ReplayFile.
  const fs::path corrupt_path = tmp_dir / "corrupt.mcap";
  if (!WriteSyntheticMcap(corrupt_path, "run-corrupt",
                          {{3000000000ULL, MakePatternBytes(2048U, 0x11)}},
                          McapCompressionMode::kNone, false)) {
    std::cerr << "[TestReplayFileParity] failed to write corrupt test MCAP\n";
    return false;
  }
  std::vector<std::byte> corrupt_bytes = ReadFileBytes(corrupt_path);
  corrupt_bytes[corrupt_bytes.size() / 2] ^= std::byte{0x01};
  if (!WriteFileBytes(corrupt_path, corrupt_bytes)) {
    return false;
  }
  ReplayCollector corrupt_col;
  const RawSegmentSummary corrupt_sum =
      McapRawSegmentReader::ReplayFile(corrupt_path.string(), corrupt_col);
  if (corrupt_sum.crc_errors == 0 || corrupt_sum.cleanly_sealed) {
    std::cerr << "[TestReplayFileParity] ReplayFile failed to catch 1-bit flip CRC error\n";
    return false;
  }

  return true;
}

// Test 2: McapReplaySource multi-segment run directory with run_manifest.json,
// deterministic segment ordering, cumulative stream_offset_bytes, run_id, and all 3 clock policies.
bool TestMultiSegmentManifestAndClockPolicies(const fs::path& tmp_dir, const fs::path& f2_dat_path) {
  const fs::path run_dir = tmp_dir / "multi_seg_run";
  fs::create_directories(run_dir);

  const std::vector<std::pair<std::uint64_t, std::vector<std::byte>>> seg0_chunks = {
      {1000000000ULL, MakePatternBytes(512, 0x10)},
      {1005000000ULL, MakePatternBytes(768, 0x20)},
  };
  const std::vector<std::pair<std::uint64_t, std::vector<std::byte>>> seg1_chunks = {
      {1010000000ULL, MakePatternBytes(300, 0x30)},
      {1015000000ULL, MakePatternBytes(900, 0x40)},
      {1020000000ULL, MakePatternBytes(128, 0x50)},
  };

  const fs::path seg0_path = run_dir / "seg_000000.mcap";
  const fs::path seg1_path = run_dir / "seg_000001.mcap";
  if (!WriteSyntheticMcap(seg0_path, "run-inner-0", seg0_chunks, McapCompressionMode::kZstd, true) ||
      !WriteSyntheticMcap(seg1_path, "run-inner-1", seg1_chunks, McapCompressionMode::kZstd, true)) {
    std::cerr << "[TestMultiSegment] failed to write segment files\n";
    return false;
  }

  // Deliberately list segment_index 1 BEFORE segment_index 0 in run_manifest.json to verify sorting.
  const std::string manifest_run_id = "run-manifest-ordered-42";
  nlohmann::json manifest = {
      {"schema_version", 1},
      {"run_id", manifest_run_id},
      {"segments",
       nlohmann::json::array({
           {{"segment_index", 1}, {"filename", "seg_000001.mcap"}},
           {{"segment_index", 0}, {"path", "seg_000000.mcap"}},
       })},
  };
  {
    std::ofstream out(run_dir / "run_manifest.json");
    out << manifest.dump(2);
  }

  std::vector<std::byte> expected_all_bytes;
  std::vector<std::uint64_t> expected_rec_ts;
  std::vector<std::uint32_t> expected_seg_indices;
  for (const auto& [ts, bytes] : seg0_chunks) {
    expected_all_bytes.insert(expected_all_bytes.end(), bytes.begin(), bytes.end());
    expected_rec_ts.push_back(ts);
    expected_seg_indices.push_back(0U);
  }
  for (const auto& [ts, bytes] : seg1_chunks) {
    expected_all_bytes.insert(expected_all_bytes.end(), bytes.begin(), bytes.end());
    expected_rec_ts.push_back(ts);
    expected_seg_indices.push_back(1U);
  }

  // Test all 3 RawClockPolicy modes.
  const std::array<RawClockPolicy, 3> policies = {
      RawClockPolicy::kReplayRecordedTime,
      RawClockPolicy::kReplayHostNow,
      RawClockPolicy::kLiveEdge,
  };

  for (const RawClockPolicy policy : policies) {
    McapReplaySourceConfig cfg{};
    cfg.input_path = run_dir.string();
    cfg.clock_policy = policy;
    cfg.pacing_mode = ReplayPacingMode::kMaxThroughput;
    cfg.queue_capacity = 2;  // Exercise bounded backpressure between reader thread and consumer.
    cfg.source_id = "test-replay-src";

    McapReplaySource src(cfg);
    if (!src.Open()) {
      std::cerr << "[TestMultiSegment] Open failed: " << src.last_error() << "\n";
      return false;
    }

    const RawSourceMetadata meta = src.metadata();
    if (meta.mode != "replay" || meta.run_id != manifest_run_id ||
        meta.source_id != "test-replay-src" || meta.clock_policy != policy ||
        meta.resolved_files.size() != 2 ||
        fs::path(meta.resolved_files[0]).filename() != "seg_000000.mcap" ||
        fs::path(meta.resolved_files[1]).filename() != "seg_000001.mcap") {
      std::cerr << "[TestMultiSegment] unexpected metadata\n";
      return false;
    }

    std::vector<std::byte> got_bytes;
    std::uint64_t expected_offset = 0;
    std::size_t idx = 0;

    while (true) {
      const std::uint64_t mono_before = NowMonoNs();
      RawStreamChunk chunk{};
      const RawReadStatus st = src.Read(chunk, 1000);
      const std::uint64_t mono_after = NowMonoNs();
      if (st == RawReadStatus::kEndOfStream) {
        break;
      }
      if (st != RawReadStatus::kChunk) {
        std::cerr << "[TestMultiSegment] unexpected Read status=" << static_cast<int>(st)
                  << " err=" << src.last_error() << "\n";
        return false;
      }
      if (idx >= expected_rec_ts.size()) {
        std::cerr << "[TestMultiSegment] too many chunks emitted\n";
        return false;
      }

      if (chunk.run_id != manifest_run_id || chunk.source_id != "test-replay-src" ||
          chunk.sequence_no != idx + 1U || chunk.stream_offset_bytes != expected_offset ||
          chunk.segment_index != expected_seg_indices[idx] || chunk.clock_policy != policy ||
          chunk.dropped_chunks_before != 0) {
        std::cerr << "[TestMultiSegment] chunk metadata mismatch at idx=" << idx << "\n";
        return false;
      }

      if (policy == RawClockPolicy::kReplayRecordedTime) {
        if (chunk.recorded_mono_ns != expected_rec_ts[idx] ||
            chunk.observed_mono_ns != expected_rec_ts[idx]) {
          std::cerr << "[TestMultiSegment] kReplayRecordedTime mismatch at idx=" << idx << "\n";
          return false;
        }
      } else if (policy == RawClockPolicy::kReplayHostNow) {
        if (chunk.recorded_mono_ns != expected_rec_ts[idx] ||
            chunk.observed_mono_ns < mono_before || chunk.observed_mono_ns > mono_after) {
          std::cerr << "[TestMultiSegment] kReplayHostNow mismatch at idx=" << idx << "\n";
          return false;
        }
      } else if (policy == RawClockPolicy::kLiveEdge) {
        if (chunk.recorded_mono_ns != 0 ||
            chunk.observed_mono_ns < mono_before || chunk.observed_mono_ns > mono_after) {
          std::cerr << "[TestMultiSegment] kLiveEdge mismatch at idx=" << idx << "\n";
          return false;
        }
      }

      got_bytes.insert(got_bytes.end(), chunk.bytes.begin(), chunk.bytes.end());
      expected_offset += chunk.bytes.size();
      ++idx;
    }

    const McapReplayStats stats = src.stats();
    src.Close();

    if (idx != expected_rec_ts.size() || got_bytes != expected_all_bytes ||
        stats.files_read != 2 || stats.chunks_emitted != expected_rec_ts.size() ||
        stats.bytes_emitted != expected_all_bytes.size() ||
        stats.status_records != 2 || stats.clock_records != 2 ||
        stats.parse_diag_records != 2 || stats.container_crc_errors != 0 ||
        stats.truncated_tail_seen) {
      std::cerr << "[TestMultiSegment] final stats/bytes mismatch for policy="
                << static_cast<int>(policy) << "\n";
      return false;
    }
  }

  // Also test directory fallback without run_manifest.json (lexicographical ordering).
  fs::remove(run_dir / "run_manifest.json");
  {
    McapReplaySourceConfig cfg{};
    cfg.input_path = run_dir.string();
    McapReplaySource src(cfg);
    if (!src.Open()) {
      std::cerr << "[TestMultiSegment] glob fallback Open failed: " << src.last_error() << "\n";
      return false;
    }
    const auto meta = src.metadata();
    if (meta.resolved_files.size() != 2 ||
        fs::path(meta.resolved_files[0]).filename() != "seg_000000.mcap" ||
        fs::path(meta.resolved_files[1]).filename() != "seg_000001.mcap") {
      std::cerr << "[TestMultiSegment] glob fallback ordering mismatch\n";
      return false;
    }
    std::vector<std::byte> got;
    RawStreamChunk chunk{};
    while (src.Read(chunk, 1000) == RawReadStatus::kChunk) {
      got.insert(got.end(), chunk.bytes.begin(), chunk.bytes.end());
    }
    src.Close();
    if (got != expected_all_bytes) {
      std::cerr << "[TestMultiSegment] glob fallback payload mismatch\n";
      return false;
    }
  }

  // Also test single legacy .dat file through McapReplaySource.
  {
    McapReplaySourceConfig cfg{};
    cfg.input_path = f2_dat_path.string();
    McapReplaySource src(cfg);
    if (!src.Open()) {
      std::cerr << "[TestMultiSegment] single .dat Open failed: " << src.last_error() << "\n";
      return false;
    }
    std::size_t chunks = 0;
    std::uint64_t total_bytes = 0;
    RawStreamChunk chunk{};
    while (src.Read(chunk, 1000) == RawReadStatus::kChunk) {
      if (chunk.stream_offset_bytes != total_bytes) {
        std::cerr << "[TestMultiSegment] .dat stream_offset_bytes mismatch\n";
        return false;
      }
      total_bytes += chunk.bytes.size();
      ++chunks;
    }
    const McapReplayStats st = src.stats();
    src.Close();
    if (chunks == 0 || st.files_read != 1 || st.status_records != 3 || st.bytes_emitted != total_bytes) {
      std::cerr << "[TestMultiSegment] single .dat stats mismatch\n";
      return false;
    }
  }

  return true;
}

// Test 3: kOriginalTime and kScaledTime (2.0x) pacing timing bounds + interruptible Close().
bool TestPacingModes(const fs::path& tmp_dir) {
  const fs::path paced_mcap = tmp_dir / "paced.mcap";

  // 5 chunks spaced 70 ms apart -> total recorded span = 280 ms (2.0x scaled = 140 ms).
  constexpr std::uint64_t kStepNs = 70ULL * 1000000ULL;
  std::vector<std::pair<std::uint64_t, std::vector<std::byte>>> chunks;
  for (std::size_t i = 0; i < 5; ++i) {
    chunks.emplace_back(5000000000ULL + i * kStepNs, MakePatternBytes(256, static_cast<std::uint8_t>(i)));
  }
  if (!WriteSyntheticMcap(paced_mcap, "run-paced-001", chunks)) {
    std::cerr << "[TestPacingModes] failed to write paced.mcap\n";
    return false;
  }

  auto run_paced = [&](ReplayPacingMode mode, double scale, double& elapsed_ms_out) -> bool {
    McapReplaySourceConfig cfg{};
    cfg.input_path = paced_mcap.string();
    cfg.pacing_mode = mode;
    cfg.pacing_scale = scale;
    McapReplaySource src(cfg);
    if (!src.Open()) {
      std::cerr << "[TestPacingModes] Open failed: " << src.last_error() << "\n";
      return false;
    }

    const auto t0 = SteadyClock::now();
    std::size_t count = 0;
    RawStreamChunk chunk{};
    while (true) {
      const RawReadStatus st = src.Read(chunk, 1000);
      if (st == RawReadStatus::kEndOfStream) {
        break;
      }
      if (st != RawReadStatus::kChunk) {
        std::cerr << "[TestPacingModes] unexpected status=" << static_cast<int>(st) << "\n";
        return false;
      }
      ++count;
    }
    const auto t1 = SteadyClock::now();
    elapsed_ms_out = std::chrono::duration<double, std::milli>(t1 - t0).count();
    src.Close();
    return count == chunks.size();
  };

  double max_ms = 0.0;
  double orig_ms = 0.0;
  double scaled_ms = 0.0;
  if (!run_paced(ReplayPacingMode::kMaxThroughput, 1.0, max_ms) ||
      !run_paced(ReplayPacingMode::kOriginalTime, 1.0, orig_ms) ||
      !run_paced(ReplayPacingMode::kScaledTime, 2.0, scaled_ms)) {
    return false;
  }

  if (max_ms >= 150.0) {
    std::cerr << "[TestPacingModes] kMaxThroughput unexpectedly slow: " << max_ms << " ms\n";
    return false;
  }
  if (orig_ms < 250.0 || orig_ms > 1500.0) {
    std::cerr << "[TestPacingModes] kOriginalTime out of bounds: " << orig_ms
              << " ms (expected ~280 ms)\n";
    return false;
  }
  if (scaled_ms < 115.0 || scaled_ms > 240.0) {
    std::cerr << "[TestPacingModes] kScaledTime(2.0x) out of bounds: " << scaled_ms
              << " ms (expected ~140 ms)\n";
    return false;
  }

  // Also test instant cancellation on Close() while blocked waiting for a 5-second gap.
  const fs::path long_gap_mcap = tmp_dir / "long_gap.mcap";
  if (!WriteSyntheticMcap(long_gap_mcap,
                          "run-long-gap",
                          {{1000000000ULL, MakePatternBytes(64, 1)},
                           {6000000000ULL, MakePatternBytes(64, 2)}})) {
    return false;
  }
  {
    McapReplaySourceConfig cfg{};
    cfg.input_path = long_gap_mcap.string();
    cfg.pacing_mode = ReplayPacingMode::kOriginalTime;
    McapReplaySource src(cfg);
    if (!src.Open()) {
      return false;
    }
    RawStreamChunk first{};
    if (src.Read(first, 500) != RawReadStatus::kChunk) {
      std::cerr << "[TestPacingModes] failed reading first chunk of long_gap\n";
      return false;
    }
    // Verify short timeout returns kTimeout cleanly without blocking 5 seconds.
    RawStreamChunk second{};
    const auto tt0 = SteadyClock::now();
    const RawReadStatus st_to = src.Read(second, 40);
    const double to_ms = std::chrono::duration<double, std::milli>(SteadyClock::now() - tt0).count();
    if (st_to != RawReadStatus::kTimeout || to_ms > 300.0) {
      std::cerr << "[TestPacingModes] expected kTimeout in ~40 ms, got status="
                << static_cast<int>(st_to) << " in " << to_ms << " ms\n";
      return false;
    }
    const auto tc0 = SteadyClock::now();
    src.Close();
    const double close_ms =
        std::chrono::duration<double, std::milli>(SteadyClock::now() - tc0).count();
    if (close_ms > 200.0) {
      std::cerr << "[TestPacingModes] Close() took too long: " << close_ms << " ms\n";
      return false;
    }
  }

  return true;
}

// Test 4: McapReplaySource -> ZmqStreamTap -> LiveZmqRawSource end-to-end zero-drop round-trip.
bool TestReplayToZmqToLiveRoundtrip(const fs::path& tmp_dir, const fs::path& f2_dat_path) {
  // Build a sealed multi-chunk MCAP from f2_cosmic_t0.dat clean frames.
  ReplayCollector baseline;
  const RawSegmentSummary base_sum =
      McapRawSegmentReader::ReplayFile(f2_dat_path.string(), baseline);
  if (!base_sum.cleanly_sealed || baseline.data_bytes.empty()) {
    std::cerr << "[TestE2E] failed to read baseline .dat\n";
    return false;
  }

  const fs::path mcap_path = tmp_dir / "e2e_source.mcap";
  std::vector<std::pair<std::uint64_t, std::vector<std::byte>>> src_chunks;
  {
    std::size_t off = 0;
    std::uint64_t ts = 8000000000ULL;
    while (off < baseline.data_bytes.size()) {
      const std::size_t step = std::min<std::size_t>(2048U, baseline.data_bytes.size() - off);
      src_chunks.emplace_back(
          ts,
          std::vector<std::byte>(baseline.data_bytes.begin() + static_cast<std::ptrdiff_t>(off),
                                 baseline.data_bytes.begin() +
                                     static_cast<std::ptrdiff_t>(off + step)));
      off += step;
      ts += 250000ULL;
    }
  }
  if (!WriteSyntheticMcap(mcap_path, "run-e2e-zmq", src_chunks)) {
    std::cerr << "[TestE2E] failed to write e2e_source.mcap\n";
    return false;
  }

  const fs::path ipc_file = tmp_dir / "replay_e2e.ipc";
  const std::string endpoint = "ipc://" + ipc_file.string();

  SlabStoreConfig slab_cfg{};
  slab_cfg.slot_count = 64;
  slab_cfg.slot_bytes = 8192;
  SlabStore slab_store(slab_cfg);

  RawStreamTapConfig tap_cfg{};
  tap_cfg.endpoint = endpoint;
  tap_cfg.topic = "muon.daq.raw";
  tap_cfg.sndhwm = 512;

  ZmqStreamTap tap(tap_cfg);
  if (!tap.Start()) {
    std::cerr << "[TestE2E] ZmqStreamTap::Start failed\n";
    return false;
  }

  LiveZmqSourceConfig live_cfg{};
  live_cfg.endpoint = endpoint;
  live_cfg.topic = "muon.daq.raw";
  live_cfg.rcvhwm = 512;
  live_cfg.run_id = "run-e2e-live";
  live_cfg.source_id = "zmq-live-test";

  LiveZmqRawSource live_src(live_cfg);
  // Calling Read before Open must return kError.
  {
    RawStreamChunk probe{};
    if (live_src.Read(probe, 10) != RawReadStatus::kError) {
      std::cerr << "[TestE2E] expected kError when reading closed LiveZmqRawSource\n";
      return false;
    }
  }
  if (!live_src.Open()) {
    std::cerr << "[TestE2E] LiveZmqRawSource::Open failed: " << live_src.last_error() << "\n";
    return false;
  }

  // Wait for ZeroMQ PUB/SUB subscription handshake (slow-joiner guard).
  std::this_thread::sleep_for(std::chrono::milliseconds(150));

  std::vector<std::byte> rx_bytes;
  std::vector<std::uint64_t> rx_seqs;
  std::vector<std::uint64_t> rx_offsets;
  std::vector<std::uint64_t> rx_mono_ns;
  std::atomic<bool> rx_failed{false};

  const std::size_t expected_chunks = src_chunks.size();
  std::thread sub_thread([&]() {
    const auto deadline = SteadyClock::now() + std::chrono::seconds(5);
    while (rx_seqs.size() < expected_chunks && SteadyClock::now() < deadline) {
      RawStreamChunk c{};
      const RawReadStatus st = live_src.Read(c, 100);
      if (st == RawReadStatus::kTimeout) {
        continue;
      }
      if (st != RawReadStatus::kChunk) {
        rx_failed.store(true);
        return;
      }
      if (c.clock_policy != RawClockPolicy::kLiveEdge || c.recorded_mono_ns != 0 ||
          c.dropped_chunks_before != 0 || c.run_id != "run-e2e-live" ||
          c.source_id != "zmq-live-test") {
        rx_failed.store(true);
        return;
      }
      rx_seqs.push_back(c.sequence_no);
      rx_offsets.push_back(c.stream_offset_bytes);
      rx_mono_ns.push_back(c.observed_mono_ns);
      rx_bytes.insert(rx_bytes.end(), c.bytes.begin(), c.bytes.end());
    }
  });

  // Publish all chunks from McapReplaySource via ZmqStreamTap using SlabStore leases.
  McapReplaySourceConfig replay_cfg{};
  replay_cfg.input_path = mcap_path.string();
  replay_cfg.clock_policy = RawClockPolicy::kReplayRecordedTime;
  replay_cfg.pacing_mode = ReplayPacingMode::kMaxThroughput;

  McapReplaySource replay_src(replay_cfg);
  if (!replay_src.Open()) {
    std::cerr << "[TestE2E] McapReplaySource::Open failed: " << replay_src.last_error() << "\n";
    sub_thread.join();
    return false;
  }

  std::vector<std::uint64_t> tx_seqs;
  std::vector<std::uint64_t> tx_offsets;
  std::vector<std::uint64_t> tx_mono_ns;

  RawStreamChunk tx_chunk{};
  while (true) {
    const RawReadStatus st = replay_src.Read(tx_chunk, 1000);
    if (st == RawReadStatus::kEndOfStream) {
      break;
    }
    if (st != RawReadStatus::kChunk) {
      std::cerr << "[TestE2E] replay Read failed\n";
      replay_src.Close();
      sub_thread.join();
      return false;
    }

    SlabLease lease = slab_store.TryAcquire();
    const auto acq_deadline = SteadyClock::now() + std::chrono::seconds(2);
    while (!lease && SteadyClock::now() < acq_deadline) {
      std::this_thread::sleep_for(std::chrono::microseconds(200));
      lease = slab_store.TryAcquire();
    }
    if (!lease) {
      std::cerr << "[TestE2E] SlabStore acquire timeout\n";
      replay_src.Close();
      sub_thread.join();
      return false;
    }
    std::memcpy(lease.mutable_data(), tx_chunk.bytes.data(), tx_chunk.bytes.size());
    lease.meta().valid_bytes = static_cast<std::uint32_t>(tx_chunk.bytes.size());
    lease.meta().sequence_no = tx_chunk.sequence_no;
    lease.meta().host_mono_ns = tx_chunk.observed_mono_ns;
    lease.meta().first_frame_index = tx_chunk.first_frame_index;
    lease.meta().frame_count = tx_chunk.frame_count;

    if (!tap.TryPublish(std::move(lease))) {
      std::cerr << "[TestE2E] ZmqStreamTap::TryPublish dropped a chunk\n";
      replay_src.Close();
      sub_thread.join();
      return false;
    }
    tx_seqs.push_back(tx_chunk.sequence_no);
    tx_offsets.push_back(tx_chunk.stream_offset_bytes);
    tx_mono_ns.push_back(tx_chunk.observed_mono_ns);
  }
  replay_src.Close();

  sub_thread.join();

  // Verify timeout on idle live socket before closing.
  {
    RawStreamChunk idle{};
    if (live_src.Read(idle, 30) != RawReadStatus::kTimeout) {
      std::cerr << "[TestE2E] expected kTimeout on idle LiveZmqRawSource\n";
      return false;
    }
  }

  live_src.Close();
  tap.Stop();

  const auto slab_st = slab_store.stats();
  if (rx_failed.load() || rx_seqs != tx_seqs || rx_offsets != tx_offsets ||
      rx_mono_ns != tx_mono_ns || rx_bytes != baseline.data_bytes ||
      tap.stats().dropped_chunks != 0 || slab_st.active_slots != 0 ||
      slab_st.total_acquires != slab_st.total_releases) {
    std::cerr << "[TestE2E] end-to-end round-trip failed: rx_chunks=" << rx_seqs.size()
              << " tx_chunks=" << tx_seqs.size()
              << " rx_bytes=" << rx_bytes.size()
              << " expected_bytes=" << baseline.data_bytes.size()
              << " slab_active=" << slab_st.active_slots << "\n";
    return false;
  }

  return true;
}

// Test 5: Verify RawStreamTapConfig default sndhwm == 512 (daq:FR-006 soak fix) and
// LiveZmqRawSource sequence-gap detection in dropped_chunks_before.
bool TestLiveZmqSequenceGapDetection(const fs::path& tmp_dir) {
  const RawStreamTapConfig default_cfg{};
  if (default_cfg.sndhwm != 512) {
    std::cerr << "[TestSeqGap] expected default RawStreamTapConfig::sndhwm == 512, got "
              << default_cfg.sndhwm << "\n";
    return false;
  }

  const fs::path ipc_file = tmp_dir / "seq_gap.ipc";
  const std::string endpoint = "ipc://" + ipc_file.string();

  SlabStoreConfig slab_cfg{};
  slab_cfg.slot_count = 32;
  slab_cfg.slot_bytes = 1024;
  SlabStore slab_store(slab_cfg);

  RawStreamTapConfig tap_cfg{};
  tap_cfg.endpoint = endpoint;
  tap_cfg.topic = "muon.daq.raw";
  ZmqStreamTap tap(tap_cfg);
  if (!tap.Start()) {
    std::cerr << "[TestSeqGap] ZmqStreamTap::Start failed\n";
    return false;
  }

  LiveZmqSourceConfig live_cfg{};
  live_cfg.endpoint = endpoint;
  live_cfg.topic = "muon.daq.raw";
  live_cfg.rcvhwm = 512;
  LiveZmqRawSource live_src(live_cfg);
  if (!live_src.Open()) {
    std::cerr << "[TestSeqGap] LiveZmqRawSource::Open failed: " << live_src.last_error() << "\n";
    tap.Stop();
    return false;
  }

  // Wait for ZeroMQ PUB/SUB handshake.
  std::this_thread::sleep_for(std::chrono::milliseconds(150));

  // Publish chunks with simulated gaps (e.g. from downstream slow consumer or ZMQ HWM drop)
  // while publisher-side dropped_before remains 0.
  const std::array<std::uint64_t, 5> pub_seqs = {1U, 2U, 7U, 8U, 12U};
  const std::array<std::uint64_t, 5> expected_drops = {0U, 0U, 4U, 0U, 3U};

  for (std::size_t i = 0; i < pub_seqs.size(); ++i) {
    SlabLease lease = slab_store.TryAcquire();
    if (!lease) {
      std::cerr << "[TestSeqGap] TryAcquire failed\n";
      live_src.Close();
      tap.Stop();
      return false;
    }
    const auto payload = MakePatternBytes(64U, static_cast<std::uint8_t>(i));
    std::memcpy(lease.mutable_data(), payload.data(), payload.size());
    lease.meta().valid_bytes = static_cast<std::uint32_t>(payload.size());
    lease.meta().sequence_no = pub_seqs[i];
    lease.meta().host_mono_ns = 1000000ULL + pub_seqs[i] * 1000ULL;
    if (!tap.TryPublish(std::move(lease))) {
      std::cerr << "[TestSeqGap] TryPublish failed\n";
      live_src.Close();
      tap.Stop();
      return false;
    }
  }

  for (std::size_t i = 0; i < pub_seqs.size(); ++i) {
    RawStreamChunk chunk{};
    const RawReadStatus st = live_src.Read(chunk, 1000);
    if (st != RawReadStatus::kChunk) {
      std::cerr << "[TestSeqGap] Read failed at i=" << i << " status=" << static_cast<int>(st)
                << "\n";
      live_src.Close();
      tap.Stop();
      return false;
    }
    if (chunk.sequence_no != pub_seqs[i] || chunk.dropped_chunks_before != expected_drops[i]) {
      std::cerr << "[TestSeqGap] mismatch at i=" << i << ": seq=" << chunk.sequence_no
                << " (expected " << pub_seqs[i]
                << "), dropped_chunks_before=" << chunk.dropped_chunks_before
                << " (expected " << expected_drops[i] << ")\n";
      live_src.Close();
      tap.Stop();
      return false;
    }
  }

  live_src.Close();
  tap.Stop();
  return true;
}

}  // namespace

int main() {
  const fs::path f2_dat =
      fs::path(MUON_DAQ_TESTS_SOURCE_DIR) / "fixtures" / "f2_cosmic_t0.dat";
  ScopedTempDir tmp_dir(fs::path("/tmp") /
                        ("muon_daq_raw_stream_replay_test_" +
                         std::to_string(static_cast<long>(::getpid()))));

  if (!TestReplayFileParity(tmp_dir.path, f2_dat)) {
    return EXIT_FAILURE;
  }
  if (!TestMultiSegmentManifestAndClockPolicies(tmp_dir.path, f2_dat)) {
    return EXIT_FAILURE;
  }
  if (!TestPacingModes(tmp_dir.path)) {
    return EXIT_FAILURE;
  }
  if (!TestReplayToZmqToLiveRoundtrip(tmp_dir.path, f2_dat)) {
    return EXIT_FAILURE;
  }
  if (!TestLiveZmqSequenceGapDetection(tmp_dir.path)) {
    return EXIT_FAILURE;
  }

  std::cout << "raw_stream_replay_test ok\n";
  return EXIT_SUCCESS;
}
