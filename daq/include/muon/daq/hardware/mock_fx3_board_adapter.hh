#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "muon/daq/buffer/slab_store.hh"
#include "muon/daq/hardware/board_adapter.hh"
#include "muon/daq/hardware/fx3_board_adapter.hh"
#include "muon/daq/types/common.hh"

namespace muon::daq {

struct MockFx3FaultInjection {
  // Simulate a USB open failure during kInitialize.
  bool fail_open{false};
  std::string fail_open_reason{"simulated USB device not found"};

  // Simulate Check (0x01) returning 0x00 online boards.
  bool zero_boards_on_check{false};

  // Simulate back-end rejecting TriggerLayers (0x81) with FA 81 00 FE.
  bool reject_trigger_layers{false};

  // Simulate a status timeout when sending the given normative opcode (e.g. 0x01, 0x02, 0x07).
  std::optional<std::uint8_t> timeout_on_op{};

  // Simulate `decode_error_count` consecutive FA 00 00 FE decode-error status responses
  // when sending `decode_error_on_op` before succeeding.
  std::optional<std::uint8_t> decode_error_on_op{};
  std::size_t decode_error_count{0};

  // Simulate transport loss after emitting N raw chunks during streaming (0 = disabled).
  std::size_t transport_loss_after_chunks{0};
};

struct MockFx3BoardConfig {
  Fx3BoardConfig board{};
  std::string fixture_path{};
  std::size_t chunk_bytes{16384U};
  std::uint32_t chunk_interval_ms{0U};
  bool loop_fixture{false};
  std::uint8_t simulated_online_boards{0x07U};     // ADMs 0, 1, 2 (matches F1/F2 fixtures)
  std::uint8_t trigger_layers_ack_value{0x04U};    // Non-zero ACK (matches F2 FA 81 04 FE)
  std::uint32_t simulated_step_delay_ms{0U};
  // Optional deterministic RX timestamp stamping for tests (0 = live Clock::now()).
  std::uint64_t synthetic_mono_start_ns{0U};
  std::uint64_t synthetic_mono_step_ns{0U};
  MockFx3FaultInjection faults{};
};

// Deterministic FX3 Gen1 mock board adapter implementing IBoardAdapter with the exact same
// SlabStore& + RawSlabCallback + TransportLostCallback interface as Fx3BoardAdapter.
// - Encodes every workflow command via fx3_wire_codec.hh and validates simulated status frames
//   via ValidateFx3StatusFrame (including 0x00 decode-error retry and status timeout logic).
// - Replays a real .dat fixture (e.g. f1_baseline_t0.dat or f2_cosmic_t0.dat) into SlabStore
//   leases in configurable chunk sizes while streaming.
class MockFx3BoardAdapter final : public IBoardAdapter {
 public:
  MockFx3BoardAdapter(MockFx3BoardConfig config, SlabStore& slab_store);
  ~MockFx3BoardAdapter() override;

  MockFx3BoardAdapter(const MockFx3BoardAdapter&) = delete;
  MockFx3BoardAdapter& operator=(const MockFx3BoardAdapter&) = delete;

  [[nodiscard]] std::string_view target_id() const noexcept override;
  [[nodiscard]] BoardCapabilities capabilities() const noexcept override;
  [[nodiscard]] std::unique_ptr<IStreamDemuxer> CreateDemuxer() override;
  [[nodiscard]] std::unique_ptr<IBoardWorkflow> CreateWorkflow(WorkflowKind kind) override;

  void UpdateConfig(const MockFx3BoardConfig& config);
  [[nodiscard]] MockFx3BoardConfig config() const;
  void SetFaultInjection(const MockFx3FaultInjection& faults);

  // Stops any active fixture replay thread and resets connection state.
  void Disconnect() noexcept;

  [[nodiscard]] bool is_connected() const noexcept;
  [[nodiscard]] bool is_streaming() const noexcept;
  [[nodiscard]] bool replay_completed() const noexcept;
  bool WaitForReplayComplete(std::chrono::milliseconds timeout) const;

  [[nodiscard]] std::uint8_t online_boards_mask() const noexcept;
  [[nodiscard]] std::uint8_t active_boards_mask() const noexcept;
  [[nodiscard]] Fx3AdapterStats stats() const noexcept;

  // Inspection helpers for deterministic unit/integration tests.
  [[nodiscard]] std::vector<std::vector<std::byte>> sent_commands() const;
  void ClearSentCommands();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace muon::daq
