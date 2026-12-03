#include "muon/daq/persistence/raw_segment.hh"

#include <array>
#include <cstring>
#include <ostream>
#include <sstream>

#include "muon/daq/hardware/fx3_protocol.hh"
#include "muon/daq/hardware/fx3_stream_demuxer.hh"

namespace muon::daq {

namespace {

inline void PutLe16(std::byte* dst, std::uint16_t v) noexcept {
  dst[0] = static_cast<std::byte>(v & 0xFFU);
  dst[1] = static_cast<std::byte>((v >> 8U) & 0xFFU);
}

inline void PutLe32(std::byte* dst, std::uint32_t v) noexcept {
  dst[0] = static_cast<std::byte>(v & 0xFFU);
  dst[1] = static_cast<std::byte>((v >> 8U) & 0xFFU);
  dst[2] = static_cast<std::byte>((v >> 16U) & 0xFFU);
  dst[3] = static_cast<std::byte>((v >> 24U) & 0xFFU);
}

inline void PutLe64(std::byte* dst, std::uint64_t v) noexcept {
  for (std::size_t i = 0; i < 8; ++i) {
    dst[i] = static_cast<std::byte>((v >> (8U * i)) & 0xFFU);
  }
}

[[nodiscard]] inline std::uint16_t GetLe16(const std::byte* src) noexcept {
  return static_cast<std::uint16_t>(
      static_cast<std::uint16_t>(static_cast<std::uint8_t>(src[0])) |
      (static_cast<std::uint16_t>(static_cast<std::uint8_t>(src[1])) << 8U));
}

[[nodiscard]] inline std::uint32_t GetLe32(const std::byte* src) noexcept {
  return static_cast<std::uint32_t>(static_cast<std::uint8_t>(src[0])) |
         (static_cast<std::uint32_t>(static_cast<std::uint8_t>(src[1])) << 8U) |
         (static_cast<std::uint32_t>(static_cast<std::uint8_t>(src[2])) << 16U) |
         (static_cast<std::uint32_t>(static_cast<std::uint8_t>(src[3])) << 24U);
}

[[nodiscard]] inline std::uint64_t GetLe64(const std::byte* src) noexcept {
  std::uint64_t out = 0;
  for (std::size_t i = 0; i < 8; ++i) {
    out |= static_cast<std::uint64_t>(static_cast<std::uint8_t>(src[i])) << (8U * i);
  }
  return out;
}

std::string EncodeProvenancePayload(const RunProvenance& p) {
  std::ostringstream oss;
  oss << "format=muon.rawseg.v1\n"
      << "run_id=" << p.run_id << "\n"
      << "target=" << p.target_id << "\n"
      << "device_id=" << p.device_id << "\n"
      << "boot_id=" << p.boot_id << "\n"
      << "core_git_sha=" << p.core_git_sha << "\n"
      << "conditions_snapshot_id=" << p.conditions_snapshot_id << "\n"
      << "conditions_content_sha256=" << p.conditions_content_sha256 << "\n"
      << "started_utc_ns=" << p.started_at.utc_ns << "\n"
      << "started_mono_ns=" << p.started_at.mono_ns << "\n"
      << "started_sync_state=" << static_cast<std::uint32_t>(p.started_at.sync_state) << "\n";
  return oss.str();
}

}  // namespace

bool RawSegmentWriter::WriteRecord(RawSegRecordType type,
                                   RawSegCodec codec,
                                   std::uint16_t flags,
                                   ByteSpan payload,
                                   std::uint32_t uncompressed_bytes,
                                   std::uint64_t host_mono_ns,
                                   std::uint16_t first_frame_index,
                                   std::uint16_t frame_count) {
  std::array<std::byte, kRawSegRecordHeaderBytes> hdr{};
  PutLe32(hdr.data() + 0, kRawSegRecordMagicLe);
  hdr[4] = static_cast<std::byte>(type);
  hdr[5] = static_cast<std::byte>(codec);
  PutLe16(hdr.data() + 6, flags);
  PutLe32(hdr.data() + 8, static_cast<std::uint32_t>(payload.size));
  PutLe32(hdr.data() + 12, uncompressed_bytes);
  PutLe64(hdr.data() + 16, host_mono_ns);
  PutLe16(hdr.data() + 24, first_frame_index);
  PutLe16(hdr.data() + 26, frame_count);
  PutLe32(hdr.data() + 28, ComputeCrc32Mpeg2(payload));

  out_.write(reinterpret_cast<const char*>(hdr.data()),
             static_cast<std::streamsize>(hdr.size()));
  if (payload.size > 0) {
    out_.write(reinterpret_cast<const char*>(payload.data),
               static_cast<std::streamsize>(payload.size));
  }
  return static_cast<bool>(out_);
}

bool RawSegmentWriter::BeginSegment(const RunProvenance& provenance, std::uint64_t host_mono_ns) {
  if (started_) {
    return false;
  }
  out_.write(kRawSegFilePreamble, static_cast<std::streamsize>(kRawSegFilePreambleBytes));
  if (!out_) {
    return false;
  }
  const std::string meta = EncodeProvenancePayload(provenance);
  const ByteSpan span{reinterpret_cast<const std::byte*>(meta.data()), meta.size()};
  if (!WriteRecord(RawSegRecordType::kSegmentHeader,
                   RawSegCodec::kNone,
                   kRawSegFlagNone,
                   span,
                   static_cast<std::uint32_t>(meta.size()),
                   host_mono_ns,
                   0,
                   0)) {
    return false;
  }
  started_ = true;
  return true;
}

bool RawSegmentWriter::WriteDataChunk(ByteSpan bytes,
                                      std::uint64_t host_mono_ns,
                                      std::uint16_t first_frame_index,
                                      std::uint16_t frame_count,
                                      std::uint16_t flags) {
  if (!started_ || sealed_) {
    return false;
  }
  if (!WriteRecord(RawSegRecordType::kRawDataChunk,
                   RawSegCodec::kNone,
                   flags,
                   bytes,
                   static_cast<std::uint32_t>(bytes.size),
                   host_mono_ns,
                   first_frame_index,
                   frame_count)) {
    return false;
  }
  ++data_chunks_;
  total_raw_bytes_ += bytes.size;
  return true;
}

bool RawSegmentWriter::WriteStatusRecord(ByteSpan bytes, std::uint64_t host_mono_ns) {
  if (!started_ || sealed_) {
    return false;
  }
  if (!WriteRecord(RawSegRecordType::kStatusLogRecord,
                   RawSegCodec::kNone,
                   kRawSegFlagNone,
                   bytes,
                   static_cast<std::uint32_t>(bytes.size),
                   host_mono_ns,
                   0,
                   0)) {
    return false;
  }
  ++status_records_;
  return true;
}

bool RawSegmentWriter::WriteClockCorrelation(const ClockCorrelationRecord& record) {
  if (!started_ || sealed_) {
    return false;
  }
  std::array<std::byte, 40> buf{};
  PutLe64(buf.data() + 0, record.source_ticks);
  PutLe32(buf.data() + 8, record.tick_period_ns);
  PutLe32(buf.data() + 12, record.wrap_bits);
  PutLe64(buf.data() + 16, record.utc_ns);
  PutLe64(buf.data() + 24, record.mono_ns);
  PutLe32(buf.data() + 32, record.uncertainty_ns);
  PutLe32(buf.data() + 36, static_cast<std::uint32_t>(record.sync_state));

  if (!WriteRecord(RawSegRecordType::kClockCorrelation,
                   RawSegCodec::kNone,
                   kRawSegFlagNone,
                   ByteSpan{buf.data(), buf.size()},
                   static_cast<std::uint32_t>(buf.size()),
                   record.mono_ns,
                   0,
                   0)) {
    return false;
  }
  ++clock_records_;
  return true;
}

bool RawSegmentWriter::SealSegment(std::uint64_t host_mono_ns) {
  if (!started_ || sealed_) {
    return false;
  }
  std::array<std::byte, 24> footer{};
  PutLe64(footer.data() + 0, data_chunks_);
  PutLe64(footer.data() + 8, total_raw_bytes_);
  PutLe32(footer.data() + 16, status_records_);
  PutLe32(footer.data() + 20, clock_records_);

  if (!WriteRecord(RawSegRecordType::kSegmentFooter,
                   RawSegCodec::kNone,
                   kRawSegFlagNone,
                   ByteSpan{footer.data(), footer.size()},
                   static_cast<std::uint32_t>(footer.size()),
                   host_mono_ns,
                   0,
                   0)) {
    return false;
  }
  out_.flush();
  sealed_ = static_cast<bool>(out_);
  return sealed_;
}

RawSegmentSummary RawSegmentReader::ReplayBytes(ByteSpan input, IRawSegmentSink& sink) {
  RawSegmentSummary summary{};
  if (input.data == nullptr || input.size == 0) {
    return summary;
  }

  // Auto-detect muon.rawseg.v1 preamble vs legacy bare FX3 .dat stream.
  const bool has_preamble =
      (input.size >= kRawSegFilePreambleBytes) &&
      (std::memcmp(input.data, kRawSegFilePreamble, kRawSegFilePreambleBytes) == 0);

  if (!has_preamble) {
    struct LegacyDemuxAdapter final : IDemuxSink {
      IRawSegmentSink& target;
      RawSegmentSummary& sum;
      explicit LegacyDemuxAdapter(IRawSegmentSink& t, RawSegmentSummary& s) : target(t), sum(s) {}

      void OnControlStatusBytes(ByteSpan frame, TimePoint) override {
        ++sum.status_records;
        target.OnStatusRecord(frame, 0);
      }

      void OnAcquisitionFrame(ByteSpan frame, const DemuxFrameMeta& meta, TimePoint) override {
        ++sum.data_chunks;
        sum.total_raw_bytes += frame.size;
        target.OnRawDataChunk(frame,
                              0,
                              meta.frame_index,
                              1,
                              kRawSegFlagStartsOnFrameBoundary | kRawSegFlagEndsOnFrameBoundary);
      }
    };

    LegacyDemuxAdapter adapter(sink, summary);
    Fx3StreamDemuxer demuxer;
    demuxer.IngestChunk(input, Clock::now(), adapter);
    demuxer.FinishStream();
    summary.crc_errors = demuxer.stats().crc_errors;
    summary.truncated_tail = (demuxer.stats().truncated_tail_errors > 0);
    summary.cleanly_sealed = !summary.truncated_tail;
    return summary;
  }

  summary.is_rawseg_container = true;
  std::size_t pos = kRawSegFilePreambleBytes;
  while (pos < input.size) {
    if (pos + kRawSegRecordHeaderBytes > input.size) {
      summary.truncated_tail = true;
      break;
    }
    const std::byte* hdr = input.data + pos;
    const std::uint32_t magic = GetLe32(hdr + 0);
    if (magic != kRawSegRecordMagicLe) {
      summary.truncated_tail = true;
      break;
    }
    const auto rec_type = static_cast<RawSegRecordType>(static_cast<std::uint8_t>(hdr[4]));
    const auto codec = static_cast<RawSegCodec>(static_cast<std::uint8_t>(hdr[5]));
    const std::uint16_t flags = GetLe16(hdr + 6);
    const std::uint32_t payload_bytes = GetLe32(hdr + 8);
    const std::uint64_t host_mono_ns = GetLe64(hdr + 16);
    const std::uint16_t first_frame_idx = GetLe16(hdr + 24);
    const std::uint16_t frame_count = GetLe16(hdr + 26);
    const std::uint32_t expected_crc = GetLe32(hdr + 28);

    if (pos + kRawSegRecordHeaderBytes + payload_bytes > input.size) {
      summary.truncated_tail = true;
      break;
    }

    const ByteSpan payload{hdr + kRawSegRecordHeaderBytes, payload_bytes};
    if (ComputeCrc32Mpeg2(payload) != expected_crc || codec != RawSegCodec::kNone) {
      ++summary.crc_errors;
      pos += kRawSegRecordHeaderBytes + payload_bytes;
      continue;
    }

    switch (rec_type) {
      case RawSegRecordType::kSegmentHeader:
        summary.header_metadata.assign(reinterpret_cast<const char*>(payload.data), payload.size);
        sink.OnSegmentHeader(summary.header_metadata);
        break;
      case RawSegRecordType::kRawDataChunk:
        ++summary.data_chunks;
        summary.total_raw_bytes += payload.size;
        sink.OnRawDataChunk(payload, host_mono_ns, first_frame_idx, frame_count, flags);
        break;
      case RawSegRecordType::kStatusLogRecord:
        ++summary.status_records;
        sink.OnStatusRecord(payload, host_mono_ns);
        break;
      case RawSegRecordType::kClockCorrelation:
        if (payload.size == 40U) {
          ClockCorrelationRecord cc{};
          cc.source_ticks = GetLe64(payload.data + 0);
          cc.tick_period_ns = GetLe32(payload.data + 8);
          cc.wrap_bits = GetLe32(payload.data + 12);
          cc.utc_ns = GetLe64(payload.data + 16);
          cc.mono_ns = GetLe64(payload.data + 24);
          cc.uncertainty_ns = GetLe32(payload.data + 32);
          cc.sync_state = static_cast<SyncState>(GetLe32(payload.data + 36));
          ++summary.clock_records;
          sink.OnClockCorrelation(cc);
        }
        break;
      case RawSegRecordType::kSegmentFooter:
        if (payload.size == 24U) {
          const std::uint64_t foot_chunks = GetLe64(payload.data + 0);
          const std::uint64_t foot_bytes = GetLe64(payload.data + 8);
          const std::uint32_t foot_status = GetLe32(payload.data + 16);
          const std::uint32_t foot_clock = GetLe32(payload.data + 20);
          if (foot_chunks == summary.data_chunks &&
              foot_bytes == summary.total_raw_bytes &&
              foot_status == summary.status_records &&
              foot_clock == summary.clock_records) {
            summary.cleanly_sealed = true;
          }
        }
        break;
    }

    pos += kRawSegRecordHeaderBytes + payload_bytes;
  }

  return summary;
}

}  // namespace muon::daq
