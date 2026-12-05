#pragma once

#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "muon/daq/types/common.hh"
#include "muon/daq/types/time.hh"

namespace muon::daq {

// Format identifiers defined by core/contracts/science/persistence/mcap_segment_profile.yaml.
inline constexpr std::string_view kMcapFormatId = "mcap.v1";
inline constexpr std::string_view kLegacyFx3FormatId = "legacy.fx3.dat";

inline constexpr std::string_view kMcapTopicRawFrames = "/daq/raw_frames";
inline constexpr std::string_view kMcapTopicParseDiag = "/daq/parse_diag";
inline constexpr std::string_view kMcapTopicStatusFrames = "/daq/status_frames";
inline constexpr std::string_view kMcapTopicClockCorr = "/daq/clock_corr";
inline constexpr std::string_view kMcapMetadataProvenance = "muon.run_provenance";
inline constexpr std::string_view kMcapAttachmentTriggerThresholdConfig =
    "muon.trigger_threshold_config";

enum RawSegFlags : std::uint16_t {
  kRawSegFlagNone = 0,
  kRawSegFlagStartsOnFrameBoundary = 1U << 0U,
  kRawSegFlagEndsOnFrameBoundary = 1U << 1U,
};

enum class McapCompressionMode : std::uint8_t {
  kNone = 0,
  kZstd = 1,
};

struct McapSegmentOptions {
  McapCompressionMode compression{McapCompressionMode::kZstd};
  std::uint64_t chunk_size_bytes{256U * 1024U};
  bool enable_fdatasync{true};
};

struct RunProvenance {
  std::string run_id;
  std::string target_id{"fx3/gen1"};
  std::string device_id;
  std::string boot_id;
  std::string core_git_sha;
  std::string conditions_snapshot_id;
  std::string conditions_content_sha256;
  std::string campaign_id;
  std::string run_type;
  std::string trigger_threshold_config_sha256;
  std::uint64_t threshold_epoch_id{0};
  HostTimestamp started_at{};
};

// Realtime inline parsing diagnostic record emitted on /daq/parse_diag
// (matches core/contracts/science/persistence/parse_diagnostics.schema.json).
struct ParseDiagnosticsRecord {
  std::uint16_t frame_index{0};
  std::uint32_t device_timestamp_ticks{0};
  std::uint64_t unwrapped_ticks{0};
  std::uint32_t byte_length{0};
  bool crc_ok{true};
  bool sync_ok{true};
  std::uint32_t chip_frame_count{0};
  std::uint32_t hit_count{0};
  std::uint16_t temp_raw{0};
  std::uint16_t vt_raw{0};
  std::uint16_t sr_raw{0};
  std::uint16_t cr0_raw{0};
  std::uint16_t cr1_raw{0};
  std::uint32_t error_flags{0};
  std::uint64_t observed_at_mono_ns{0};
};

struct RawSegmentSummary {
  bool is_mcap_container{false};
  bool cleanly_sealed{false};
  bool truncated_tail{false};
  std::uint64_t data_chunks{0};
  std::uint64_t total_raw_bytes{0};
  std::uint64_t parse_diag_records{0};
  std::uint32_t status_records{0};
  std::uint32_t clock_records{0};
  std::uint32_t attachment_records{0};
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
  virtual void OnParseDiagnostics(const ParseDiagnosticsRecord&) {}
  virtual void OnAttachment(std::string_view /*name*/,
                            std::string_view /*media_type*/,
                            ByteSpan /*payload*/) {}
  // Optional early-cancellation hook checked by streaming readers between records/chunks.
  [[nodiscard]] virtual bool ShouldStop() const noexcept { return false; }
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
  virtual bool WriteParseDiagnostics(const ParseDiagnosticsRecord& diag) = 0;
  virtual bool WriteStatusRecord(ByteSpan bytes, std::uint64_t host_mono_ns) = 0;
  virtual bool WriteClockCorrelation(const ClockCorrelationRecord& record) = 0;
  virtual bool WriteAttachment(std::string_view /*name*/,
                               std::string_view /*media_type*/,
                               ByteSpan /*payload*/,
                               std::uint64_t /*host_mono_ns*/) {
    return false;
  }
  // Closes active MCAP chunk and flushes/fdatasyncs underlying sink (1 Hz durability guardrail).
  virtual bool FlushChunk() = 0;
  virtual bool SealSegment(std::uint64_t host_mono_ns) = 0;
};

// Multi-channel Foxglove MCAP writer (mcap.v1, DAQ-2 approved, daq:ADR-010).
// Supports both POSIX file-path persistence (with ::fdatasync) and std::ostream targets.
class McapRawSegmentWriter final : public IRawSegmentWriter {
 public:
  explicit McapRawSegmentWriter(std::ostream& out, McapSegmentOptions options = {});
  explicit McapRawSegmentWriter(std::string file_path, McapSegmentOptions options = {});
  ~McapRawSegmentWriter() override;

  McapRawSegmentWriter(const McapRawSegmentWriter&) = delete;
  McapRawSegmentWriter& operator=(const McapRawSegmentWriter&) = delete;

  bool BeginSegment(const RunProvenance& provenance, std::uint64_t host_mono_ns) override;
  bool WriteDataChunk(ByteSpan bytes,
                      std::uint64_t host_mono_ns,
                      std::uint16_t first_frame_index = 0,
                      std::uint16_t frame_count = 0,
                      std::uint16_t flags = kRawSegFlagNone) override;
  bool WriteParseDiagnostics(const ParseDiagnosticsRecord& diag) override;
  bool WriteStatusRecord(ByteSpan bytes, std::uint64_t host_mono_ns) override;
  bool WriteClockCorrelation(const ClockCorrelationRecord& record) override;
  bool WriteAttachment(std::string_view name,
                       std::string_view media_type,
                       ByteSpan payload,
                       std::uint64_t host_mono_ns) override;
  bool FlushChunk() override;
  bool SealSegment(std::uint64_t host_mono_ns) override;

  [[nodiscard]] std::uint64_t data_chunks() const noexcept { return data_chunks_; }
  [[nodiscard]] std::uint64_t total_raw_bytes() const noexcept { return total_raw_bytes_; }
  [[nodiscard]] std::uint64_t parse_diag_records() const noexcept { return parse_diag_records_; }
  [[nodiscard]] std::uint32_t attachment_records() const noexcept { return attachment_records_; }
  // Populated incrementally as bytes are written (zero post-close disk re-read).
  [[nodiscard]] std::uint64_t stored_bytes() const noexcept;
  // Lowercase 64-character SHA-256 hex digest finalized during SealSegment() (empty before seal).
  [[nodiscard]] const std::string& sealed_sha256() const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
  std::uint64_t data_chunks_{0};
  std::uint64_t total_raw_bytes_{0};
  std::uint64_t parse_diag_records_{0};
  std::uint32_t status_records_{0};
  std::uint32_t clock_records_{0};
  std::uint32_t attachment_records_{0};
};

// Reader supporting multi-channel Foxglove MCAP (.mcap, with onChunk CRC-32 verification and
// unsealed power-cut tail recovery) and transparent legacy bare FX3 .dat fallback (daq:FR-005).
class McapRawSegmentReader {
 public:
  [[nodiscard]] static RawSegmentSummary ReplayBytes(ByteSpan input, IRawSegmentSink& sink);
  [[nodiscard]] static RawSegmentSummary ReplayFile(const std::string& file_path,
                                                    IRawSegmentSink& sink);
};

using RawSegmentWriter = McapRawSegmentWriter;
using RawSegmentReader = McapRawSegmentReader;

}  // namespace muon::daq
