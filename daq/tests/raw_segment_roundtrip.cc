#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "muon/daq/hardware/fx3_stream_demuxer.hh"
#include "muon/daq/persistence/raw_segment.hh"
#include "muon/daq/types/time.hh"

namespace {

using muon::daq::ByteSpan;
using muon::daq::Clock;
using muon::daq::ClockCorrelationRecord;
using muon::daq::DemuxFrameMeta;
using muon::daq::Fx3StreamDemuxer;
using muon::daq::IDemuxSink;
using muon::daq::IRawSegmentSink;
using muon::daq::RawSegmentReader;
using muon::daq::RawSegmentSummary;
using muon::daq::RawSegmentWriter;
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

struct ReplayCollector final : IRawSegmentSink {
  std::string header;
  std::vector<std::byte> data_bytes;
  std::vector<std::array<std::uint8_t, 4>> status_frames;
  std::vector<ClockCorrelationRecord> clock_records;

  void OnSegmentHeader(std::string_view metadata) override { header = std::string(metadata); }

  void OnRawDataChunk(ByteSpan bytes,
                      std::uint64_t,
                      std::uint16_t,
                      std::uint16_t,
                      std::uint16_t) override {
    data_bytes.insert(data_bytes.end(), bytes.data, bytes.data + bytes.size);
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
};

}  // namespace

int main() {
  const std::string f2_path =
      std::string(MUON_DAQ_TESTS_SOURCE_DIR) + "/fixtures/f2_cosmic_midstatus_t0.dat";
  const std::vector<std::byte> raw_f2 = ReadFileBytes(f2_path);
  if (raw_f2.empty()) {
    std::cerr << "failed to read " << f2_path << "\n";
    return EXIT_FAILURE;
  }

  // 1. Demux F2 T0 stream into RawSegmentWriter using intentionally non-frame-aligned
  //    data chunks (777 B slices, DAQ-12) + separated status log (DAQ-10) + provenance &
  //    ClockCorrelation records (DAQ-4, DAQ-5).
  std::ostringstream seg_stream(std::ios::binary);
  RawSegmentWriter writer(seg_stream);

  RunProvenance prov{};
  prov.run_id = "run-20261203-001";
  prov.target_id = "fx3/gen1";
  prov.device_id = "dcm-0";
  prov.boot_id = "6f1a2b3c-boot-test";
  prov.core_git_sha = "ac6b975";
  prov.conditions_snapshot_id = "cond-150test-v1";
  prov.conditions_content_sha256 =
      "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
  prov.started_at.utc_ns = 1796280000000000000ULL;
  prov.started_at.mono_ns = 1000000000ULL;
  prov.started_at.boot_id = prov.boot_id;
  prov.started_at.uncertainty_ns = 5000000U;
  prov.started_at.sync_state = SyncState::kSyncedNtp;

  if (!writer.BeginSegment(prov, prov.started_at.mono_ns)) {
    std::cerr << "BeginSegment failed\n";
    return EXIT_FAILURE;
  }

  struct DemuxToCleanBuffer final : IDemuxSink {
    RawSegmentWriter& seg_writer;
    std::vector<std::byte> clean_data;
    std::uint64_t mono_ns{1000000000ULL};
    WrappingTickUnwrapper32 unwrapper;
    std::size_t frames_seen{0};

    explicit DemuxToCleanBuffer(RawSegmentWriter& w) : seg_writer(w) {}

    void OnControlStatusBytes(ByteSpan frame, TimePoint) override {
      mono_ns += 1000ULL;
      seg_writer.WriteStatusRecord(frame, mono_ns);
    }

    void OnAcquisitionFrame(ByteSpan frame, const DemuxFrameMeta& meta, TimePoint) override {
      clean_data.insert(clean_data.end(), frame.data, frame.data + frame.size);
      const std::uint64_t unwrapped = unwrapper.Unwrap(meta.device_timestamp_ticks);
      ++frames_seen;
      if (frames_seen == 1 || frames_seen == 150) {
        ClockCorrelationRecord cc{};
        cc.source_ticks = unwrapped;
        cc.tick_period_ns = 8;
        cc.wrap_bits = 32;
        cc.utc_ns = 1796280000000000000ULL + frames_seen * 100000ULL;
        cc.mono_ns = mono_ns + frames_seen * 100000ULL;
        cc.uncertainty_ns = 5000000U;
        cc.sync_state = SyncState::kSyncedNtp;
        seg_writer.WriteClockCorrelation(cc);
      }
    }
  };

  DemuxToCleanBuffer clean_sink(writer);
  {
    Fx3StreamDemuxer demuxer;
    demuxer.IngestChunk(ByteSpan{raw_f2.data(), raw_f2.size()}, Clock::now(), clean_sink);
    demuxer.FinishStream();
  }

  // Write clean_data in non-frame-aligned 777-byte slices (DAQ-12).
  std::size_t off = 0;
  std::uint64_t chunk_mono = 1001000000ULL;
  while (off < clean_sink.clean_data.size()) {
    const std::size_t step = std::min(std::size_t{777}, clean_sink.clean_data.size() - off);
    if (!writer.WriteDataChunk(
            ByteSpan{clean_sink.clean_data.data() + off, step}, chunk_mono)) {
      std::cerr << "WriteDataChunk failed\n";
      return EXIT_FAILURE;
    }
    off += step;
    chunk_mono += 50000ULL;
  }
  if (!writer.SealSegment(chunk_mono)) {
    std::cerr << "SealSegment failed\n";
    return EXIT_FAILURE;
  }

  const std::string seg_str = seg_stream.str();
  const ByteSpan seg_span{reinterpret_cast<const std::byte*>(seg_str.data()), seg_str.size()};

  // 2. Replay .rawseg and verify byte-exact data, status separation, provenance & clock records.
  ReplayCollector replayed;
  const RawSegmentSummary sum = RawSegmentReader::ReplayBytes(seg_span, replayed);
  if (!sum.is_rawseg_container || !sum.cleanly_sealed || sum.truncated_tail ||
      sum.crc_errors != 0 || sum.status_records != 1 || sum.clock_records != 2 ||
      replayed.data_bytes != clean_sink.clean_data ||
      replayed.header.find("run_id=run-20261203-001") == std::string::npos ||
      replayed.header.find("boot_id=6f1a2b3c-boot-test") == std::string::npos) {
    std::cerr << ".rawseg roundtrip verification failed\n";
    return EXIT_FAILURE;
  }
  // Verify F2's 32-bit device_timestamp wrap was unwrapped monotonically across the 2 correlations.
  if (clean_sink.unwrapper.wrap_count() != 1 ||
      replayed.clock_records[1].source_ticks <= replayed.clock_records[0].source_ticks) {
    std::cerr << "DAQ-5 WrappingTickUnwrapper32 failed to unwrap 32-bit rollover\n";
    return EXIT_FAILURE;
  }

  // 3. Simulate abrupt power loss mid-segment (drop footer + last 19 bytes of final data chunk).
  const std::size_t cut_size = seg_str.size() - (32U + 24U) - 19U;
  ReplayCollector crash_replayed;
  const RawSegmentSummary crash_sum = RawSegmentReader::ReplayBytes(
      ByteSpan{reinterpret_cast<const std::byte*>(seg_str.data()), cut_size}, crash_replayed);
  if (!crash_sum.is_rawseg_container || crash_sum.cleanly_sealed || !crash_sum.truncated_tail ||
      crash_sum.crc_errors != 0 || crash_sum.data_chunks + 1 != sum.data_chunks) {
    std::cerr << "power-cut truncated tail recovery failed\n";
    return EXIT_FAILURE;
  }

  // 4. Verify transparent legacy bare .dat auto-detection through RawSegmentReader.
  ReplayCollector legacy_replayed;
  const RawSegmentSummary legacy_sum =
      RawSegmentReader::ReplayBytes(ByteSpan{raw_f2.data(), raw_f2.size()}, legacy_replayed);
  if (legacy_sum.is_rawseg_container || !legacy_sum.cleanly_sealed ||
      legacy_sum.crc_errors != 0 || legacy_replayed.data_bytes != clean_sink.clean_data ||
      legacy_replayed.status_frames.size() != 1) {
    std::cerr << "legacy .dat fallback replay failed\n";
    return EXIT_FAILURE;
  }

  std::cout << "raw_segment_roundtrip ok (chunks=" << sum.data_chunks
            << ", raw_bytes=" << sum.total_raw_bytes << ")\n";
  return EXIT_SUCCESS;
}
