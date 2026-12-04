#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "muon/daq/hardware/fx3_protocol.hh"
#include "muon/daq/persistence/raw_segment.hh"
#include "muon/daq/types/common.hh"

namespace muon::daq {

// Mutable non-owning byte span (C++17, ARM64 Buildroot GCC 9/10 safe).
struct MutableByteSpan {
  std::byte* data{nullptr};
  std::size_t size{0};

  [[nodiscard]] constexpr bool empty() const noexcept { return size == 0; }
};

// Normative FX3 Gen1 host command opcodes (core/daq/ref/fx3/gen1/formal_protocol_spec.md §4).
// Unsupported prototype opcode 0x08 and deprecated/non-normative 0x82 are intentionally absent.
enum class Fx3CommandOp : std::uint8_t {
  kCheckLink = 0x01,
  kWriteReg1 = 0x02,
  kWriteReg0 = 0x03,
  kWriteThresholdData = 0x04,
  kWriteThresholdCount = 0x05,
  kSetAcquisitionMode = 0x06,
  kStartStop = 0x07,
  kSetTriggerLayers = 0x81,
};

enum class Fx3AcquisitionMode : std::uint8_t {
  kBaseline = 0x00,
  kCosmic = 0x01,
};

// Firmware-variant threshold value encoding (formal_protocol_spec.md §4.4, D13 resolved):
// - kLabAbsolute:   daemon-dev lab firmware expects absolute 24-bit ADC count (floor(0x4000 - k*sigma)).
// - kFieldRelative: deploy-* field firmware expects pedestal-subtracted count (floor(mean + k*sigma) - 0x4000).
enum class ThresholdConvention : std::uint8_t {
  kLabAbsolute = 0,
  kFieldRelative = 1,
};

// Error bitmask populated in ParseDiagnosticsRecord::error_flags by DecodeUsbFrameDiagnostics.
enum Fx3ParseErrorFlags : std::uint32_t {
  kFx3ParseErrNone = 0U,
  kFx3ParseErrInvalidSize = 1U << 0U,
  kFx3ParseErrBadUsbHeader = 1U << 1U,
  kFx3ParseErrBadAdmHeader = 1U << 2U,
  kFx3ParseErrBadAdmTrailer = 1U << 3U,
  kFx3ParseErrBadUsbTrailer = 1U << 4U,
  kFx3ParseErrCrcMismatch = 1U << 5U,
  kFx3ParseErrSyncMismatch = 1U << 6U,
  kFx3ParseErrBadChipHeader = 1U << 7U,
  kFx3ParseErrBadHitChannel = 1U << 8U,
  kFx3ParseErrBadChipTrailer = 1U << 9U,
  kFx3ParseErrEmptyAdmChips = 1U << 10U,
};

inline constexpr std::uint8_t kFx3CommandHeaderByte = 0xFA;
inline constexpr std::uint8_t kFx3CheckAdmSelect = 0xFF;
inline constexpr std::uint8_t kFx3StopBroadcastAdmSelect = 0xFF;
inline constexpr std::uint8_t kFx3TriggerLayersAdmSelect = 0x00;

inline constexpr std::size_t kFx3ShortCommandBytes = 4;
inline constexpr std::size_t kFx3ChannelsPerChip = 128;
inline constexpr std::size_t kFx3ThresholdDataFrameBytes = 4 + (kFx3ChannelsPerChip * 4);  // 516 B
inline constexpr std::size_t kFx3MaxRegisterChips = 255;

inline constexpr std::uint32_t kFx3MaxUInt24 = 0x00FFFFFFU;
inline constexpr std::uint32_t kFx3PedestalCenter = 0x00004000U;
inline constexpr std::uint32_t kFx3DefaultReg1 = 0x00AC0837U;
inline constexpr std::uint32_t kFx3DefaultReg0 = 0x0080010FU;

struct Fx3RegisterEntry {
  std::uint8_t chip_id{0};
  std::uint32_t reg_value{0};  // 24-bit unsigned value (must be <= kFx3MaxUInt24)
};

// Returns true iff `op` is a normative FX3 Gen1 host command opcode
// ({0x01..0x07, 0x81}); rejects unsupported 0x08, deprecated 0x82, and reserved 0xFE..0xFF.
[[nodiscard]] constexpr bool IsSupportedFx3CommandOp(std::uint8_t op) noexcept {
  return (op >= 0x01U && op <= 0x07U) || (op == 0x81U);
}

// Enforces Cypress FX3 USB length rule (formal_protocol_spec.md §3.4):
// command frame byte lengths must be >= 4 and NOT an integer multiple of 512 bytes.
[[nodiscard]] constexpr bool IsValidFx3CommandLength(std::size_t total_bytes) noexcept {
  return total_bytes >= kFx3ShortCommandBytes &&
         (total_bytes % kFx3CommandAlignAvoidBytes) != 0U;
}

// Converts baseline statistics (mean, sigma, k_sigma) to a 24-bit wire threshold word
// according to `convention` (kLabAbsolute: floor(0x4000 - k*sigma);
// kFieldRelative: floor(mean + k*sigma) - 0x4000). Returns false if out of 24-bit unsigned range.
[[nodiscard]] bool ComputeFx3ThresholdWireValue(double mean,
                                                double sigma,
                                                double k_sigma,
                                                ThresholdConvention convention,
                                                std::uint32_t& out_wire_value) noexcept;

// Converts an absolute ADC threshold count to a 24-bit wire threshold word according to
// `convention` (identity for kLabAbsolute; subtracts kFx3PedestalCenter for kFieldRelative).
[[nodiscard]] bool ConvertFx3ThresholdToWire(std::uint32_t absolute_threshold,
                                             ThresholdConvention convention,
                                             std::uint32_t& out_wire_value) noexcept;

// ============================================================================
// Normative Host -> DCM Command Encoders (CommsChampion comms v5.6 big-endian)
// ============================================================================
// All encoders validate inputs and enforce total_bytes % 512 != 0. On failure,
// vector overloads clear `out` and return false; span overloads set `out_written = 0`
// and return false without writing beyond `out.size`.

// 0x01 Check Link: FA FF 01 00 (4 bytes).
[[nodiscard]] bool EncodeCheckCommand(std::vector<std::byte>& out);
[[nodiscard]] bool EncodeCheckCommand(MutableByteSpan out, std::size_t& out_written) noexcept;

// 0x02 Write REG1 / 0x03 Write REG0: FA <adm_select> <0x02|0x03> 00 [chip_id, reg24]...
// Length = 4 + 4 * N bytes; rejects N == 0, N > 255, adm_select == 0, reg_value > 0x00FFFFFF,
// or (4 + 4 * N) % 512 == 0 (e.g. N == 127 -> 512 B, N == 255 -> 1024 B).
[[nodiscard]] bool EncodeReg1Command(std::uint8_t adm_select,
                                     const std::vector<Fx3RegisterEntry>& entries,
                                     std::vector<std::byte>& out);
[[nodiscard]] bool EncodeReg1Command(std::uint8_t adm_select,
                                     const Fx3RegisterEntry* entries,
                                     std::size_t entry_count,
                                     MutableByteSpan out,
                                     std::size_t& out_written) noexcept;
[[nodiscard]] bool EncodeReg1UniformCommand(std::uint8_t adm_select,
                                            std::size_t chip_count,
                                            std::uint32_t reg_value,
                                            std::vector<std::byte>& out);

[[nodiscard]] bool EncodeReg0Command(std::uint8_t adm_select,
                                     const std::vector<Fx3RegisterEntry>& entries,
                                     std::vector<std::byte>& out);
[[nodiscard]] bool EncodeReg0Command(std::uint8_t adm_select,
                                     const Fx3RegisterEntry* entries,
                                     std::size_t entry_count,
                                     MutableByteSpan out,
                                     std::size_t& out_written) noexcept;
[[nodiscard]] bool EncodeReg0UniformCommand(std::uint8_t adm_select,
                                            std::size_t chip_count,
                                            std::uint32_t reg_value,
                                            std::vector<std::byte>& out);

// 0x04 Write Threshold Data (516 bytes, 128 channels 0-based 0x00..0x7F):
// FA <adm_select> 04 <chip_ram_select> [ch_id(0x00..0x7F), th24] * 128.
// Applies `convention` to `absolute_thresholds` (identity for kLabAbsolute; subtracts
// 0x4000 for kFieldRelative). Use EncodeThresholdDataRawCommand when values are already
// pre-encoded for the target firmware.
[[nodiscard]] bool EncodeThresholdDataCommand(
    std::uint8_t adm_select,
    std::uint8_t chip_ram_select,
    const std::array<std::uint32_t, kFx3ChannelsPerChip>& absolute_thresholds,
    ThresholdConvention convention,
    std::vector<std::byte>& out);
[[nodiscard]] bool EncodeThresholdDataCommand(
    std::uint8_t adm_select,
    std::uint8_t chip_ram_select,
    const std::array<std::uint32_t, kFx3ChannelsPerChip>& absolute_thresholds,
    ThresholdConvention convention,
    MutableByteSpan out,
    std::size_t& out_written) noexcept;

[[nodiscard]] bool EncodeThresholdDataRawCommand(
    std::uint8_t adm_select,
    std::uint8_t chip_ram_select,
    const std::array<std::uint32_t, kFx3ChannelsPerChip>& wire_thresholds,
    std::vector<std::byte>& out);

// 0x05 Write Threshold Count (Th_num): FA <adm_select> 05 <threshold_count> (4 bytes).
[[nodiscard]] bool EncodeThresholdCountCommand(std::uint8_t adm_select,
                                               std::uint8_t threshold_count,
                                               std::vector<std::byte>& out);
[[nodiscard]] bool EncodeThresholdCountCommand(std::uint8_t adm_select,
                                               std::uint8_t threshold_count,
                                               MutableByteSpan out,
                                               std::size_t& out_written) noexcept;

// 0x06 Set Acquisition Mode (Th_en): FA <adm_select> 06 <0x00|0x01> (4 bytes).
[[nodiscard]] bool EncodeAcquisitionModeCommand(std::uint8_t adm_select,
                                                Fx3AcquisitionMode mode,
                                                std::vector<std::byte>& out);
[[nodiscard]] bool EncodeAcquisitionModeCommand(std::uint8_t adm_select,
                                                Fx3AcquisitionMode mode,
                                                MutableByteSpan out,
                                                std::size_t& out_written) noexcept;

// 0x07 Start / Stop Acquisition:
//   Start: FA <adm_select> 07 01 (4 bytes)
//   Stop:  FA <adm_select> 07 00 (4 bytes; defaults to 0xFF broadcast reset)
[[nodiscard]] bool EncodeStartCommand(std::uint8_t adm_select, std::vector<std::byte>& out);
[[nodiscard]] bool EncodeStartCommand(std::uint8_t adm_select,
                                      MutableByteSpan out,
                                      std::size_t& out_written) noexcept;

[[nodiscard]] bool EncodeStopCommand(std::vector<std::byte>& out,
                                     std::uint8_t adm_select = kFx3StopBroadcastAdmSelect);
[[nodiscard]] bool EncodeStopCommand(MutableByteSpan out,
                                     std::size_t& out_written,
                                     std::uint8_t adm_select = kFx3StopBroadcastAdmSelect) noexcept;

// 0x81 Set Back-End Trigger Layers: FA 00 81 <trigger_layer_count> (4 bytes, adm_select = 0x00).
[[nodiscard]] bool EncodeTriggerLayersCommand(std::uint8_t trigger_layer_count,
                                              std::vector<std::byte>& out);
[[nodiscard]] bool EncodeTriggerLayersCommand(std::uint8_t trigger_layer_count,
                                              MutableByteSpan out,
                                              std::size_t& out_written) noexcept;

// ============================================================================
// Zero-Allocation Inline Diagnostic Decoder (CommsChampion comms v5.6)
// ============================================================================
// Decodes a complete FX3 Gen1 USBFrame -> ADMFrame -> ChipFrame[] with zero heap allocations
// using CommsChampion comms::field / OrigDataView. Verifies:
// - USB header 0xFFAB53{0x0B|0x0F}, DW1 0xD4 marker, adm_index < 8, ADM header 0xAC0F
// - ADM frame_length_words == byte_length / 4 + 5 and exact frame byte size
// - Trailers 0xFFFEAAAA (ADM) and 0xFFCC0000 (USB)
// - CRC-32/MPEG-2 over DW 0 .. DW N+1 inclusive
// - dcm_sync_id == adm_sync_id
// - Every ChipFrame: 0xFA header, ram_id in 0..3, word_count == hits + 4 (4..132),
//   0x000A TEMP prefix, strict 1-based hit channel IDs 0x01..0x80 (1..128),
//   and 0x81 (SR+VT) / 0x82 (CR0) / 0x83 (CR1) telemetry trailers.
//
// Populates `out` with frame metadata, first valid ChipFrame's telemetry snapshot
// (temp_raw, vt_raw, sr_raw, low-16 cr0_raw, low-16 cr1_raw), total chip_frame_count,
// total hit_count, crc_ok, sync_ok, and Fx3ParseErrorFlags bitmask in error_flags.
// Returns true iff all checks pass (out.error_flags == kFx3ParseErrNone).
[[nodiscard]] bool DecodeUsbFrameDiagnostics(ByteSpan usb_frame,
                                             std::uint64_t unwrapped_ticks,
                                             std::uint64_t observed_mono_ns,
                                             ParseDiagnosticsRecord& out) noexcept;

}  // namespace muon::daq
