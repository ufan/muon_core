#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <unistd.h>
#include <vector>

#include "muon/daq/hardware/fx3_stream_demuxer.hh"
#include "muon/daq/persistence/raw_segment.hh"
#include "muon/daq/persistence/sha256.hh"
#include "muon/daq/types/time.hh"

namespace {

using muon::daq::ByteSpan;
using muon::daq::Clock;
using muon::daq::ClockCorrelationRecord;
using muon::daq::DemuxFrameMeta;
using muon::daq::Fx3StreamDemuxer;
using muon::daq::IDemuxSink;
using muon::daq::IRawSegmentSink;
using muon::daq::McapCompressionMode;
using muon::daq::McapRawSegmentReader;
using muon::daq::McapRawSegmentWriter;
using muon::daq::McapSegmentOptions;
using muon::daq::ParseDiagnosticsRecord;
using muon::daq::RawSegmentSummary;
using muon::daq::RunProvenance;
using muon::daq::SyncState;
using muon::daq::TimePoint;
using muon::daq::WrappingTickUnwrapper32;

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

struct ReplayAttachment {
  std::string name;
  std::string media_type;
  std::string payload;
};

struct ReplayCollector final : IRawSegmentSink {
  std::string header;
  std::vector<std::byte> data_bytes;
  std::vector<ParseDiagnosticsRecord> diag_records;
  std::vector<std::array<std::uint8_t, 4>> status_frames;
  std::vector<ClockCorrelationRecord> clock_records;
  std::vector<ReplayAttachment> attachments;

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
    if (bytes.size == 4U) {
      status_frames.push_back({
          static_cast<std::uint8_t>(bytes.data[0]),
          static_cast<std::uint8_t>(bytes.data[1]),
          static_cast<std::uint8_t>(bytes.data[2]),
          static_cast<std::uint8_t>(bytes.data[3]),
      });
    }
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

RunProvenance MakeTestProvenance() {
  RunProvenance prov{};
  prov.run_id = "run-20261204-mcap-001";
  prov.target_id = "fx3/gen1";
  prov.device_id = "shentie-device-3";
  prov.boot_id = "6f1a2b3c-boot-test";
  prov.core_git_sha = "ac6b975";
  prov.conditions_snapshot_id = "cond-shentie3-v1";
  prov.conditions_content_sha256 =
      "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
  prov.campaign_id = "camp-shentie3-2026";
  prov.run_type = "cosmic";
  prov.trigger_threshold_config_sha256 =
      "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210";
  prov.started_at.utc_ns = 1796280000000000000ULL;
  prov.started_at.mono_ns = 1000000000ULL;
  prov.started_at.boot_id = prov.boot_id;
  prov.started_at.uncertainty_ns = 5000000U;
  prov.started_at.sync_state = SyncState::kSyncedNtp;
  return prov;
}

}  // namespace

int main() {
  const std::string f2_path =
      std::string(MUON_DAQ_TESTS_SOURCE_DIR) + "/fixtures/f2_cosmic_t0.dat";
  const std::vector<std::byte> raw_f2 = ReadFileBytes(f2_path);
  if (raw_f2.empty()) {
    std::cerr << "failed to read " << f2_path << "\n";
    return EXIT_FAILURE;
  }

  // 1. Demux F2 T0 stream into multi-channel Zstd Foxglove MCAP (DAQ-2, DAQ-4, DAQ-10..12).
  McapSegmentOptions opts{};
  opts.compression = McapCompressionMode::kZstd;
  opts.chunk_size_bytes = 32U * 1024U;
  opts.enable_fdatasync = true;

  const std::string tmp_mcap =
      "/tmp/muon_daq_mcap_roundtrip_" + std::to_string(static_cast<long>(::getpid())) + ".mcap";
  std::vector<std::byte> clean_data;
  WrappingTickUnwrapper32 unwrapper;
  std::size_t frames_seen = 0;

  const std::string expected_trigger_cfg_attachment =
      R"({"schema_version":1,"fired_strips":2,"trigger_layers":3,"firmware_convention":"field_relative","campaign_id":"camp-shentie3-2026","run_type":"cosmic"})";

  std::string incremental_sha256;
  std::uint64_t incremental_stored_bytes = 0;
  {
    McapRawSegmentWriter writer(tmp_mcap, opts);
    const RunProvenance prov = MakeTestProvenance();
    if (!writer.BeginSegment(prov, prov.started_at.mono_ns)) {
      std::cerr << "BeginSegment failed\n";
      return EXIT_FAILURE;
    }
    if (!writer.WriteAttachment(
            muon::daq::kMcapAttachmentTriggerThresholdConfig,
            "application/json",
            ByteSpan{reinterpret_cast<const std::byte*>(expected_trigger_cfg_attachment.data()),
                     expected_trigger_cfg_attachment.size()},
            prov.started_at.mono_ns)) {
      std::cerr << "WriteAttachment failed\n";
      std::remove(tmp_mcap.c_str());
      return EXIT_FAILURE;
    }

    struct DemuxToMcap final : IDemuxSink {
      McapRawSegmentWriter& seg_writer;
      std::vector<std::byte>& clean_buf;
      WrappingTickUnwrapper32& tick_unwrapper;
      std::size_t& frames;
      std::uint64_t mono_ns{1000000000ULL};

      DemuxToMcap(McapRawSegmentWriter& w,
                  std::vector<std::byte>& b,
                  WrappingTickUnwrapper32& u,
                  std::size_t& f)
          : seg_writer(w), clean_buf(b), tick_unwrapper(u), frames(f) {}

      void OnControlStatusBytes(ByteSpan frame, TimePoint) override {
        mono_ns += 1000ULL;
        seg_writer.WriteStatusRecord(frame, mono_ns);
      }

      void OnAcquisitionFrame(ByteSpan frame, const DemuxFrameMeta& meta, TimePoint) override {
        clean_buf.insert(clean_buf.end(), frame.data, frame.data + frame.size);
        const std::uint64_t unwrapped = tick_unwrapper.Unwrap(meta.device_timestamp_ticks);
        ++frames;

        if (frames == 1 || frames == 50 || frames == 150) {
          ParseDiagnosticsRecord diag{};
          diag.frame_index = meta.frame_index;
          diag.device_timestamp_ticks = meta.device_timestamp_ticks;
          diag.unwrapped_ticks = unwrapped;
          diag.byte_length = static_cast<std::uint32_t>(frame.size);
          diag.crc_ok = meta.crc_ok;
          diag.sync_ok = !meta.index_gap;
          diag.chip_frame_count = 1U;
          diag.hit_count = 0U;
          diag.observed_at_mono_ns = mono_ns + frames * 10000ULL;
          seg_writer.WriteParseDiagnostics(diag);
        }

        if (frames == 1 || frames == 320) {
          ClockCorrelationRecord cc{};
          cc.source_ticks = unwrapped;
          cc.tick_period_ns = 8;
          cc.wrap_bits = 32;
          cc.utc_ns = 1796280000000000000ULL + frames * 100000ULL;
          cc.mono_ns = mono_ns + frames * 100000ULL;
          cc.uncertainty_ns = 5000000U;
          cc.sync_state = SyncState::kSyncedNtp;
          seg_writer.WriteClockCorrelation(cc);
        }
      }
    };

    DemuxToMcap clean_sink(writer, clean_data, unwrapper, frames_seen);
    Fx3StreamDemuxer demuxer;
    demuxer.IngestChunk(ByteSpan{raw_f2.data(), raw_f2.size()}, Clock::now(), clean_sink);
    demuxer.FinishStream();

    // Write clean_data in non-frame-aligned 777-byte slices (DAQ-12), calling FlushChunk mid-run.
    std::size_t off = 0;
    std::uint64_t chunk_mono = 1001000000ULL;
    std::size_t slice_idx = 0;
    while (off < clean_data.size()) {
      const std::size_t step = std::min(std::size_t{777}, clean_data.size() - off);
      if (!writer.WriteDataChunk(ByteSpan{clean_data.data() + off, step}, chunk_mono)) {
        std::cerr << "WriteDataChunk failed\n";
        std::remove(tmp_mcap.c_str());
        return EXIT_FAILURE;
      }
      if (++slice_idx == 25) {
        if (!writer.FlushChunk()) {
          std::cerr << "FlushChunk failed\n";
          std::remove(tmp_mcap.c_str());
          return EXIT_FAILURE;
        }
      }
      off += step;
      chunk_mono += 50000ULL;
    }

    if (!writer.SealSegment(chunk_mono)) {
      std::cerr << "SealSegment failed\n";
      std::remove(tmp_mcap.c_str());
      return EXIT_FAILURE;
    }
    incremental_sha256 = writer.sealed_sha256();
    incremental_stored_bytes = writer.stored_bytes();
  }

  const std::vector<std::byte> mcap_bytes = ReadFileBytes(tmp_mcap);
  std::remove(tmp_mcap.c_str());
  if (mcap_bytes.empty()) {
    std::cerr << "failed to read written MCAP file\n";
    return EXIT_FAILURE;
  }

  // Verify incremental SHA-256 and stored_bytes computed in PosixSyncFileWriter::handleWrite()
  // match an independent full-file SHA-256 over the on-disk MCAP bytes.
  {
    muon::daq::Sha256Hasher full_hasher;
    full_hasher.Update(mcap_bytes.data(), mcap_bytes.size());
    const std::string expected_sha256 = full_hasher.FinalHex();
    if (incremental_stored_bytes != mcap_bytes.size() ||
        incremental_sha256 != expected_sha256 || incremental_sha256.size() != 64U) {
      std::cerr << "incremental SHA-256 mismatch: got=" << incremental_sha256
                << " expected=" << expected_sha256
                << " stored_bytes=" << incremental_stored_bytes
                << " file_bytes=" << mcap_bytes.size() << "\n";
      return EXIT_FAILURE;
    }
  }

  // Verify Zstd compression actually compressed the cosmic raw data.
  if (mcap_bytes.size() >= clean_data.size()) {
    std::cerr << "expected Zstd MCAP (" << mcap_bytes.size()
              << " B) to be smaller than raw payload (" << clean_data.size() << " B)\n";
    return EXIT_FAILURE;
  }

  // 2. Replay MCAP and verify byte-exact data, /daq/parse_diag, status separation, provenance & clock.
  ReplayCollector replayed;
  const RawSegmentSummary sum = McapRawSegmentReader::ReplayBytes(
      ByteSpan{mcap_bytes.data(), mcap_bytes.size()}, replayed);
  if (!sum.is_mcap_container || !sum.cleanly_sealed || sum.truncated_tail ||
      sum.crc_errors != 0 || sum.status_records != 3 || sum.clock_records != 2 ||
      sum.parse_diag_records != 3 || sum.attachment_records != 1 ||
      replayed.diag_records.size() != 3 || replayed.attachments.size() != 1 ||
      replayed.attachments[0].name != muon::daq::kMcapAttachmentTriggerThresholdConfig ||
      replayed.attachments[0].media_type != "application/json" ||
      replayed.attachments[0].payload != expected_trigger_cfg_attachment ||
      replayed.data_bytes != clean_data ||
      replayed.header.find("format_id=mcap.v1") == std::string::npos ||
      replayed.header.find("run_id=run-20261204-mcap-001") == std::string::npos ||
      replayed.header.find("boot_id=6f1a2b3c-boot-test") == std::string::npos ||
      replayed.header.find("campaign_id=camp-shentie3-2026") == std::string::npos ||
      replayed.header.find("run_type=cosmic") == std::string::npos ||
      replayed.header.find(
          "trigger_threshold_config_sha256=fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210") ==
          std::string::npos) {
    std::cerr << "MCAP roundtrip verification failed\n";
    return EXIT_FAILURE;
  }
  if (unwrapper.wrap_count() != 1 ||
      replayed.clock_records[1].source_ticks <= replayed.clock_records[0].source_ticks) {
    std::cerr << "DAQ-5 WrappingTickUnwrapper32 failed to unwrap 32-bit rollover\n";
    return EXIT_FAILURE;
  }

  // 3. Simulate abrupt power loss mid-segment after 1 Hz FlushChunk() (no SealSegment / footer).
  std::ostringstream crash_stream(std::ios::binary);
  std::size_t committed_chunk1_size = 0;
  {
    McapSegmentOptions crash_opts{};
    crash_opts.compression = McapCompressionMode::kZstd;
    crash_opts.chunk_size_bytes = 256U * 1024U;
    McapRawSegmentWriter crash_writer(crash_stream, crash_opts);
    const RunProvenance prov = MakeTestProvenance();
    if (!crash_writer.BeginSegment(prov, prov.started_at.mono_ns)) {
      std::cerr << "crash BeginSegment failed\n";
      return EXIT_FAILURE;
    }
    const std::size_t half = clean_data.size() / 2;
    if (!crash_writer.WriteDataChunk(ByteSpan{clean_data.data(), half}, 2000000000ULL) ||
        !crash_writer.FlushChunk()) {
      std::cerr << "crash FlushChunk 1 failed\n";
      return EXIT_FAILURE;
    }
    committed_chunk1_size = crash_stream.str().size();
    // Write a second chunk and flush it, then simulate mid-chunk-2 truncation on power cut.
    if (!crash_writer.WriteDataChunk(
            ByteSpan{clean_data.data() + half, clean_data.size() - half}, 2001000000ULL) ||
        !crash_writer.FlushChunk()) {
      std::cerr << "crash FlushChunk 2 failed\n";
      return EXIT_FAILURE;
    }
  }
  const std::string unsealed = crash_stream.str();
  const std::size_t mid_chunk2_cut =
      committed_chunk1_size + (unsealed.size() - committed_chunk1_size) / 2;
  ReplayCollector crash_replayed;
  const RawSegmentSummary crash_sum = McapRawSegmentReader::ReplayBytes(
      ByteSpan{reinterpret_cast<const std::byte*>(unsealed.data()), mid_chunk2_cut},
      crash_replayed);
  if (!crash_sum.is_mcap_container || crash_sum.cleanly_sealed || !crash_sum.truncated_tail ||
      crash_sum.crc_errors != 0 || crash_sum.data_chunks != 1 ||
      crash_replayed.data_bytes.size() != clean_data.size() / 2) {
    std::cerr << "power-cut unsealed MCAP tail recovery failed (chunks=" << crash_sum.data_chunks
              << ", crc_errors=" << crash_sum.crc_errors << ")\n";
    return EXIT_FAILURE;
  }

  // 4. Verify mandatory onChunk CRC-32 guardrail catches a 1-bit flip inside an uncompressed chunk.
  std::ostringstream crc_stream(std::ios::binary);
  {
    McapSegmentOptions raw_opts{};
    raw_opts.compression = McapCompressionMode::kNone;
    raw_opts.chunk_size_bytes = 64U * 1024U;
    McapRawSegmentWriter w(crc_stream, raw_opts);
    const RunProvenance prov = MakeTestProvenance();
    if (!w.BeginSegment(prov, prov.started_at.mono_ns) ||
        !w.WriteDataChunk(ByteSpan{clean_data.data(), 2048}, 3000000000ULL) ||
        !w.SealSegment(3001000000ULL)) {
      std::cerr << "CRC test writer failed\n";
      return EXIT_FAILURE;
    }
  }
  std::string corrupted = crc_stream.str();
  // Flip one bit inside the first data payload bytes (located well inside the chunk).
  const std::size_t flip_pos = corrupted.size() / 2;
  corrupted[flip_pos] = static_cast<char>(static_cast<unsigned char>(corrupted[flip_pos]) ^ 0x01U);
  ReplayCollector corrupt_replayed;
  const RawSegmentSummary corrupt_sum = McapRawSegmentReader::ReplayBytes(
      ByteSpan{reinterpret_cast<const std::byte*>(corrupted.data()), corrupted.size()},
      corrupt_replayed);
  if (corrupt_sum.crc_errors == 0 || corrupt_sum.cleanly_sealed) {
    std::cerr << "onChunk CRC-32 guardrail failed to detect 1-bit flip corruption\n";
    return EXIT_FAILURE;
  }

  // 5. Verify transparent legacy bare .dat auto-detection through McapRawSegmentReader.
  ReplayCollector legacy_replayed;
  const RawSegmentSummary legacy_sum =
      McapRawSegmentReader::ReplayBytes(ByteSpan{raw_f2.data(), raw_f2.size()}, legacy_replayed);
  if (legacy_sum.is_mcap_container || !legacy_sum.cleanly_sealed ||
      legacy_sum.crc_errors != 0 || legacy_replayed.data_bytes != clean_data ||
      legacy_replayed.status_frames.size() != 3) {
    std::cerr << "legacy .dat fallback replay failed\n";
    return EXIT_FAILURE;
  }

  std::cout << "raw_segment_roundtrip ok (mcap_bytes=" << mcap_bytes.size()
            << ", raw_bytes=" << sum.total_raw_bytes
            << ", diag_records=" << sum.parse_diag_records << ")\n";
  return EXIT_SUCCESS;
}
