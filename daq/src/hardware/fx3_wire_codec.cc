#include "muon/daq/hardware/fx3_wire_codec.hh"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <tuple>

#include "comms/comms.h"

namespace muon::daq {

namespace {

using FieldBase = comms::Field<comms::option::def::BigEndian>;

// CRC-32/MPEG-2: poly=0x04C11DB7, init=0xFFFFFFFF, xorout=0x00000000, refin=false, refout=false.
// CommsChampion provides a precomputed 256-entry lookup table specialization for 0x04c11db7U.
using Crc32Mpeg2Calc = comms::frame::checksum::Crc<
    std::uint32_t,
    kCrc32Mpeg2Poly,
    kCrc32Mpeg2Init,
    0x00000000U,
    false,
    false>;

using CmdInterface = comms::Message<
    comms::option::def::BigEndian,
    comms::option::app::ReadIterator<const std::uint8_t*>,
    comms::option::app::WriteIterator<std::uint8_t*>,
    comms::option::app::LengthInfoInterface,
    comms::option::app::ValidCheckInterface>;

using CmdSyncField = comms::field::IntValue<
    FieldBase,
    std::uint8_t,
    comms::option::def::DefaultNumValue<kFx3CommandHeaderByte>,
    comms::option::def::ValidNumValue<kFx3CommandHeaderByte>,
    comms::option::def::FailOnInvalid<>>;

using HostCmdFrame = comms::frame::SyncPrefixLayer<CmdSyncField, comms::frame::MsgDataLayer<>>;

// 4-byte short host command body (following 0xFA sync prefix): adm_select, op_type, op_value.
using ShortCmdFields = std::tuple<
    comms::field::IntValue<FieldBase, std::uint8_t>,
    comms::field::IntValue<FieldBase, std::uint8_t>,
    comms::field::IntValue<FieldBase, std::uint8_t>>;

class ShortCmdMsg final : public comms::MessageBase<
                              CmdInterface,
                              comms::option::def::StaticNumIdImpl<0x01>,
                              comms::option::def::FieldsImpl<ShortCmdFields>,
                              comms::option::def::MsgType<ShortCmdMsg>> {
  using Base = comms::MessageBase<
      CmdInterface,
      comms::option::def::StaticNumIdImpl<0x01>,
      comms::option::def::FieldsImpl<ShortCmdFields>,
      comms::option::def::MsgType<ShortCmdMsg>>;

 public:
  COMMS_MSG_FIELDS_NAMES(admSelect, opType, opValue);
};

// 4-byte register entry: chip_id (8-bit) + reg_value (24-bit big-endian).
using RegisterEntryField = comms::field::Bundle<
    FieldBase,
    std::tuple<
        comms::field::IntValue<FieldBase, std::uint8_t>,
        comms::field::IntValue<FieldBase, std::uint32_t, comms::option::def::FixedLength<3>>>>;

using RegisterConfigCmdFields = std::tuple<
    comms::field::IntValue<FieldBase, std::uint8_t>,
    comms::field::IntValue<FieldBase, std::uint8_t>,
    comms::field::IntValue<FieldBase, std::uint8_t>,
    comms::field::ArrayList<
        FieldBase,
        RegisterEntryField,
        comms::option::app::FixedSizeStorage<kFx3MaxRegisterChips>>>;

class RegisterConfigCmdMsg final : public comms::MessageBase<
                                       CmdInterface,
                                       comms::option::def::StaticNumIdImpl<0x02>,
                                       comms::option::def::FieldsImpl<RegisterConfigCmdFields>,
                                       comms::option::def::MsgType<RegisterConfigCmdMsg>> {
  using Base = comms::MessageBase<
      CmdInterface,
      comms::option::def::StaticNumIdImpl<0x02>,
      comms::option::def::FieldsImpl<RegisterConfigCmdFields>,
      comms::option::def::MsgType<RegisterConfigCmdMsg>>;

 public:
  COMMS_MSG_FIELDS_NAMES(admSelect, opType, opValue, registers);
};

// 4-byte threshold entry: channel_id (0-based 0x00..0x7F) + threshold (24-bit big-endian).
using ThresholdEntryField = comms::field::Bundle<
    FieldBase,
    std::tuple<
        comms::field::IntValue<FieldBase, std::uint8_t>,
        comms::field::IntValue<FieldBase, std::uint32_t, comms::option::def::FixedLength<3>>>>;

using ThresholdDataCmdFields = std::tuple<
    comms::field::IntValue<FieldBase, std::uint8_t>,
    comms::field::IntValue<FieldBase, std::uint8_t>,
    comms::field::IntValue<FieldBase, std::uint8_t>,
    comms::field::ArrayList<
        FieldBase,
        ThresholdEntryField,
        comms::option::def::SequenceFixedSize<kFx3ChannelsPerChip>,
        comms::option::app::FixedSizeStorage<kFx3ChannelsPerChip>>>;

class ThresholdDataCmdMsg final : public comms::MessageBase<
                                      CmdInterface,
                                      comms::option::def::StaticNumIdImpl<0x04>,
                                      comms::option::def::FieldsImpl<ThresholdDataCmdFields>,
                                      comms::option::def::MsgType<ThresholdDataCmdMsg>> {
  using Base = comms::MessageBase<
      CmdInterface,
      comms::option::def::StaticNumIdImpl<0x04>,
      comms::option::def::FieldsImpl<ThresholdDataCmdFields>,
      comms::option::def::MsgType<ThresholdDataCmdMsg>>;

 public:
  COMMS_MSG_FIELDS_NAMES(admSelect, opType, ramSelect, thresholds);
};

// ============================================================================
// Zero-allocation CommsChampion field bundles for USBFrame -> ADMFrame -> ChipFrame[]
// ============================================================================

constexpr std::uint32_t kUsbHeaderPrefix24 = 0xFFAB53U;
constexpr std::size_t kUsbHeaderBytes = 12;
constexpr std::size_t kAdmHeaderBytes = 16;
constexpr std::size_t kUsbFooterBytes = 16;
constexpr std::size_t kMinUsbFrameBytes = kUsbHeaderBytes + kAdmHeaderBytes + kUsbFooterBytes;  // 44 B
constexpr std::uint8_t kMaxAdmIndex = 7;
constexpr std::uint8_t kMaxAcquisitionRamId = 3;
constexpr std::uint8_t kMinChipWordCount = 4;
constexpr std::uint8_t kMaxChipWordCount = 132;
constexpr std::uint8_t kMinDataChannelId = 0x01;
constexpr std::uint8_t kMaxDataChannelId = 0x80;
constexpr std::uint8_t kChipTagSrVt = 0x81;
constexpr std::uint8_t kChipTagCr0 = 0x82;
constexpr std::uint8_t kChipTagCr1 = 0x83;

using UsbHeaderBundle = comms::field::Bundle<
    FieldBase,
    std::tuple<
        comms::field::IntValue<FieldBase, std::uint32_t, comms::option::def::FixedLength<3>>,
        comms::field::IntValue<FieldBase, std::uint8_t>,
        comms::field::IntValue<FieldBase, std::uint16_t>,
        comms::field::IntValue<FieldBase, std::uint8_t>,
        comms::field::IntValue<FieldBase, std::uint8_t>,
        comms::field::IntValue<FieldBase, std::uint32_t>>>;

using AdmHeaderBundle = comms::field::Bundle<
    FieldBase,
    std::tuple<
        comms::field::IntValue<FieldBase, std::uint16_t>,
        comms::field::IntValue<FieldBase, std::uint16_t>,
        comms::field::IntValue<FieldBase, std::uint32_t>,
        comms::field::IntValue<FieldBase, std::uint32_t>,
        comms::field::IntValue<FieldBase, std::uint32_t>>>;

using ChipPayloadViewField = comms::field::ArrayList<
    FieldBase,
    std::uint8_t,
    comms::option::app::OrigDataView>;

using UsbFooterBundle = comms::field::Bundle<
    FieldBase,
    std::tuple<
        comms::field::IntValue<FieldBase, std::uint32_t>,
        comms::field::IntValue<FieldBase, std::uint32_t>,
        comms::field::IntValue<FieldBase, std::uint32_t>,
        comms::field::IntValue<FieldBase, std::uint32_t>>>;

using ChipHeaderBundle = comms::field::Bundle<
    FieldBase,
    std::tuple<
        comms::field::IntValue<FieldBase, std::uint8_t>,
        comms::field::IntValue<FieldBase, std::uint8_t>,
        comms::field::IntValue<FieldBase, std::uint8_t>,
        comms::field::IntValue<FieldBase, std::uint8_t>,
        comms::field::IntValue<FieldBase, std::uint16_t>,
        comms::field::IntValue<FieldBase, std::uint16_t>>>;

using HitSampleField = comms::field::Bundle<
    FieldBase,
    std::tuple<
        comms::field::IntValue<FieldBase, std::uint8_t>,
        comms::field::IntValue<FieldBase, std::uint32_t, comms::option::def::FixedLength<3>>>>;

using ChipTrailerBundle = comms::field::Bundle<
    FieldBase,
    std::tuple<
        comms::field::IntValue<FieldBase, std::uint8_t>,
        comms::field::IntValue<FieldBase, std::uint8_t>,
        comms::field::IntValue<FieldBase, std::uint16_t>,
        comms::field::IntValue<FieldBase, std::uint8_t>,
        comms::field::IntValue<FieldBase, std::uint32_t, comms::option::def::FixedLength<3>>,
        comms::field::IntValue<FieldBase, std::uint8_t>,
        comms::field::IntValue<FieldBase, std::uint32_t, comms::option::def::FixedLength<3>>>>;

template <typename TMsg>
[[nodiscard]] bool SerializeHostCommandToSpan(const TMsg& msg,
                                              MutableByteSpan out,
                                              std::size_t& out_written) noexcept {
  out_written = 0;
  HostCmdFrame frame;
  const std::size_t total = frame.length(msg);
  if (!IsValidFx3CommandLength(total) || out.data == nullptr || out.size < total) {
    return false;
  }
  auto* const base = reinterpret_cast<std::uint8_t*>(out.data);
  std::uint8_t* iter = base;
  const auto es = frame.write(msg, iter, total);
  if (es != comms::ErrorStatus::Success || static_cast<std::size_t>(iter - base) != total) {
    return false;
  }
  out_written = total;
  return true;
}

template <typename TMsg>
[[nodiscard]] bool SerializeHostCommandToVector(const TMsg& msg, std::vector<std::byte>& out) {
  out.clear();
  HostCmdFrame frame;
  const std::size_t total = frame.length(msg);
  if (!IsValidFx3CommandLength(total)) {
    return false;
  }
  out.resize(total);
  std::size_t written = 0;
  if (!SerializeHostCommandToSpan(msg, MutableByteSpan{out.data(), out.size()}, written) ||
      written != total) {
    out.clear();
    return false;
  }
  return true;
}

[[nodiscard]] bool EncodeShortCommandImpl(std::uint8_t adm_select,
                                          Fx3CommandOp op,
                                          std::uint8_t op_value,
                                          MutableByteSpan out,
                                          std::size_t& out_written) noexcept {
  out_written = 0;
  const auto raw_op = static_cast<std::uint8_t>(op);
  if (!IsSupportedFx3CommandOp(raw_op)) {
    return false;
  }
  ShortCmdMsg msg;
  msg.field_admSelect().value() = adm_select;
  msg.field_opType().value() = raw_op;
  msg.field_opValue().value() = op_value;
  return SerializeHostCommandToSpan(msg, out, out_written);
}

[[nodiscard]] bool EncodeShortCommandImpl(std::uint8_t adm_select,
                                          Fx3CommandOp op,
                                          std::uint8_t op_value,
                                          std::vector<std::byte>& out) {
  out.clear();
  out.resize(kFx3ShortCommandBytes);
  std::size_t written = 0;
  if (!EncodeShortCommandImpl(adm_select, op, op_value, MutableByteSpan{out.data(), out.size()},
                              written) ||
      written != kFx3ShortCommandBytes) {
    out.clear();
    return false;
  }
  return true;
}

[[nodiscard]] bool BuildRegisterConfigMsg(std::uint8_t adm_select,
                                          Fx3CommandOp op,
                                          const Fx3RegisterEntry* entries,
                                          std::size_t entry_count,
                                          RegisterConfigCmdMsg& out_msg) noexcept {
  const auto raw_op = static_cast<std::uint8_t>(op);
  if (adm_select == 0U ||
      (op != Fx3CommandOp::kWriteReg1 && op != Fx3CommandOp::kWriteReg0) ||
      !IsSupportedFx3CommandOp(raw_op) ||
      entries == nullptr ||
      entry_count == 0U ||
      entry_count > kFx3MaxRegisterChips) {
    return false;
  }
  const std::size_t total_bytes = kFx3ShortCommandBytes + (entry_count * 4U);
  if (!IsValidFx3CommandLength(total_bytes)) {
    return false;
  }

  out_msg.field_admSelect().value() = adm_select;
  out_msg.field_opType().value() = raw_op;
  out_msg.field_opValue().value() = 0x00U;
  auto& vec = out_msg.field_registers().value();
  vec.clear();
  for (std::size_t i = 0; i < entry_count; ++i) {
    if (entries[i].reg_value > kFx3MaxUInt24) {
      return false;
    }
    RegisterEntryField item;
    std::get<0>(item.value()).value() = entries[i].chip_id;
    std::get<1>(item.value()).value() = entries[i].reg_value;
    vec.push_back(item);
  }
  return true;
}

[[nodiscard]] bool BuildThresholdDataMsg(
    std::uint8_t adm_select,
    std::uint8_t chip_ram_select,
    const std::array<std::uint32_t, kFx3ChannelsPerChip>& thresholds,
    bool apply_convention,
    ThresholdConvention convention,
    ThresholdDataCmdMsg& out_msg) noexcept {
  if (adm_select == 0U) {
    return false;
  }
  out_msg.field_admSelect().value() = adm_select;
  out_msg.field_opType().value() = static_cast<std::uint8_t>(Fx3CommandOp::kWriteThresholdData);
  out_msg.field_ramSelect().value() = chip_ram_select;

  auto& vec = out_msg.field_thresholds().value();
  vec.clear();
  for (std::size_t ch = 0; ch < kFx3ChannelsPerChip; ++ch) {
    std::uint32_t wire_val = 0;
    if (apply_convention) {
      if (!ConvertFx3ThresholdToWire(thresholds[ch], convention, wire_val)) {
        return false;
      }
    } else {
      if (thresholds[ch] > kFx3MaxUInt24) {
        return false;
      }
      wire_val = thresholds[ch];
    }
    ThresholdEntryField item;
    // Host Th_data (0x04) indexes the 128 ADAS1128 channels 0-based: 0x00..0x7F.
    std::get<0>(item.value()).value() = static_cast<std::uint8_t>(ch);
    std::get<1>(item.value()).value() = wire_val;
    vec.push_back(item);
  }
  return vec.size() == kFx3ChannelsPerChip;
}

}  // namespace

bool ComputeFx3ThresholdWireValue(double mean,
                                  double sigma,
                                  double k_sigma,
                                  ThresholdConvention convention,
                                  std::uint32_t& out_wire_value) noexcept {
  out_wire_value = 0;
  if (!std::isfinite(mean) || !std::isfinite(sigma) || !std::isfinite(k_sigma) ||
      sigma < 0.0 || k_sigma < 0.0) {
    return false;
  }

  double value = 0.0;
  switch (convention) {
    case ThresholdConvention::kLabAbsolute:
      // daemon-dev lab firmware: floor(0x4000 - k * sigma)
      value = std::floor(static_cast<double>(kFx3PedestalCenter) - (k_sigma * sigma));
      break;
    case ThresholdConvention::kFieldRelative:
      // deploy-* field firmware: floor(mean + k * sigma) - 0x4000
      value = std::floor(mean + (k_sigma * sigma)) - static_cast<double>(kFx3PedestalCenter);
      break;
    default:
      return false;
  }

  if (!std::isfinite(value) || value < 0.0 || value > static_cast<double>(kFx3MaxUInt24)) {
    return false;
  }
  out_wire_value = static_cast<std::uint32_t>(value);
  return true;
}

bool ConvertFx3ThresholdToWire(std::uint32_t absolute_threshold,
                               ThresholdConvention convention,
                               std::uint32_t& out_wire_value) noexcept {
  out_wire_value = 0;
  switch (convention) {
    case ThresholdConvention::kLabAbsolute:
      if (absolute_threshold > kFx3MaxUInt24) {
        return false;
      }
      out_wire_value = absolute_threshold;
      return true;
    case ThresholdConvention::kFieldRelative:
      if (absolute_threshold < kFx3PedestalCenter) {
        return false;
      }
      {
        const std::uint32_t rel = absolute_threshold - kFx3PedestalCenter;
        if (rel > kFx3MaxUInt24) {
          return false;
        }
        out_wire_value = rel;
        return true;
      }
    default:
      return false;
  }
}

bool EncodeCheckCommand(std::vector<std::byte>& out) {
  return EncodeShortCommandImpl(kFx3CheckAdmSelect, Fx3CommandOp::kCheckLink, 0x00U, out);
}

bool EncodeCheckCommand(MutableByteSpan out, std::size_t& out_written) noexcept {
  return EncodeShortCommandImpl(kFx3CheckAdmSelect, Fx3CommandOp::kCheckLink, 0x00U, out,
                                out_written);
}

bool EncodeReg1Command(std::uint8_t adm_select,
                       const std::vector<Fx3RegisterEntry>& entries,
                       std::vector<std::byte>& out) {
  out.clear();
  RegisterConfigCmdMsg msg;
  if (!BuildRegisterConfigMsg(adm_select, Fx3CommandOp::kWriteReg1, entries.data(), entries.size(),
                              msg)) {
    return false;
  }
  return SerializeHostCommandToVector(msg, out);
}

bool EncodeReg1Command(std::uint8_t adm_select,
                       const Fx3RegisterEntry* entries,
                       std::size_t entry_count,
                       MutableByteSpan out,
                       std::size_t& out_written) noexcept {
  out_written = 0;
  RegisterConfigCmdMsg msg;
  if (!BuildRegisterConfigMsg(adm_select, Fx3CommandOp::kWriteReg1, entries, entry_count, msg)) {
    return false;
  }
  return SerializeHostCommandToSpan(msg, out, out_written);
}

bool EncodeReg1UniformCommand(std::uint8_t adm_select,
                              std::size_t chip_count,
                              std::uint32_t reg_value,
                              std::vector<std::byte>& out) {
  out.clear();
  if (chip_count == 0U || chip_count > kFx3MaxRegisterChips) {
    return false;
  }
  std::vector<Fx3RegisterEntry> entries(chip_count);
  for (std::size_t i = 0; i < chip_count; ++i) {
    entries[i].chip_id = static_cast<std::uint8_t>(i);
    entries[i].reg_value = reg_value;
  }
  return EncodeReg1Command(adm_select, entries, out);
}

bool EncodeReg0Command(std::uint8_t adm_select,
                       const std::vector<Fx3RegisterEntry>& entries,
                       std::vector<std::byte>& out) {
  out.clear();
  RegisterConfigCmdMsg msg;
  if (!BuildRegisterConfigMsg(adm_select, Fx3CommandOp::kWriteReg0, entries.data(), entries.size(),
                              msg)) {
    return false;
  }
  return SerializeHostCommandToVector(msg, out);
}

bool EncodeReg0Command(std::uint8_t adm_select,
                       const Fx3RegisterEntry* entries,
                       std::size_t entry_count,
                       MutableByteSpan out,
                       std::size_t& out_written) noexcept {
  out_written = 0;
  RegisterConfigCmdMsg msg;
  if (!BuildRegisterConfigMsg(adm_select, Fx3CommandOp::kWriteReg0, entries, entry_count, msg)) {
    return false;
  }
  return SerializeHostCommandToSpan(msg, out, out_written);
}

bool EncodeReg0UniformCommand(std::uint8_t adm_select,
                              std::size_t chip_count,
                              std::uint32_t reg_value,
                              std::vector<std::byte>& out) {
  out.clear();
  if (chip_count == 0U || chip_count > kFx3MaxRegisterChips) {
    return false;
  }
  std::vector<Fx3RegisterEntry> entries(chip_count);
  for (std::size_t i = 0; i < chip_count; ++i) {
    entries[i].chip_id = static_cast<std::uint8_t>(i);
    entries[i].reg_value = reg_value;
  }
  return EncodeReg0Command(adm_select, entries, out);
}

bool EncodeThresholdDataCommand(
    std::uint8_t adm_select,
    std::uint8_t chip_ram_select,
    const std::array<std::uint32_t, kFx3ChannelsPerChip>& absolute_thresholds,
    ThresholdConvention convention,
    std::vector<std::byte>& out) {
  out.clear();
  ThresholdDataCmdMsg msg;
  if (!BuildThresholdDataMsg(adm_select, chip_ram_select, absolute_thresholds, true, convention,
                             msg)) {
    return false;
  }
  return SerializeHostCommandToVector(msg, out);
}

bool EncodeThresholdDataCommand(
    std::uint8_t adm_select,
    std::uint8_t chip_ram_select,
    const std::array<std::uint32_t, kFx3ChannelsPerChip>& absolute_thresholds,
    ThresholdConvention convention,
    MutableByteSpan out,
    std::size_t& out_written) noexcept {
  out_written = 0;
  ThresholdDataCmdMsg msg;
  if (!BuildThresholdDataMsg(adm_select, chip_ram_select, absolute_thresholds, true, convention,
                             msg)) {
    return false;
  }
  return SerializeHostCommandToSpan(msg, out, out_written);
}

bool EncodeThresholdDataRawCommand(
    std::uint8_t adm_select,
    std::uint8_t chip_ram_select,
    const std::array<std::uint32_t, kFx3ChannelsPerChip>& wire_thresholds,
    std::vector<std::byte>& out) {
  out.clear();
  ThresholdDataCmdMsg msg;
  if (!BuildThresholdDataMsg(adm_select, chip_ram_select, wire_thresholds, false,
                             ThresholdConvention::kLabAbsolute, msg)) {
    return false;
  }
  return SerializeHostCommandToVector(msg, out);
}

bool EncodeThresholdCountCommand(std::uint8_t adm_select,
                                 std::uint8_t threshold_count,
                                 std::vector<std::byte>& out) {
  if (adm_select == 0U) {
    out.clear();
    return false;
  }
  return EncodeShortCommandImpl(adm_select, Fx3CommandOp::kWriteThresholdCount, threshold_count,
                                out);
}

bool EncodeThresholdCountCommand(std::uint8_t adm_select,
                                 std::uint8_t threshold_count,
                                 MutableByteSpan out,
                                 std::size_t& out_written) noexcept {
  if (adm_select == 0U) {
    out_written = 0;
    return false;
  }
  return EncodeShortCommandImpl(adm_select, Fx3CommandOp::kWriteThresholdCount, threshold_count,
                                out, out_written);
}

bool EncodeAcquisitionModeCommand(std::uint8_t adm_select,
                                  Fx3AcquisitionMode mode,
                                  std::vector<std::byte>& out) {
  if (adm_select == 0U ||
      (mode != Fx3AcquisitionMode::kBaseline && mode != Fx3AcquisitionMode::kCosmic)) {
    out.clear();
    return false;
  }
  return EncodeShortCommandImpl(adm_select, Fx3CommandOp::kSetAcquisitionMode,
                                static_cast<std::uint8_t>(mode), out);
}

bool EncodeAcquisitionModeCommand(std::uint8_t adm_select,
                                  Fx3AcquisitionMode mode,
                                  MutableByteSpan out,
                                  std::size_t& out_written) noexcept {
  if (adm_select == 0U ||
      (mode != Fx3AcquisitionMode::kBaseline && mode != Fx3AcquisitionMode::kCosmic)) {
    out_written = 0;
    return false;
  }
  return EncodeShortCommandImpl(adm_select, Fx3CommandOp::kSetAcquisitionMode,
                                static_cast<std::uint8_t>(mode), out, out_written);
}

bool EncodeStartCommand(std::uint8_t adm_select, std::vector<std::byte>& out) {
  if (adm_select == 0U) {
    out.clear();
    return false;
  }
  return EncodeShortCommandImpl(adm_select, Fx3CommandOp::kStartStop, 0x01U, out);
}

bool EncodeStartCommand(std::uint8_t adm_select,
                        MutableByteSpan out,
                        std::size_t& out_written) noexcept {
  if (adm_select == 0U) {
    out_written = 0;
    return false;
  }
  return EncodeShortCommandImpl(adm_select, Fx3CommandOp::kStartStop, 0x01U, out, out_written);
}

bool EncodeStopCommand(std::vector<std::byte>& out, std::uint8_t adm_select) {
  if (adm_select == 0U) {
    out.clear();
    return false;
  }
  return EncodeShortCommandImpl(adm_select, Fx3CommandOp::kStartStop, 0x00U, out);
}

bool EncodeStopCommand(MutableByteSpan out,
                       std::size_t& out_written,
                       std::uint8_t adm_select) noexcept {
  if (adm_select == 0U) {
    out_written = 0;
    return false;
  }
  return EncodeShortCommandImpl(adm_select, Fx3CommandOp::kStartStop, 0x00U, out, out_written);
}

bool EncodeTriggerLayersCommand(std::uint8_t trigger_layer_count, std::vector<std::byte>& out) {
  return EncodeShortCommandImpl(kFx3TriggerLayersAdmSelect, Fx3CommandOp::kSetTriggerLayers,
                                trigger_layer_count, out);
}

bool EncodeTriggerLayersCommand(std::uint8_t trigger_layer_count,
                                MutableByteSpan out,
                                std::size_t& out_written) noexcept {
  return EncodeShortCommandImpl(kFx3TriggerLayersAdmSelect, Fx3CommandOp::kSetTriggerLayers,
                                trigger_layer_count, out, out_written);
}

bool DecodeUsbFrameDiagnostics(ByteSpan usb_frame,
                               std::uint64_t unwrapped_ticks,
                               std::uint64_t observed_mono_ns,
                               ParseDiagnosticsRecord& out) noexcept {
  out = ParseDiagnosticsRecord{};
  out.unwrapped_ticks = unwrapped_ticks;
  out.observed_at_mono_ns = observed_mono_ns;
  out.byte_length = static_cast<std::uint32_t>(usb_frame.size);
  out.crc_ok = false;
  out.sync_ok = false;

  if (usb_frame.data == nullptr || usb_frame.size < kMinUsbFrameBytes ||
      (usb_frame.size % 4U) != 0U) {
    out.error_flags |= kFx3ParseErrInvalidSize;
    return false;
  }

  const auto* const bytes = reinterpret_cast<const std::uint8_t*>(usb_frame.data);

  // 1. Parse USB Frame header (DW 0..2, 12 bytes) via CommsChampion Bundle.
  UsbHeaderBundle usb_hdr;
  const std::uint8_t* iter = bytes;
  if (usb_hdr.read(iter, kUsbHeaderBytes) != comms::ErrorStatus::Success) {
    out.error_flags |= kFx3ParseErrInvalidSize;
    return false;
  }
  const std::uint32_t usb_prefix = std::get<0>(usb_hdr.value()).value();
  const std::uint8_t trigger_mode = std::get<1>(usb_hdr.value()).value();
  const std::uint16_t frame_index = std::get<2>(usb_hdr.value()).value();
  const std::uint8_t dw1_marker = std::get<3>(usb_hdr.value()).value();
  const std::uint8_t adm_index = std::get<4>(usb_hdr.value()).value();
  const std::uint32_t dcm_sync_id = std::get<5>(usb_hdr.value()).value();

  out.frame_index = frame_index;

  if (usb_prefix != kUsbHeaderPrefix24 ||
      (trigger_mode != kFx3UsbModeCosmic && trigger_mode != kFx3UsbModeBaseline) ||
      dw1_marker != kFx3UsbDw1Marker || adm_index > kMaxAdmIndex) {
    out.error_flags |= kFx3ParseErrBadUsbHeader;
  }

  // 2. Parse ADM Frame header (DW 3..6, 16 bytes) via CommsChampion Bundle.
  AdmHeaderBundle adm_hdr;
  if (adm_hdr.read(iter, kAdmHeaderBytes) != comms::ErrorStatus::Success) {
    out.error_flags |= kFx3ParseErrInvalidSize;
    return false;
  }
  const std::uint16_t adm_prefix = std::get<0>(adm_hdr.value()).value();
  const std::uint16_t frame_length_words = std::get<1>(adm_hdr.value()).value();
  const std::uint32_t adm_sync_id = std::get<3>(adm_hdr.value()).value();
  const std::uint32_t adm_byte_length = std::get<4>(adm_hdr.value()).value();

  out.sync_ok = (dcm_sync_id == adm_sync_id);
  if (!out.sync_ok) {
    out.error_flags |= kFx3ParseErrSyncMismatch;
  }

  const bool adm_header_ok =
      (adm_prefix == kFx3AdmHeaderPrefixBe) &&
      ((adm_byte_length % 4U) == 0U) &&
      (frame_length_words >= 5U) &&
      (static_cast<std::uint32_t>(frame_length_words) == (adm_byte_length / 4U) + 5U);
  if (!adm_header_ok) {
    out.error_flags |= kFx3ParseErrBadAdmHeader;
  }

  const std::size_t expected_total_bytes =
      kUsbHeaderBytes + kAdmHeaderBytes + static_cast<std::size_t>(adm_byte_length) +
      kUsbFooterBytes;
  if (expected_total_bytes != usb_frame.size) {
    out.error_flags |= kFx3ParseErrInvalidSize;
  }

  // 3. Parse USB/ADM trailers, device timestamp, and CRC-32/MPEG-2 (last 16 bytes).
  UsbFooterBundle footer;
  const std::uint8_t* footer_iter = bytes + (usb_frame.size - kUsbFooterBytes);
  if (footer.read(footer_iter, kUsbFooterBytes) != comms::ErrorStatus::Success) {
    out.error_flags |= kFx3ParseErrInvalidSize;
    return false;
  }
  const std::uint32_t adm_trailer = std::get<0>(footer.value()).value();
  const std::uint32_t device_timestamp = std::get<1>(footer.value()).value();
  const std::uint32_t usb_trailer = std::get<2>(footer.value()).value();
  const std::uint32_t wire_crc = std::get<3>(footer.value()).value();

  out.device_timestamp_ticks = device_timestamp;

  if (adm_trailer != kFx3AdmTrailerBe) {
    out.error_flags |= kFx3ParseErrBadAdmTrailer;
  }
  if (usb_trailer != kFx3UsbTrailerBe) {
    out.error_flags |= kFx3ParseErrBadUsbTrailer;
  }

  const std::uint8_t* crc_iter = bytes;
  const std::uint32_t calc_crc = Crc32Mpeg2Calc{}(crc_iter, usb_frame.size - 4U);
  out.crc_ok = (calc_crc == wire_crc);
  if (!out.crc_ok) {
    out.error_flags |= kFx3ParseErrCrcMismatch;
  }

  // 4. Bind zero-copy CommsChampion OrigDataView over embedded ChipFrame[] bytes.
  if (!adm_header_ok || expected_total_bytes != usb_frame.size) {
    return false;
  }

  ChipPayloadViewField chip_payload_view;
  if (chip_payload_view.read(iter, static_cast<std::size_t>(adm_byte_length)) !=
      comms::ErrorStatus::Success) {
    out.error_flags |= kFx3ParseErrInvalidSize;
    return false;
  }

  const auto raw_chips = chip_payload_view.value();
  if (raw_chips.empty()) {
    out.error_flags |= kFx3ParseErrEmptyAdmChips;
    return false;
  }

  const std::uint8_t* cptr = raw_chips.data();
  const std::uint8_t* const cend = cptr + raw_chips.size();
  bool captured_first_chip = false;

  while (cptr < cend) {
    const std::size_t rem = static_cast<std::size_t>(cend - cptr);
    if (rem < 8U) {
      out.error_flags |= kFx3ParseErrBadChipHeader;
      break;
    }

    ChipHeaderBundle chip_hdr;
    const std::uint8_t* cur = cptr;
    if (chip_hdr.read(cur, 8U) != comms::ErrorStatus::Success) {
      out.error_flags |= kFx3ParseErrBadChipHeader;
      break;
    }

    const std::uint8_t hdr_fa = std::get<0>(chip_hdr.value()).value();
    const std::uint8_t ram_id = std::get<2>(chip_hdr.value()).value();
    const std::uint8_t word_count = std::get<3>(chip_hdr.value()).value();
    const std::uint16_t temp_prefix = std::get<4>(chip_hdr.value()).value();
    const std::uint16_t temp_raw = std::get<5>(chip_hdr.value()).value();

    if (hdr_fa != kFx3ChipHeaderByte || word_count < kMinChipWordCount ||
        word_count > kMaxChipWordCount) {
      out.error_flags |= kFx3ParseErrBadChipHeader;
      break;
    }

    const std::size_t chip_bytes = (static_cast<std::size_t>(word_count) + 1U) * 4U;
    if (chip_bytes > rem) {
      out.error_flags |= kFx3ParseErrBadChipHeader;
      break;
    }

    if (ram_id > kMaxAcquisitionRamId || temp_prefix != kFx3ChipTempPrefixBe) {
      out.error_flags |= kFx3ParseErrBadChipHeader;
    }

    const std::size_t num_hits = static_cast<std::size_t>(word_count - kMinChipWordCount);
    HitSampleField hit_field;
    for (std::size_t i = 0; i < num_hits; ++i) {
      if (hit_field.read(cur, 4U) != comms::ErrorStatus::Success) {
        out.error_flags |= kFx3ParseErrBadChipHeader;
        break;
      }
      const std::uint8_t chn_id = std::get<0>(hit_field.value()).value();
      // Strict 1-based channel IDs 0x01..0x80 (1..128):
      // 0x00 is TEMP, 0x81 is SR+VT, 0x82 is CR0, 0x83 is CR1.
      if (chn_id < kMinDataChannelId || chn_id > kMaxDataChannelId) {
        out.error_flags |= kFx3ParseErrBadHitChannel;
      }
    }

    ChipTrailerBundle chip_trl;
    if (chip_trl.read(cur, 12U) != comms::ErrorStatus::Success) {
      out.error_flags |= kFx3ParseErrBadChipTrailer;
      break;
    }

    const std::uint8_t tag81 = std::get<0>(chip_trl.value()).value();
    const std::uint8_t sr = std::get<1>(chip_trl.value()).value();
    const std::uint16_t vt = std::get<2>(chip_trl.value()).value();
    const std::uint8_t tag82 = std::get<3>(chip_trl.value()).value();
    const std::uint32_t cr0 = std::get<4>(chip_trl.value()).value();
    const std::uint8_t tag83 = std::get<5>(chip_trl.value()).value();
    const std::uint32_t cr1 = std::get<6>(chip_trl.value()).value();

    if (tag81 != kChipTagSrVt || tag82 != kChipTagCr0 || tag83 != kChipTagCr1) {
      out.error_flags |= kFx3ParseErrBadChipTrailer;
    }

    if (!captured_first_chip) {
      out.temp_raw = temp_raw;
      out.sr_raw = static_cast<std::uint16_t>(sr);
      out.vt_raw = vt;
      out.cr0_raw = static_cast<std::uint16_t>(cr0 & 0xFFFFU);
      out.cr1_raw = static_cast<std::uint16_t>(cr1 & 0xFFFFU);
      captured_first_chip = true;
    }

    ++out.chip_frame_count;
    out.hit_count += static_cast<std::uint32_t>(num_hits);
    cptr += chip_bytes;
  }

  return out.error_flags == kFx3ParseErrNone;
}

}  // namespace muon::daq
