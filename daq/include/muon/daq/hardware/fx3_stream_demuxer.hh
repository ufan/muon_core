#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "muon/daq/hardware/board_adapter.hh"
#include "muon/daq/types/common.hh"

namespace muon::daq {

inline constexpr std::size_t kFx3MaxAdms = 8;

struct Fx3DemuxStats {
  std::uint64_t usb_frames{0};
  std::uint64_t status_frames{0};
  std::uint64_t data_bytes{0};
  std::uint64_t status_bytes{0};
  std::uint16_t first_frame_index{0};
  std::uint16_t last_frame_index{0};
  bool has_usb_frame{false};
  std::uint8_t observed_mode{0};

  std::uint64_t continuity_gaps{0};
  std::uint64_t timestamp_wraps{0};
  std::uint64_t crc_errors{0};
  std::uint64_t sync_mismatches{0};
  std::uint64_t trailer_errors{0};
  std::uint64_t framing_errors{0};
  std::uint64_t truncated_tail_errors{0};

  std::array<std::uint64_t, kFx3MaxAdms> adm_frame_counts{};
};

// Level-1 FX3 Gen1 stream demultiplexer (daq:ADR-008, daq:ADR-009, DAQ-10, DAQ-12).
// Separates 4-byte 0xFA..0xFE status responses from 0xFFAB53xx USB acquisition frames
// across arbitrary chunk boundaries with zero steady-state heap allocations.
class Fx3StreamDemuxer final : public IStreamDemuxer {
 public:
  explicit Fx3StreamDemuxer(std::size_t reserve_bytes = 16384);

  void Reset() noexcept override;
  // Discards any partial frame bytes and continuity anchor across a run transition or ZMQ drop
  // without erasing cumulative session counters (P1-10).
  void ResetStreamBoundary() noexcept;
  void IngestChunk(ByteSpan chunk, TimePoint observed_at, IDemuxSink& sink) override;
  void FinishStream() noexcept;

  [[nodiscard]] const Fx3DemuxStats& stats() const noexcept { return stats_; }

 private:
  void ProcessCompleteUsbFrame(ByteSpan frame, TimePoint observed_at, IDemuxSink& sink);

  std::vector<std::byte> stash_;
  Fx3DemuxStats stats_{};
  std::uint32_t prev_device_timestamp_{0};
  bool has_prev_timestamp_{false};
};

struct Fx3ScanSummary {
  Fx3DemuxStats demux{};
  std::size_t min_chips_per_frame{0};
  std::size_t max_chips_per_frame{0};
  std::uint64_t chip_word_errors{0};
  std::vector<std::array<std::uint8_t, 4>> captured_status_frames{};
};

// Structural & inner ChipFrame validator for golden-data and T0 fixture verification
// (daq:FR-004, daq:FR-005, daq:FR-009; golden-data.md §4).
[[nodiscard]] Fx3ScanSummary ScanFx3RawStream(ByteSpan raw, std::size_t chunk_size = 0);

}  // namespace muon::daq
