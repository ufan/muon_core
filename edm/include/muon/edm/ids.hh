#pragma once

#include <cstdint>

namespace muon::edm {

// Bitfield schema for 32-bit ElecID32 and MSB-ordered DetID32 (core:ADR-001).
// DetID32 layout: [31..24: layer (8b)] [23: axis (1b: 0=X, 1=Y)] [22..0: strip (23b)].
// ElecID32 layout: [31..20: adm (12b)] [19..10: chip (10b)] [9..0: ch (10b)].
struct BitField32Schema {
  std::uint8_t layer_shift{24};
  std::uint8_t axis_shift{23};
  std::uint32_t strip_mask{0x007FFFFFU};

  std::uint8_t adm_shift{20};
  std::uint8_t chip_shift{10};
  std::uint32_t ch_mask{0x3FFU};
};

[[nodiscard]] constexpr std::uint32_t MakeElecId32(
    std::uint8_t adm,
    std::uint8_t chip,
    std::uint8_t ch,
    const BitField32Schema& schema = {}) noexcept {
  return (static_cast<std::uint32_t>(adm) << schema.adm_shift) |
         (static_cast<std::uint32_t>(chip) << schema.chip_shift) |
         (static_cast<std::uint32_t>(ch) & schema.ch_mask);
}

[[nodiscard]] constexpr std::uint32_t MakeDetId32(
    std::int8_t layer,
    char axis,
    std::int16_t strip,
    const BitField32Schema& schema = {}) noexcept {
  if (layer < 0 || strip < 0 || (axis != 'X' && axis != 'Y' && axis != 'x' && axis != 'y')) {
    return 0xFFFFFFFFU;
  }
  const std::uint32_t axis_bit = (axis == 'Y' || axis == 'y') ? 1U : 0U;
  return (static_cast<std::uint32_t>(static_cast<std::uint8_t>(layer)) << schema.layer_shift) |
         (axis_bit << schema.axis_shift) |
         (static_cast<std::uint32_t>(static_cast<std::uint16_t>(strip)) & schema.strip_mask);
}

[[nodiscard]] constexpr std::int8_t DetIdLayer(
    std::uint32_t det_id,
    const BitField32Schema& schema = {}) noexcept {
  return static_cast<std::int8_t>((det_id >> schema.layer_shift) & 0xFFU);
}

[[nodiscard]] constexpr char DetIdAxis(
    std::uint32_t det_id,
    const BitField32Schema& schema = {}) noexcept {
  return (((det_id >> schema.axis_shift) & 1U) != 0U) ? 'Y' : 'X';
}

[[nodiscard]] constexpr std::uint8_t ElecIdAdm(
    std::uint32_t elec_id,
    const BitField32Schema& schema = {}) noexcept {
  return static_cast<std::uint8_t>((elec_id >> schema.adm_shift) & 0xFFU);
}

[[nodiscard]] constexpr std::uint8_t ElecIdChip(
    std::uint32_t elec_id,
    const BitField32Schema& schema = {}) noexcept {
  return static_cast<std::uint8_t>((elec_id >> schema.chip_shift) & 0xFFU);
}

[[nodiscard]] constexpr std::uint8_t ElecIdChannel(
    std::uint32_t elec_id,
    const BitField32Schema& schema = {}) noexcept {
  return static_cast<std::uint8_t>(elec_id & schema.ch_mask);
}

[[nodiscard]] constexpr std::int16_t DetIdStrip(
    std::uint32_t det_id,
    const BitField32Schema& schema = {}) noexcept {
  return static_cast<std::int16_t>(det_id & schema.strip_mask);
}

}  // namespace muon::edm
