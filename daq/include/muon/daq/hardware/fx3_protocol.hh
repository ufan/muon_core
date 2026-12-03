#pragma once

#include <cstddef>
#include <cstdint>

#include "muon/daq/types/common.hh"

namespace muon::daq {

// Target-specific FX3 Gen1 wire constants & status validation rules.
// Authoritative reference: core/daq/ref/fx3/gen1/formal_protocol_spec.md and profile.yaml.
inline constexpr std::size_t kFx3StatusFrameBytes = 4;
inline constexpr std::uint8_t kFx3StatusHeaderByte = 0xFA;
inline constexpr std::uint8_t kFx3StatusTailByte = 0xFE;
inline constexpr std::uint8_t kFx3DecodeErrorOp = 0x00;
inline constexpr std::uint8_t kFx3UnsupportedFilterOp = 0x08;
inline constexpr std::size_t kFx3CommandAlignAvoidBytes = 512;

[[nodiscard]] constexpr BoardCapabilities Fx3Gen1Capabilities() noexcept {
  BoardCapabilities caps{};
  caps.requires_explicit_link_probe = true;
  caps.preserves_volatile_on_stop = false;
  caps.supports_state_reconciliation = false;
  caps.has_command_correlation_ids = false;
  caps.supports_hardware_pause = false;
  caps.supports_dedicated_reset_opcode = false;
  caps.command_align_avoid_bytes = kFx3CommandAlignAvoidBytes;
  return caps;
}

[[nodiscard]] inline StatusFrame DecodeFx3StatusFrame(ByteSpan raw) noexcept {
  StatusFrame out{};
  if (raw.data == nullptr || raw.size != kFx3StatusFrameBytes) {
    return out;
  }
  const auto b0 = static_cast<std::uint8_t>(raw.data[0]);
  const auto b1 = static_cast<std::uint8_t>(raw.data[1]);
  const auto b2 = static_cast<std::uint8_t>(raw.data[2]);
  const auto b3 = static_cast<std::uint8_t>(raw.data[3]);
  if (b0 != kFx3StatusHeaderByte || b3 != kFx3StatusTailByte) {
    return out;
  }
  out.return_op_type = b1;
  out.value = b2;
  out.decode_ok = true;
  return out;
}

[[nodiscard]] constexpr bool ValidateFx3StatusFrame(
    const StatusFrame& frame,
    std::uint8_t expected_op,
    std::uint8_t selected_boards = 0xFF) noexcept {
  if (!frame.decode_ok) {
    return false;
  }
  if (frame.return_op_type == kFx3DecodeErrorOp || frame.return_op_type != expected_op) {
    return false;
  }
  if (expected_op == 0x01) {
    return frame.value != 0;
  }
  if (expected_op >= 0x02 && expected_op <= 0x07) {
    if (selected_boards == 0) {
      return false;
    }
    if (selected_boards == 0xFF) {
      return frame.value != 0;
    }
    return (frame.value & selected_boards) == selected_boards;
  }
  if (expected_op == 0x81) {
    return frame.value != 0;
  }
  return false;
}

}  // namespace muon::daq
