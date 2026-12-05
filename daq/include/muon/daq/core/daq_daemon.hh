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
  // 512 x 64 KiB (32 MiB, <0.8% of 4 GB OK3568-C RAM) absorbs >40 ms of eMMC/NVMe fdatasync
  // jitter even during 11.5 kHz single-frame cosmic USB bursts.
  SlabStoreConfig slab{512U, 64U * 1024U, 75U, 95U};
  std::size_t ring_capacity{512U};

  // Output directory for sealed .mcap segments + run_manifest.json.
  // Empty string disables disk recording (StorageState::kDisabled, zero eMMC writes).
  std::string output_dir{};
  std::string storage_profile{"emmc_only"};
  McapSegmentOptions mcap{};
  std::uint64_t segment_max_raw_bytes{64ULL * 1024ULL * 1024ULL};
  std::uint32_t flush_interval_ms{1000U};
  std::uint32_t clock_corr_interval_frames{256U};
  // Sampled + anomaly /daq/parse_diag cadence: always emitted on frame 1 and immediately on any
  // CRC/sync/continuity/parse anomaly; otherwise emitted every N valid frames or interval_ms.
  std::uint32_t parse_diag_sample_interval_frames{256U};
  std::uint32_t parse_diag_interval_ms{1000U};

  // Run provenance metadata (must satisfy run_manifest.schema.json).
  std::string device_id{"shentie-device-3"};
  std::string conditions_snapshot_id{"cond-fx3-gen1-v1"};
  std::string threshold_file{};
  std::string threshold_content_sha256{};
  std::string campaign_id{};
  std::string run_type{};
  std::string trigger_threshold_config_sha256{};
  std::uint64_t threshold_epoch_id{0};
};

// End-to-end muon_daqd runtime coordinator (daq:ADR-008, daq:ADR-009, daq:ADR-010).
// Owns:
// - DeviceStateMachine + IBoardAdapter (Fx3BoardAdapter or MockFx3BoardAdapter)
// - Fixed pre-allocated SlabStore + unpatched moodycamel::ReaderWriterQueue<SlabLease> +
//   MonotonicEventSignal (Linux eventfd/poll monotonic wake)
// - Pipeline thread: Fx3StreamDemuxer + DecodeUsbFrameDiagnostics (sampled + immediate anomaly) +
//   McapRawSegmentWriter (1 Hz FlushChunk(), incremental SHA-256, async background sealer_thread
//   for sub-ms segment rotation & run_manifest.json) + zero-copy ZmqStreamTap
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
