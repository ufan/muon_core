#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "muon/daq/types/common.hh"

namespace muon::daq {

// Target-specific FX3 Gen1 wire constants, CRC-32/MPEG-2, & status validation rules.
// Authoritative reference: core/daq/ref/fx3/gen1/formal_protocol_spec.md and profile.yaml.
inline constexpr std::size_t kFx3StatusFrameBytes = 4;
inline constexpr std::uint8_t kFx3StatusHeaderByte = 0xFA;
inline constexpr std::uint8_t kFx3StatusTailByte = 0xFE;
inline constexpr std::uint8_t kFx3DecodeErrorOp = 0x00;
inline constexpr std::uint8_t kFx3UnsupportedFilterOp = 0x08;
inline constexpr std::size_t kFx3CommandAlignAvoidBytes = 512;

inline constexpr std::uint32_t kFx3CommandHeaderBe = 0x55AAFF80U;
inline constexpr std::uint16_t kFx3CommandTailBe = 0x805AU;

inline constexpr std::uint8_t kFx3UsbHeaderByte0 = 0xFF;
inline constexpr std::uint8_t kFx3UsbHeaderByte1 = 0xAB;
inline constexpr std::uint8_t kFx3UsbHeaderByte2 = 0x53;
inline constexpr std::uint8_t kFx3UsbModeCosmic = 0x0B;
inline constexpr std::uint8_t kFx3UsbModeBaseline = 0x0F;
inline constexpr std::uint8_t kFx3UsbDw1Marker = 0xD4;
inline constexpr std::uint32_t kFx3UsbTrailerBe = 0xFFCC0000U;
inline constexpr std::uint16_t kFx3AdmHeaderPrefixBe = 0xAC0FU;
inline constexpr std::uint32_t kFx3AdmTrailerBe = 0xFFFEAAAAU;
inline constexpr std::uint8_t kFx3ChipHeaderByte = 0xFA;
inline constexpr std::uint16_t kFx3ChipTempPrefixBe = 0x000AU;

inline constexpr std::uint32_t kCrc32Mpeg2Poly = 0x04C11DB7U;
inline constexpr std::uint32_t kCrc32Mpeg2Init = 0xFFFFFFFFU;

namespace detail {

[[nodiscard]] constexpr std::array<std::uint32_t, 256> MakeCrc32Mpeg2Table() noexcept {
  std::array<std::uint32_t, 256> table{};
  for (std::size_t i = 0; i < 256; ++i) {
    std::uint32_t c = static_cast<std::uint32_t>(i) << 24U;
    for (int bit = 0; bit < 8; ++bit) {
      if ((c & 0x80000000U) != 0U) {
        c = (c << 1U) ^ kCrc32Mpeg2Poly;
      } else {
        c <<= 1U;
      }
    }
    table[i] = c;
  }
  return table;
}

inline constexpr std::array<std::uint32_t, 256> kCrc32Mpeg2Table = MakeCrc32Mpeg2Table();

}  // namespace detail

[[nodiscard]] inline std::uint32_t UpdateCrc32Mpeg2(std::uint32_t crc,
                                                    ByteSpan bytes) noexcept {
  for (std::size_t i = 0; i < bytes.size; ++i) {
    const auto b = static_cast<std::uint8_t>(bytes.data[i]);
    crc = (crc << 8U) ^ detail::kCrc32Mpeg2Table[((crc >> 24U) ^ b) & 0xFFU];
  }
  return crc;
}

[[nodiscard]] inline std::uint32_t ComputeCrc32Mpeg2(ByteSpan bytes) noexcept {
  return UpdateCrc32Mpeg2(kCrc32Mpeg2Init, bytes);
}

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
