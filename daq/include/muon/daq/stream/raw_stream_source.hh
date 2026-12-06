#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "muon/daq/persistence/raw_segment.hh"

namespace muon::daq {

// Clock policy values matching core/contracts/science/pipeline/raw_stream_chunk.schema.json
// and core/daq/doc/specs/acquisition-sources.md.
enum class RawClockPolicy : std::uint8_t {
  kLiveEdge = 0,
  kReplayHostNow = 1,
  kReplayRecordedTime = 2,
};

[[nodiscard]] inline const char* RawClockPolicyName(RawClockPolicy policy) noexcept {
  switch (policy) {
    case RawClockPolicy::kLiveEdge:
      return "live_edge";
    case RawClockPolicy::kReplayHostNow:
      return "replay_host_now";
    case RawClockPolicy::kReplayRecordedTime:
      return "replay_recorded_time";
  }
  return "live_edge";
}

// Replay pacing policies defined by core/daq/doc/specs/acquisition-sources.md.
enum class ReplayPacingMode : std::uint8_t {
  kMaxThroughput = 0,
  kOriginalTime = 1,
  kScaledTime = 2,
};

[[nodiscard]] inline const char* ReplayPacingModeName(ReplayPacingMode mode) noexcept {
  switch (mode) {
    case ReplayPacingMode::kMaxThroughput:
      return "max_throughput";
    case ReplayPacingMode::kOriginalTime:
      return "original_time";
    case ReplayPacingMode::kScaledTime:
      return "scaled_time";
  }
  return "max_throughput";
}

enum class RawReadStatus : std::uint8_t {
  kChunk = 0,
  kTimeout = 1,
  kEndOfStream = 2,
  kError = 3,
};

// Ordered raw acquisition byte slice exchanged between any IRawStreamSource
// (live ZeroMQ tap or MCAP/.dat replay reader) and downstream preprocess decoders.
struct RawStreamChunk {
  std::uint32_t schema_version{1U};
  std::string run_id;
  std::string source_id;
  std::uint64_t sequence_no{0};
  std::uint64_t stream_offset_bytes{0};
  RawClockPolicy clock_policy{RawClockPolicy::kLiveEdge};
  std::uint64_t observed_mono_ns{0};
  std::uint64_t recorded_mono_ns{0};  // Non-zero when replaying recorded host timestamps.
  std::uint16_t first_frame_index{0};
  std::uint16_t frame_count{0};
  std::uint16_t flags{0};
  std::uint64_t dropped_chunks_before{0};
  std::uint32_t segment_index{0};
  std::vector<std::byte> bytes;
};

struct RawSourceMetadata {
  std::string mode{"live"};
  std::string run_id;
  std::string source_id;
  RawClockPolicy clock_policy{RawClockPolicy::kLiveEdge};
  ReplayPacingMode pacing_mode{ReplayPacingMode::kMaxThroughput};
  double pacing_scale{1.0};
  std::vector<std::string> resolved_files;
};

// Unified live/replay source adapter boundary (core/daq/doc/specs/acquisition-sources.md).
class IRawStreamSource {
 public:
  virtual ~IRawStreamSource() = default;

  virtual bool Open() = 0;
  virtual RawReadStatus Read(RawStreamChunk& out, int timeout_ms = 500) = 0;
  virtual void Close() noexcept = 0;

  [[nodiscard]] virtual RawSourceMetadata metadata() const = 0;
  [[nodiscard]] virtual std::string last_error() const = 0;
};

struct LiveZmqSourceConfig {
  std::string endpoint{"ipc:///tmp/muon_daq_raw.ipc"};
  std::string topic{"muon.daq.raw"};
  int rcvhwm{512};
  std::string run_id{"live"};
  std::string source_id{"zmq-live"};
};

// Live ingress adapter backed by ZmqStreamSubscriber (daq:FR-011).
class LiveZmqRawSource final : public IRawStreamSource {
 public:
  explicit LiveZmqRawSource(LiveZmqSourceConfig config = {});
  ~LiveZmqRawSource() override;

  LiveZmqRawSource(const LiveZmqRawSource&) = delete;
  LiveZmqRawSource& operator=(const LiveZmqRawSource&) = delete;

  bool Open() override;
  RawReadStatus Read(RawStreamChunk& out, int timeout_ms = 500) override;
  void Close() noexcept override;

  [[nodiscard]] RawSourceMetadata metadata() const override;
  [[nodiscard]] std::string last_error() const override;

 private:
  struct Impl;
  LiveZmqSourceConfig config_;
  std::unique_ptr<Impl> impl_;
};

struct McapReplaySourceConfig {
  // May point to: (1) a run directory containing run_manifest.json or seg_*.mcap,
  // (2) a single .mcap segment file, or (3) a legacy bare FX3 .dat file.
  std::string input_path;
  RawClockPolicy clock_policy{RawClockPolicy::kReplayRecordedTime};
  ReplayPacingMode pacing_mode{ReplayPacingMode::kMaxThroughput};
  // Positive time scale used when pacing_mode == kScaledTime (e.g. 2.0 = 2x faster, 0.5 = half).
  double pacing_scale{1.0};
  // Internal bounded chunk queue depth between background file reader and Read() caller.
  std::size_t queue_capacity{64};
  std::string run_id_override{};
  std::string source_id{"mcap-replay"};
};

struct McapReplayStats {
  std::uint64_t files_read{0};
  std::uint64_t chunks_emitted{0};
  std::uint64_t bytes_emitted{0};
  std::uint64_t status_records{0};
  std::uint64_t clock_records{0};
  std::uint64_t parse_diag_records{0};
  std::uint64_t container_crc_errors{0};
  bool truncated_tail_seen{false};
};

// Offline/replay ingress adapter supporting multi-segment Foxglove MCAP runs and legacy .dat
// files with deterministic ordering, clock policy, and pacing (daq:FR-005, ADR-008).
class McapReplaySource final : public IRawStreamSource {
 public:
  explicit McapReplaySource(McapReplaySourceConfig config);
  ~McapReplaySource() override;

  McapReplaySource(const McapReplaySource&) = delete;
  McapReplaySource& operator=(const McapReplaySource&) = delete;

  bool Open() override;
  RawReadStatus Read(RawStreamChunk& out, int timeout_ms = 500) override;
  void Close() noexcept override;

  [[nodiscard]] RawSourceMetadata metadata() const override;
  [[nodiscard]] std::string last_error() const override;
  [[nodiscard]] McapReplayStats stats() const;

 private:
  struct Impl;
  McapReplaySourceConfig config_;
  std::unique_ptr<Impl> impl_;
};

}  // namespace muon::daq
