#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "muon/daq/persistence/sha256.hh"
#include "muon/daq/stream/raw_stream_source.hh"

namespace muon::preprocess {

inline constexpr std::uint32_t kDecodedBoardFrameSchemaVersion = 1U;
inline constexpr std::uint8_t kFx3MinChannelId = 1U;
inline constexpr std::uint8_t kFx3MaxChannelId = 128U;
inline constexpr std::uint32_t kFx3Adc24Mask = 0x00FFFFFFU;
inline constexpr std::uint32_t kFx3Adc24SignBit = 0x00800000U;
inline constexpr std::int32_t kFx3Adc24Modulus = 0x01000000;
inline constexpr std::uint32_t kFx3TickPeriodNs = 8U;

// Validation error flags matching core/daq Fx3ParseErrorFlags (bits 0..10) plus
// Level-2 continuity/structural bits.
enum DecodedValidationFlags : std::uint32_t {
  kValidOk = 0U,
  kErrInvalidSize = 1U << 0U,
  kErrBadUsbHeader = 1U << 1U,
  kErrBadAdmHeader = 1U << 2U,
  kErrBadAdmTrailer = 1U << 3U,
  kErrBadUsbTrailer = 1U << 4U,
  kErrCrcMismatch = 1U << 5U,
  kErrSyncMismatch = 1U << 6U,
  kErrBadChipHeader = 1U << 7U,
  kErrBadHitChannel = 1U << 8U,
  kErrBadChipTrailer = 1U << 9U,
  kErrEmptyAdmChips = 1U << 10U,
  kErrIndexGap = 1U << 11U,
};

// Sign-extends a 24-bit unsigned two's-complement ADC word into signed int32:
// [0x000000..0x7FFFFF] -> [0..+8388607], [0x800000..0xFFFFFF] -> [-8388608..-1].
[[nodiscard]] constexpr std::int32_t SignExtendAdc24(std::uint32_t adc_raw) noexcept {
  const std::uint32_t masked = adc_raw & kFx3Adc24Mask;
  return (masked >= kFx3Adc24SignBit)
             ? static_cast<std::int32_t>(masked) - kFx3Adc24Modulus
             : static_cast<std::int32_t>(masked);
}

// Single decoded ADAS1128 channel hit inside a ChipFrame.
struct DecodedHit {
  std::uint8_t channel_id{0};    // 1..128 (1-based DataChannelId per .docx Table 12)
  std::uint32_t adc_raw{0};      // 24-bit unsigned [0..16777215]
  std::int32_t adc_signed{0};    // 24-bit two's-complement sign-extended [-8388608..+8388607]
  bool underflow_wrapped{false}; // true iff adc_signed < 0
};

// Single decoded ADAS1128 ChipFrame inside an ADMFrame.
struct DecodedChipFrame {
  std::uint8_t chip_id{0};             // 0..5 on 6-chip ADM (wire byte)
  std::uint8_t acquisition_ram_id{0};  // 0..3 ping-pong buffer bank
  std::uint16_t temp_raw{0};           // 16-bit raw ADAS1128 TEMP word
  std::uint16_t vt_raw{0};             // 16-bit raw ADAS1128 VT word
  std::uint8_t sr_raw{0};              // 8-bit raw ADAS1128 SR byte
  std::uint32_t cr0_raw{0};            // 24-bit raw CR0 register word
  std::uint32_t cr1_raw{0};            // 24-bit raw CR1 register word
  bool has_temp{false};
  bool has_vt{false};
  bool has_cr0{false};
  bool has_cr1{false};
  std::vector<DecodedHit> hits;
  std::uint32_t chip_error_flags{kValidOk};
};

// Level-2 decoded single-board contribution matching
// core/contracts/science/pipeline/decoded_board_frame.schema.json.
struct DecodedBoardFrame {
  std::uint32_t schema_version{kDecodedBoardFrameSchemaVersion};
  std::string run_id;
  std::string stream_id;
  std::uint8_t source_index{0};           // ADM index (0..7; 0..2 on 3-plane shentie)
  std::uint8_t trigger_mode{0};           // 0x0B cosmic, 0x0F baseline
  std::uint16_t frame_index{0};           // 16-bit DCM frame counter
  std::uint32_t trigger_id{0};            // 32-bit ADM trigger_id
  std::uint32_t dcm_sync_id{0};           // 32-bit DCM sync ID
  std::uint32_t adm_sync_id{0};           // 32-bit ADM sync ID
  std::uint64_t event_key{0};             // Strict event key (trigger_id on fx3/gen1)
  std::uint32_t device_timestamp_ticks{0};
  std::uint64_t unwrapped_device_ticks{0};
  std::uint64_t host_receive_mono_ns{0};
  std::uint64_t recorded_mono_ns{0};
  muon::daq::RawClockPolicy clock_policy{muon::daq::RawClockPolicy::kLiveEdge};
  std::uint64_t raw_stream_offset{0};
  std::uint32_t raw_byte_length{0};
  bool crc_ok{false};
  bool index_gap{false};
  std::uint32_t validation_flags{kValidOk};
  std::uint32_t decode_warnings{0};
  std::vector<DecodedChipFrame> chips;
};

// Updates `hasher` with all mode-invariant scientific fields of `frame` using a fixed
// big-endian canonical byte encoding. Intentionally excludes mode-dependent fields
// (`run_id`, `stream_id`, `host_receive_mono_ns`, `recorded_mono_ns`, `clock_policy`,
// `raw_stream_offset`) so live ZMQ capture and offline MCAP/.dat replay produce the
// exact same 64-char SHA-256 parity digest.
void HashDecodedFrame(muon::daq::Sha256Hasher& hasher, const DecodedBoardFrame& frame) noexcept;

}  // namespace muon::preprocess
