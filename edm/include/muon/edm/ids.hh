#pragma once

#include <cstdint>

namespace muon::edm {

enum class SubdetKind : std::uint8_t {
  kPlanarStrip = 0,
  kTpcPad = 1,
  kPixel = 2,
};

// Bitfield schema for 32-bit ElecID32 and MSB-ordered DetID32 (core:ADR-001).
//
// Generalized ElecID32 layout:
//   [31..20: board/adm (12b)] [19..10: group/chip (10b)] [9..0: channel (10b)]
//
// Generalized DetID32 layout (bit-for-bit backward compatible for planar 'X'/'Y'):
//   [31..24: layer (8b)] [23: axis_low (1b: 0=X, 1=Y)]
//   [22..21: SubdetKind (2b: 0=kPlanarStrip, 1=kTpcPad, 2=kPixel)]
//   [20..19: axis_ext (2b: 0=X/Y via bit 23, 1=U, 2=V, 3=P)]
//   [18..0:  strip/pad/pixel element index (19b, max 524287)]
struct BitField32Schema {
  std::uint8_t layer_shift{24};
  std::uint8_t axis_shift{23};
  std::uint8_t subdet_shift{21};
  std::uint8_t axis_ext_shift{19};
  std::uint32_t element_mask{0x0007FFFFU};
  std::uint32_t strip_mask{0x007FFFFFU};

  std::uint8_t adm_shift{20};
  std::uint8_t chip_shift{10};
  std::uint32_t ch_mask{0x3FFU};
};

inline constexpr std::uint32_t kInvalidDetId32 = 0xFFFFFFFFU;

struct ElecIdFields {
  std::uint8_t board{0};
  std::uint8_t group{0};
  std::uint16_t channel{0};
};

struct DetIdFields {
  std::int8_t layer{-1};
  SubdetKind kind{SubdetKind::kPlanarStrip};
  char axis{'-'};
  std::uint32_t element{0};
};

[[nodiscard]] constexpr std::uint32_t MakeElecId32(
    std::uint8_t board,
    std::uint8_t group,
    std::uint16_t channel,
    const BitField32Schema& schema = {}) noexcept {
  return (static_cast<std::uint32_t>(board) << schema.adm_shift) |
         (static_cast<std::uint32_t>(group) << schema.chip_shift) |
         (static_cast<std::uint32_t>(channel) & schema.ch_mask);
}

[[nodiscard]] constexpr std::uint32_t MakeFx3ElecId(
    std::uint8_t adm,
    std::uint8_t chip,
    std::uint8_t ch,
    const BitField32Schema& schema = {}) noexcept {
  return MakeElecId32(adm, chip, static_cast<std::uint16_t>(ch), schema);
}

[[nodiscard]] constexpr std::uint8_t ElecIdBoard(
    std::uint32_t elec_id,
    const BitField32Schema& schema = {}) noexcept {
  return static_cast<std::uint8_t>((elec_id >> schema.adm_shift) & 0xFFU);
}

[[nodiscard]] constexpr std::uint8_t ElecIdGroup(
    std::uint32_t elec_id,
    const BitField32Schema& schema = {}) noexcept {
  return static_cast<std::uint8_t>((elec_id >> schema.chip_shift) & 0xFFU);
}

[[nodiscard]] constexpr std::uint16_t ElecIdChannel16(
    std::uint32_t elec_id,
    const BitField32Schema& schema = {}) noexcept {
  return static_cast<std::uint16_t>(elec_id & schema.ch_mask);
}

[[nodiscard]] constexpr std::uint8_t ElecIdAdm(
    std::uint32_t elec_id,
    const BitField32Schema& schema = {}) noexcept {
  return ElecIdBoard(elec_id, schema);
}

[[nodiscard]] constexpr std::uint8_t ElecIdChip(
    std::uint32_t elec_id,
    const BitField32Schema& schema = {}) noexcept {
  return ElecIdGroup(elec_id, schema);
}

[[nodiscard]] constexpr std::uint8_t ElecIdChannel(
    std::uint32_t elec_id,
    const BitField32Schema& schema = {}) noexcept {
  return static_cast<std::uint8_t>(elec_id & schema.ch_mask);
}

[[nodiscard]] constexpr std::uint8_t Fx3ElecIdAdm(
    std::uint32_t elec_id,
    const BitField32Schema& schema = {}) noexcept {
  return ElecIdBoard(elec_id, schema);
}

[[nodiscard]] constexpr std::uint8_t Fx3ElecIdChip(
    std::uint32_t elec_id,
    const BitField32Schema& schema = {}) noexcept {
  return ElecIdGroup(elec_id, schema);
}

[[nodiscard]] constexpr std::uint8_t Fx3ElecIdCh(
    std::uint32_t elec_id,
    const BitField32Schema& schema = {}) noexcept {
  return ElecIdChannel(elec_id, schema);
}

[[nodiscard]] constexpr ElecIdFields UnpackElecId32(
    std::uint32_t elec_id,
    const BitField32Schema& schema = {}) noexcept {
  return ElecIdFields{ElecIdBoard(elec_id, schema), ElecIdGroup(elec_id, schema),
                      ElecIdChannel16(elec_id, schema)};
}

[[nodiscard]] constexpr char NormalizeDetAxis(char axis) noexcept {
  switch (axis) {
    case 'x':
    case 'X':
      return 'X';
    case 'y':
    case 'Y':
      return 'Y';
    case 'u':
    case 'U':
      return 'U';
    case 'v':
    case 'V':
      return 'V';
    case 'p':
    case 'P':
      return 'P';
    default:
      return '\0';
  }
}

[[nodiscard]] constexpr std::uint32_t MakeDetId32(
    std::int8_t layer,
    char axis,
    std::int32_t element,
    SubdetKind kind = SubdetKind::kPlanarStrip,
    const BitField32Schema& schema = {}) noexcept {
  const char norm_axis = NormalizeDetAxis(axis);
  if (layer < 0 || element < 0 || norm_axis == '\0' ||
      static_cast<std::uint32_t>(element) > schema.element_mask) {
    return kInvalidDetId32;
  }
  std::uint32_t axis_bit = 0U;
  std::uint32_t axis_ext = 0U;
  switch (norm_axis) {
    case 'X':
      axis_bit = 0U;
      axis_ext = 0U;
      break;
    case 'Y':
      axis_bit = 1U;
      axis_ext = 0U;
      break;
    case 'U':
      axis_bit = 0U;
      axis_ext = 1U;
      break;
    case 'V':
      axis_bit = 0U;
      axis_ext = 2U;
      break;
    case 'P':
      axis_bit = 0U;
      axis_ext = 3U;
      break;
    default:
      return kInvalidDetId32;
  }
  const std::uint32_t kind_bits = static_cast<std::uint32_t>(kind) & 0x3U;
  return (static_cast<std::uint32_t>(static_cast<std::uint8_t>(layer)) << schema.layer_shift) |
         (axis_bit << schema.axis_shift) |
         (kind_bits << schema.subdet_shift) |
         (axis_ext << schema.axis_ext_shift) |
         (static_cast<std::uint32_t>(element) & schema.element_mask);
}

[[nodiscard]] constexpr bool IsValidDetId32(std::uint32_t det_id) noexcept {
  return det_id != kInvalidDetId32;
}

[[nodiscard]] constexpr std::int8_t DetIdLayer(
    std::uint32_t det_id,
    const BitField32Schema& schema = {}) noexcept {
  return static_cast<std::int8_t>((det_id >> schema.layer_shift) & 0xFFU);
}

[[nodiscard]] constexpr SubdetKind DetIdSubdetKind(
    std::uint32_t det_id,
    const BitField32Schema& schema = {}) noexcept {
  const std::uint32_t raw = (det_id >> schema.subdet_shift) & 0x3U;
  return static_cast<SubdetKind>(raw <= 2U ? raw : 0U);
}

[[nodiscard]] constexpr char DetIdAxis(
    std::uint32_t det_id,
    const BitField32Schema& schema = {}) noexcept {
  const std::uint32_t ext = (det_id >> schema.axis_ext_shift) & 0x3U;
  if (ext == 1U) {
    return 'U';
  }
  if (ext == 2U) {
    return 'V';
  }
  if (ext == 3U) {
    return 'P';
  }
  return (((det_id >> schema.axis_shift) & 1U) != 0U) ? 'Y' : 'X';
}

[[nodiscard]] constexpr std::uint32_t DetIdElement(
    std::uint32_t det_id,
    const BitField32Schema& schema = {}) noexcept {
  return det_id & schema.element_mask;
}

[[nodiscard]] constexpr std::int16_t DetIdStrip(
    std::uint32_t det_id,
    const BitField32Schema& schema = {}) noexcept {
  return static_cast<std::int16_t>(det_id & schema.element_mask);
}

[[nodiscard]] constexpr DetIdFields UnpackDetId32(
    std::uint32_t det_id,
    const BitField32Schema& schema = {}) noexcept {
  if (!IsValidDetId32(det_id)) {
    return DetIdFields{};
  }
  return DetIdFields{DetIdLayer(det_id, schema), DetIdSubdetKind(det_id, schema),
                     DetIdAxis(det_id, schema), DetIdElement(det_id, schema)};
}

}  // namespace muon::edm
