#pragma once

#include <cstdint>

#include "muon/edm/ids.hh"
#include "muon/edm/reflection.hh"

namespace muon::edm {

// Raw byte chunk view referencing FlatTable<RawBytesSlice>::byte_pool().
struct RawBytesSlice {
  static constexpr const char* kTypeName = "muon.edm.RawBytesSlice";

  std::uint32_t byte_offset{0};
  std::uint32_t byte_length{0};
  std::uint32_t source_index{0};
  std::uint32_t flags{0};
  std::uint64_t stream_offset_bytes{0};
  std::uint64_t host_mono_ns{0};
  std::uint64_t recorded_mono_ns{0};
  std::uint32_t first_frame_index{0};
  std::uint32_t frame_count{0};

  static constexpr auto reflect() {
    return std::make_tuple(
        MakeField("byte_offset", &RawBytesSlice::byte_offset),
        MakeField("byte_length", &RawBytesSlice::byte_length),
        MakeField("source_index", &RawBytesSlice::source_index),
        MakeField("flags", &RawBytesSlice::flags),
        MakeField("stream_offset_bytes", &RawBytesSlice::stream_offset_bytes),
        MakeField("host_mono_ns", &RawBytesSlice::host_mono_ns),
        MakeField("recorded_mono_ns", &RawBytesSlice::recorded_mono_ns),
        MakeField("first_frame_index", &RawBytesSlice::first_frame_index),
        MakeField("frame_count", &RawBytesSlice::frame_count));
  }
};

// Demuxed FX3 USB acquisition frame referencing FlatTable<Fx3FrameRef>::byte_pool().
struct Fx3FrameRef {
  static constexpr const char* kTypeName = "muon.edm.Fx3FrameRef";

  std::uint32_t byte_offset{0};
  std::uint32_t byte_length{0};
  std::uint64_t stream_offset_bytes{0};
  std::uint64_t host_mono_ns{0};
  std::uint64_t unwrapped_ticks{0};
  std::uint32_t device_timestamp_ticks{0};
  std::uint16_t frame_index{0};
  std::uint8_t source_index{0};
  std::uint8_t trigger_mode{0};
  bool crc_ok{false};
  bool index_gap{false};

  static constexpr auto reflect() {
    return std::make_tuple(
        MakeField("byte_offset", &Fx3FrameRef::byte_offset),
        MakeField("byte_length", &Fx3FrameRef::byte_length),
        MakeField("stream_offset_bytes", &Fx3FrameRef::stream_offset_bytes),
        MakeField("host_mono_ns", &Fx3FrameRef::host_mono_ns),
        MakeField("unwrapped_ticks", &Fx3FrameRef::unwrapped_ticks),
        MakeField("device_timestamp_ticks", &Fx3FrameRef::device_timestamp_ticks),
        MakeField("frame_index", &Fx3FrameRef::frame_index),
        MakeField("source_index", &Fx3FrameRef::source_index),
        MakeField("trigger_mode", &Fx3FrameRef::trigger_mode),
        MakeField("crc_ok", &Fx3FrameRef::crc_ok),
        MakeField("index_gap", &Fx3FrameRef::index_gap));
  }
};

// Decoded front-end channel sample (FX3/ADAS1128 and generic charge-integrating front-ends).
struct RawDigi {
  static constexpr const char* kTypeName = "muon.edm.RawDigi";

  std::uint64_t event_key{0};
  std::uint64_t unwrapped_ticks{0};
  std::uint32_t trigger_id{0};
  std::uint32_t elec_id{0};
  std::uint32_t adc_raw{0};
  std::int32_t adc_signed{0};
  std::uint16_t frame_index{0};
  std::uint8_t adm{0};
  std::uint8_t chip{0};
  std::uint8_t ch{0};  // 0-based channel [0..127]
  std::uint8_t ram_id{0};
  std::uint8_t trigger_mode{0};
  bool underflow_wrapped{false};
  bool crc_ok{true};

  [[nodiscard]] constexpr std::uint32_t effective_elec_id() const noexcept {
    return (elec_id != 0U) ? elec_id : MakeFx3ElecId(adm, chip, ch);
  }

  constexpr void sync_fx3_fields_from_elec_id() noexcept {
    adm = Fx3ElecIdAdm(elec_id);
    chip = Fx3ElecIdChip(elec_id);
    ch = Fx3ElecIdCh(elec_id);
  }

  constexpr void sync_elec_id_from_fx3() noexcept {
    elec_id = MakeFx3ElecId(adm, chip, ch);
  }

  static constexpr auto reflect() {
    return std::make_tuple(
        MakeField("event_key", &RawDigi::event_key),
        MakeField("unwrapped_ticks", &RawDigi::unwrapped_ticks),
        MakeField("trigger_id", &RawDigi::trigger_id),
        MakeField("elec_id", &RawDigi::elec_id),
        MakeField("adc_raw", &RawDigi::adc_raw),
        MakeField("adc_signed", &RawDigi::adc_signed),
        MakeField("frame_index", &RawDigi::frame_index),
        MakeField("adm", &RawDigi::adm),
        MakeField("chip", &RawDigi::chip),
        MakeField("ch", &RawDigi::ch),
        MakeField("ram_id", &RawDigi::ram_id),
        MakeField("trigger_mode", &RawDigi::trigger_mode),
        MakeField("underflow_wrapped", &RawDigi::underflow_wrapped),
        MakeField("crc_ok", &RawDigi::crc_ok));
  }
};

// Decoded ADAS1128 chip diagnostics per frame.
struct ChipDiag {
  static constexpr const char* kTypeName = "muon.edm.ChipDiag";

  std::uint64_t event_key{0};
  std::uint64_t unwrapped_ticks{0};
  std::uint32_t trigger_id{0};
  std::uint32_t cr0_raw{0};
  std::uint32_t cr1_raw{0};
  std::uint32_t error_flags{0};
  std::uint16_t frame_index{0};
  std::uint16_t temp_raw{0};
  std::uint16_t vt_raw{0};
  std::uint16_t hit_count{0};
  std::uint8_t adm{0};
  std::uint8_t chip{0};
  std::uint8_t ram_id{0};
  std::uint8_t sr_raw{0};
  std::uint8_t trigger_mode{0};
  bool has_temp{false};
  bool has_vt{false};
  bool has_cr0{false};
  bool has_cr1{false};
  bool crc_ok{true};

  static constexpr auto reflect() {
    return std::make_tuple(
        MakeField("event_key", &ChipDiag::event_key),
        MakeField("unwrapped_ticks", &ChipDiag::unwrapped_ticks),
        MakeField("trigger_id", &ChipDiag::trigger_id),
        MakeField("cr0_raw", &ChipDiag::cr0_raw),
        MakeField("cr1_raw", &ChipDiag::cr1_raw),
        MakeField("error_flags", &ChipDiag::error_flags),
        MakeField("frame_index", &ChipDiag::frame_index),
        MakeField("temp_raw", &ChipDiag::temp_raw),
        MakeField("vt_raw", &ChipDiag::vt_raw),
        MakeField("hit_count", &ChipDiag::hit_count),
        MakeField("adm", &ChipDiag::adm),
        MakeField("chip", &ChipDiag::chip),
        MakeField("ram_id", &ChipDiag::ram_id),
        MakeField("sr_raw", &ChipDiag::sr_raw),
        MakeField("trigger_mode", &ChipDiag::trigger_mode),
        MakeField("has_temp", &ChipDiag::has_temp),
        MakeField("has_vt", &ChipDiag::has_vt),
        MakeField("has_cr0", &ChipDiag::has_cr0),
        MakeField("has_cr1", &ChipDiag::has_cr1),
        MakeField("crc_ok", &ChipDiag::crc_ok));
  }
};

// ADAS1128 charge conversion factor per REG0[7:0] gain code F (`2.048 * 0.15492e-3 = 0.00031727616`
// fC/LSB per unit F in both Word Mode `REG0[8]=1` and Byte Mode `REG0[8]=0`; adas1128.pdf Tables 7 & 9).
inline constexpr double kAdas1128FcCoeffPerGainCode = 2.048 * 0.15492e-3;

// Extracts authoritative ADAS1128 REG0[7:0] gain code F (`1..255`) from a `0x82` chip trailer row,
// returning `0` when absent, CRC/error-flagged, `RESET` (`bit[22]`), or `ADDR != 0` (`bit[21]`).
[[nodiscard]] constexpr std::uint8_t ExtractValidAdas1128Reg0GainCode(
    const ChipDiag& cd) noexcept {
  if (cd.crc_ok && cd.error_flags == 0U && cd.has_cr0 &&
      ((cd.cr0_raw & 0x600000U) == 0U) && ((cd.cr0_raw & 0xFFU) != 0U)) {
    return static_cast<std::uint8_t>(cd.cr0_raw & 0xFFU);
  }
  return 0U;
}

// Waveform readout digi for FADC / TPC pad electronics.
struct WaveformDigi {
  static constexpr const char* kTypeName = "muon.edm.WaveformDigi";

  std::uint64_t event_key{0};
  std::uint64_t timestamp_ns{0};
  std::uint32_t elec_id{0};
  float t0_ns{0.0f};
  float dt_ns{0.0f};
  float peak_adc{0.0f};
  float integral_adc{0.0f};
  std::uint16_t sample_count{0};

  static constexpr auto reflect() {
    return std::make_tuple(
        MakeField("event_key", &WaveformDigi::event_key),
        MakeField("timestamp_ns", &WaveformDigi::timestamp_ns),
        MakeField("elec_id", &WaveformDigi::elec_id),
        MakeField("t0_ns", &WaveformDigi::t0_ns),
        MakeField("dt_ns", &WaveformDigi::dt_ns),
        MakeField("peak_adc", &WaveformDigi::peak_adc),
        MakeField("integral_adc", &WaveformDigi::integral_adc),
        MakeField("sample_count", &WaveformDigi::sample_count));
  }
};

}  // namespace muon::edm
