#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "muon/daq/buffer/slab_store.hh"
#include "muon/daq/core/device_state_machine.hh"
#include "muon/daq/hardware/board_adapter.hh"
#include "muon/daq/hardware/fx3_board_adapter.hh"
#include "muon/daq/hardware/fx3_stream_demuxer.hh"
#include "muon/daq/hardware/mock_fx3_board_adapter.hh"
#include "muon/daq/persistence/raw_segment.hh"
#include "muon/daq/service/control_server.hh"
#include "muon/daq/stream/raw_stream_tap.hh"
#include "muon/daq/types/time.hh"

namespace muon::daq {

enum class DaqBoardMode : std::uint8_t {
  kFx3 = 0,
  kMock = 1,
};

struct DaqDaemonConfig {
  DaqBoardMode mode{DaqBoardMode::kFx3};
  Fx3BoardConfig fx3{};
  MockFx3BoardConfig mock{};

  ControlServerConfig http{};
  RawStreamTapConfig tap{};
  SlabStoreConfig slab{};
  std::size_t ring_capacity{256U};

  // Output directory for sealed .mcap segments + run_manifest.json.
  // Empty string disables disk recording (StorageState::kDisabled, zero eMMC writes).
  std::string output_dir{};
  std::string storage_profile{"emmc_only"};
  McapSegmentOptions mcap{};
  std::uint64_t segment_max_raw_bytes{64ULL * 1024ULL * 1024ULL};
  std::uint32_t flush_interval_ms{1000U};
  std::uint32_t clock_corr_interval_frames{256U};

  // Run provenance metadata (must satisfy run_manifest.schema.json).
  std::string device_id{"shentie-device-3"};
  std::string conditions_snapshot_id{"cond-fx3-gen1-v1"};
};

// End-to-end muon_daqd runtime coordinator (daq:ADR-008, daq:ADR-009, daq:ADR-010).
// Owns:
// - DeviceStateMachine + IBoardAdapter (Fx3BoardAdapter or MockFx3BoardAdapter)
// - Fixed pre-allocated SlabStore + BlockingReaderWriterCircularBuffer<SlabLease>
// - Pipeline thread: Fx3StreamDemuxer + DecodeUsbFrameDiagnostics + McapRawSegmentWriter
//   (1 Hz FlushChunk(), segment rotation, SHA-256 run_manifest.json) + zero-copy ZmqStreamTap
// - LibhvControlServer (HTTP/WS/SSE/OpenMetrics) wired to FSM & board workflows.
class DaqDaemon {
 public:
  explicit DaqDaemon(DaqDaemonConfig config = {});
  ~DaqDaemon();

  DaqDaemon(const DaqDaemon&) = delete;
  DaqDaemon& operator=(const DaqDaemon&) = delete;

  bool Start();
  void Stop() noexcept;

  [[nodiscard]] bool is_running() const noexcept;
  [[nodiscard]] int http_bound_port() const noexcept;
  [[nodiscard]] const std::string& zmq_endpoint() const noexcept;

  [[nodiscard]] std::string last_run_dir() const;
  [[nodiscard]] std::string last_manifest_path() const;
  [[nodiscard]] std::vector<std::string> last_segment_paths() const;

  [[nodiscard]] StateSnapshot state_snapshot() const;
  [[nodiscard]] ControlMetricsSnapshot metrics_snapshot() const;
  [[nodiscard]] SlabStoreStats slab_stats() const noexcept;
  [[nodiscard]] RawStreamTapStats tap_stats() const noexcept;

  // Direct adapter accessors for deterministic testing and inspection.
  [[nodiscard]] Fx3BoardAdapter* fx3_adapter() noexcept;
  [[nodiscard]] MockFx3BoardAdapter* mock_adapter() noexcept;

  // Forces an immediate metrics push to the HTTP control server (safe to call outside command hook).
  void SyncTelemetryNow();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace muon::daq
