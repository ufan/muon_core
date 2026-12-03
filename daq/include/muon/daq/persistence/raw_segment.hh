#pragma once

#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <string>
#include <vector>

#include "muon/daq/types/common.hh"
#include "muon/daq/types/time.hh"

namespace muon::daq {

// Binary constants defined by core/contracts/science/persistence/raw_segment_format.yaml.
inline constexpr char kRawSegFilePreamble[8] = {'M', 'R', 'A', 'W', 'S', 'E', 'G', '1'};
inline constexpr std::size_t kRawSegFilePreambleBytes = 8;
inline constexpr std::size_t kRawSegRecordHeaderBytes = 32;
inline constexpr std::uint32_t kRawSegRecordMagicLe = 0x4753524DU;  // "MRSG"

enum class RawSegRecordType : std::uint8_t {
  kSegmentHeader = 1,
  kRawDataChunk = 2,
  kStatusLogRecord = 3,
  kClockCorrelation = 4,
  kSegmentFooter = 5,
};

enum class RawSegCodec : std::uint8_t {
  kNone = 0,
  kZstd = 1,
};

enum RawSegFlags : std::uint16_t {
  kRawSegFlagNone = 0,
  kRawSegFlagStartsOnFrameBoundary = 1U << 0U,
  kRawSegFlagEndsOnFrameBoundary = 1U << 1U,
};

struct RunProvenance {
  std::string run_id;
  std::string target_id{"fx3/gen1"};
  std::string device_id;
  std::string boot_id;
  std::string core_git_sha;
  std::string conditions_snapshot_id;
  std::string conditions_content_sha256;
  HostTimestamp started_at{};
};

struct RawSegmentSummary {
  bool is_rawseg_container{false};
  bool cleanly_sealed{false};
  bool truncated_tail{false};
  std::uint64_t data_chunks{0};
  std::uint64_t total_raw_bytes{0};
  std::uint32_t status_records{0};
  std::uint32_t clock_records{0};
  std::uint64_t crc_errors{0};
  std::string header_metadata{};
};

class IRawSegmentSink {
 public:
  virtual ~IRawSegmentSink() = default;
  virtual void OnSegmentHeader(std::string_view metadata) = 0;
  virtual void OnRawDataChunk(ByteSpan bytes,
                              std::uint64_t host_mono_ns,
                              std::uint16_t first_frame_index,
                              std::uint16_t frame_count,
                              std::uint16_t flags) = 0;
  virtual void OnStatusRecord(ByteSpan bytes, std::uint64_t host_mono_ns) = 0;
  virtual void OnClockCorrelation(const ClockCorrelationRecord& record) = 0;
};

class IRawSegmentWriter {
 public:
  virtual ~IRawSegmentWriter() = default;
  virtual bool BeginSegment(const RunProvenance& provenance, std::uint64_t host_mono_ns) = 0;
  virtual bool WriteDataChunk(ByteSpan bytes,
                              std::uint64_t host_mono_ns,
                              std::uint16_t first_frame_index = 0,
                              std::uint16_t frame_count = 0,
                              std::uint16_t flags = kRawSegFlagNone) = 0;
  virtual bool WriteStatusRecord(ByteSpan bytes, std::uint64_t host_mono_ns) = 0;
  virtual bool WriteClockCorrelation(const ClockCorrelationRecord& record) = 0;
  virtual bool SealSegment(std::uint64_t host_mono_ns) = 0;
};

// Stream-backed writer for muon.rawseg.v1 (daq:FR-004, DAQ-2, DAQ-4, DAQ-10..12).
class RawSegmentWriter final : public IRawSegmentWriter {
 public:
  explicit RawSegmentWriter(std::ostream& out) noexcept : out_(out) {}

  bool BeginSegment(const RunProvenance& provenance, std::uint64_t host_mono_ns) override;
  bool WriteDataChunk(ByteSpan bytes,
                      std::uint64_t host_mono_ns,
                      std::uint16_t first_frame_index = 0,
                      std::uint16_t frame_count = 0,
                      std::uint16_t flags = kRawSegFlagNone) override;
  bool WriteStatusRecord(ByteSpan bytes, std::uint64_t host_mono_ns) override;
  bool WriteClockCorrelation(const ClockCorrelationRecord& record) override;
  bool SealSegment(std::uint64_t host_mono_ns) override;

  [[nodiscard]] std::uint64_t data_chunks() const noexcept { return data_chunks_; }
  [[nodiscard]] std::uint64_t total_raw_bytes() const noexcept { return total_raw_bytes_; }

 private:
  bool WriteRecord(RawSegRecordType type,
                   RawSegCodec codec,
                   std::uint16_t flags,
                   ByteSpan payload,
                   std::uint32_t uncompressed_bytes,
                   std::uint64_t host_mono_ns,
                   std::uint16_t first_frame_index,
                   std::uint16_t frame_count);

  std::ostream& out_;
  bool started_{false};
  bool sealed_{false};
  std::uint64_t data_chunks_{0};
  std::uint64_t total_raw_bytes_{0};
  std::uint32_t status_records_{0};
  std::uint32_t clock_records_{0};
};

// Reader supporting both muon.rawseg.v1 (.rawseg) and legacy bare FX3 .dat streams (daq:FR-005).
class RawSegmentReader {
 public:
  [[nodiscard]] static RawSegmentSummary ReplayBytes(ByteSpan input, IRawSegmentSink& sink);
};

}  // namespace muon::daq
