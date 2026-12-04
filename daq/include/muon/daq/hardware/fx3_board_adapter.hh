#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "muon/daq/buffer/slab_store.hh"
#include "muon/daq/hardware/board_adapter.hh"
#include "muon/daq/hardware/fx3_protocol.hh"
#include "muon/daq/hardware/fx3_wire_codec.hh"
#include "muon/daq/types/common.hh"

namespace muon::daq {

inline constexpr std::uint16_t kFx3DefaultVendorId = 0x04B4U;
inline constexpr std::uint16_t kFx3DefaultProductId = 0x00F1U;
inline constexpr std::uint8_t kFx3DefaultEpOut = 0x01U;
inline constexpr std::uint8_t kFx3DefaultEpIn = 0x81U;
inline constexpr int kFx3DefaultConfiguration = 1;
inline constexpr int kFx3DefaultInterfaceNumber = 0;

inline constexpr std::uint32_t kFx3DefaultStatusTimeoutMs = 2000U;
inline constexpr std::uint32_t kFx3DefaultDrainQuietWindowMs = 50U;
// Hardware-verified on shentie-device-3 (04b4:00f1): broadcast Stop (FA FF 07 00) triggers an
// ADM/FPGA global reset that requires ~0.5-1.0 s to settle before Check (0x01) or Start (0x07).
inline constexpr std::uint32_t kFx3DefaultPostStopSettleMs = 1000U;
inline constexpr std::size_t kFx3DefaultMaxDecodeErrorRetries = 2U;
inline constexpr std::size_t kFx3DefaultAsyncInTransfers = 16U;
inline constexpr std::size_t kFx3DefaultAsyncInTransferBytes = 65536U;
inline constexpr std::size_t kFx3DefaultChipsPerAdm = 6U;
inline constexpr std::uint8_t kFx3DefaultThresholdCount = 2U;
inline constexpr std::uint8_t kFx3DefaultTriggerLayers = 3U;
// Absolute ADC threshold baseline giving 0x0A00 under kFieldRelative (0x4A00 - 0x4000)
// and 0x4A00 under kLabAbsolute.
inline constexpr std::uint32_t kFx3DefaultAbsoluteThreshold = 0x00004A00U;

using RawSlabCallback = std::function<void(SlabLease)>;
using TransportLostCallback = std::function<void(std::string_view)>;
using StatusFrameCallback = std::function<void(ByteSpan, TimePoint)>;

struct Fx3BoardConfig {
  std::uint16_t vid{kFx3DefaultVendorId};
  std::uint16_t pid{kFx3DefaultProductId};
  std::uint8_t ep_out{kFx3DefaultEpOut};
  std::uint8_t ep_in{kFx3DefaultEpIn};
  int interface_number{kFx3DefaultInterfaceNumber};

  // Field firmware (shentie-device-3 / deploy) default: kFieldRelative.
  // Lab firmware (daemon-dev) uses kLabAbsolute.
  ThresholdConvention threshold_convention{ThresholdConvention::kFieldRelative};
  Fx3AcquisitionMode acquisition_mode{Fx3AcquisitionMode::kBaseline};

  std::uint32_t reg1_default{kFx3DefaultReg1};  // Opcode 0x02 (0x00AC0837)
  std::uint32_t reg0_default{kFx3DefaultReg0};  // Opcode 0x03 (0x0080010F)
  std::size_t chips_per_adm{kFx3DefaultChipsPerAdm};
  std::uint8_t threshold_count{kFx3DefaultThresholdCount};  // Opcode 0x05 (Th_num)
  std::uint8_t trigger_layers{kFx3DefaultTriggerLayers};    // Opcode 0x81 (Back-end)

  // Optional 0-based active board mask override (0 = use all boards discovered by Check 0x01).
  std::uint8_t adm_select_override{0x00U};

  // Default absolute threshold applied to all 128 channels when `chip_thresholds` has no entry.
  std::uint32_t default_absolute_threshold{kFx3DefaultAbsoluteThreshold};
  // Optional per-chip absolute thresholds indexed by (online_board_ordinal * chips_per_adm + chip).
  std::vector<std::array<std::uint32_t, kFx3ChannelsPerChip>> chip_thresholds{};

  std::uint32_t status_timeout_ms{kFx3DefaultStatusTimeoutMs};
  std::uint32_t drain_quiet_window_ms{kFx3DefaultDrainQuietWindowMs};
  std::uint32_t post_stop_settle_ms{kFx3DefaultPostStopSettleMs};
  std::size_t max_decode_error_retries{kFx3DefaultMaxDecodeErrorRetries};
  std::size_t async_in_transfers{kFx3DefaultAsyncInTransfers};
  std::size_t async_in_transfer_bytes{kFx3DefaultAsyncInTransferBytes};

  RawSlabCallback on_raw_slab{};
  TransportLostCallback on_transport_lost{};
  StatusFrameCallback on_status_frame{};
};

struct Fx3AdapterStats {
  std::uint64_t commands_sent{0};
  std::uint64_t decode_error_retries{0};
  std::uint64_t status_timeouts{0};
  std::uint64_t status_frames_received{0};
  std::uint64_t slabs_emitted{0};
  std::uint64_t bytes_received{0};
  std::uint64_t slab_acquire_drops{0};
};

// Cypress FX3 Gen1 USB 3.0 hardware adapter implementing IBoardAdapter (daq:ADR-007, daq:ADR-008).
// - Uses libusb-1.0 asynchronous bulk IN transfer ring feeding directly into SlabStore leases.
// - Executes timed synchronous/workflow command-response transactions on EP 0x01 / EP 0x81 with
//   2 s status timeout, 0x00 decode-error retry, and strict ValidateFx3StatusFrame enforcement.
// - Never emits unsupported opcode 0x08 or deprecated 0x82.
// - libusb headers are encapsulated behind PIMPL (no libusb dependency leaked to public headers).
class Fx3BoardAdapter final : public IBoardAdapter {
 public:
  Fx3BoardAdapter(Fx3BoardConfig config, SlabStore& slab_store);
  ~Fx3BoardAdapter() override;

  Fx3BoardAdapter(const Fx3BoardAdapter&) = delete;
  Fx3BoardAdapter& operator=(const Fx3BoardAdapter&) = delete;

  [[nodiscard]] std::string_view target_id() const noexcept override;
  [[nodiscard]] BoardCapabilities capabilities() const noexcept override;
  [[nodiscard]] std::unique_ptr<IStreamDemuxer> CreateDemuxer() override;
  [[nodiscard]] std::unique_ptr<IBoardWorkflow> CreateWorkflow(WorkflowKind kind) override;

  void UpdateConfig(const Fx3BoardConfig& config);
  [[nodiscard]] Fx3BoardConfig config() const;

  // Cancels any active async streaming ring and releases the USB interface/handle.
  void Disconnect() noexcept;

  [[nodiscard]] bool is_connected() const noexcept;
  [[nodiscard]] bool is_streaming() const noexcept;
  [[nodiscard]] std::uint8_t online_boards_mask() const noexcept;
  [[nodiscard]] std::uint8_t active_boards_mask() const noexcept;
  [[nodiscard]] Fx3AdapterStats stats() const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace muon::daq
