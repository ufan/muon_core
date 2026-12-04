#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "muon/daq/hardware/fx3_protocol.hh"
#include "muon/daq/hardware/fx3_stream_demuxer.hh"
#include "muon/daq/hardware/fx3_wire_codec.hh"
#include "muon/daq/persistence/raw_segment.hh"
#include "muon/daq/types/time.hh"

namespace {

using muon::daq::ByteSpan;
using muon::daq::Clock;
using muon::daq::ComputeCrc32Mpeg2;
using muon::daq::ComputeFx3ThresholdWireValue;
using muon::daq::ConvertFx3ThresholdToWire;
using muon::daq::DecodeUsbFrameDiagnostics;
using muon::daq::DemuxFrameMeta;
using muon::daq::EncodeAcquisitionModeCommand;
using muon::daq::EncodeCheckCommand;
using muon::daq::EncodeReg0Command;
using muon::daq::EncodeReg0UniformCommand;
using muon::daq::EncodeReg1Command;
using muon::daq::EncodeReg1UniformCommand;
using muon::daq::EncodeStartCommand;
using muon::daq::EncodeStopCommand;
using muon::daq::EncodeThresholdCountCommand;
using muon::daq::EncodeThresholdDataCommand;
using muon::daq::EncodeThresholdDataRawCommand;
using muon::daq::EncodeTriggerLayersCommand;
using muon::daq::Fx3AcquisitionMode;
using muon::daq::Fx3RegisterEntry;
using muon::daq::Fx3StreamDemuxer;
using muon::daq::IDemuxSink;
using muon::daq::IsSupportedFx3CommandOp;
using muon::daq::IsValidFx3CommandLength;
using muon::daq::kFx3ChannelsPerChip;
using muon::daq::kFx3DefaultReg0;
using muon::daq::kFx3DefaultReg1;
using muon::daq::kFx3MaxUInt24;
using muon::daq::kFx3ParseErrBadAdmTrailer;
using muon::daq::kFx3ParseErrBadChipHeader;
using muon::daq::kFx3ParseErrBadChipTrailer;
using muon::daq::kFx3ParseErrBadHitChannel;
using muon::daq::kFx3ParseErrBadUsbTrailer;
using muon::daq::kFx3ParseErrCrcMismatch;
using muon::daq::kFx3ParseErrInvalidSize;
using muon::daq::kFx3ParseErrNone;
using muon::daq::kFx3ParseErrSyncMismatch;
using muon::daq::kFx3PedestalCenter;
using muon::daq::kFx3ThresholdDataFrameBytes;
using muon::daq::MutableByteSpan;
using muon::daq::ParseDiagnosticsRecord;
using muon::daq::ThresholdConvention;
using muon::daq::TimePoint;
using muon::daq::WrappingTickUnwrapper32;

std::uint8_t ByteAt(const std::vector<std::byte>& buf, std::size_t idx) {
  return static_cast<std::uint8_t>(buf[idx]);
}

void WriteBe32(std::byte* dst, std::uint32_t v) noexcept {
  dst[0] = static_cast<std::byte>((v >> 24U) & 0xFFU);
  dst[1] = static_cast<std::byte>((v >> 16U) & 0xFFU);
  dst[2] = static_cast<std::byte>((v >> 8U) & 0xFFU);
  dst[3] = static_cast<std::byte>(v & 0xFFU);
}

void UpdateFrameCrc(std::vector<std::byte>& frame) {
  const std::uint32_t crc = ComputeCrc32Mpeg2(ByteSpan{frame.data(), frame.size() - 4U});
  WriteBe32(frame.data() + frame.size() - 4U, crc);
}

std::vector<std::byte> ReadFileBytes(const std::string& path) {
  std::ifstream in(path, std::ios::binary | std::ios::ate);
  if (!in) {
    return {};
  }
  const auto sz = static_cast<std::size_t>(in.tellg());
  std::vector<std::byte> buf(sz);
  in.seekg(0, std::ios::beg);
  if (sz > 0) {
    in.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(sz));
  }
  return buf;
}

std::string ResolveFixturePath(const char* filename) {
  std::vector<std::string> candidates;
#ifdef MUON_DAQ_TESTS_SOURCE_DIR
  candidates.push_back(std::string(MUON_DAQ_TESTS_SOURCE_DIR) + "/fixtures/" + filename);
#endif
  candidates.push_back(std::string("core/daq/tests/fixtures/") + filename);
  candidates.push_back(std::string("tests/fixtures/") + filename);
  candidates.push_back(std::string("../core/daq/tests/fixtures/") + filename);
  for (const auto& p : candidates) {
    std::ifstream probe(p, std::ios::binary);
    if (probe.good()) {
      return p;
    }
  }
  return candidates.front();
}

bool TestCommandPolicyAndEncoders() {
  // 1. Normative opcode whitelist & length constraint (len % 512 != 0).
  for (std::uint8_t op = 0x01; op <= 0x07; ++op) {
    if (!IsSupportedFx3CommandOp(op)) {
      std::cerr << "expected normative op 0x" << std::hex << static_cast<int>(op) << " supported\n";
      return false;
    }
  }
  if (!IsSupportedFx3CommandOp(0x81U)) {
    std::cerr << "expected 0x81 supported\n";
    return false;
  }
  if (IsSupportedFx3CommandOp(0x00U) || IsSupportedFx3CommandOp(0x08U) ||
      IsSupportedFx3CommandOp(0x82U) || IsSupportedFx3CommandOp(0xFEU) ||
      IsSupportedFx3CommandOp(0xFFU)) {
    std::cerr << "unsupported/reserved op unexpectedly accepted\n";
    return false;
  }

  if (!IsValidFx3CommandLength(4U) || !IsValidFx3CommandLength(28U) ||
      !IsValidFx3CommandLength(100U) || !IsValidFx3CommandLength(516U) ||
      IsValidFx3CommandLength(0U) || IsValidFx3CommandLength(3U) ||
      IsValidFx3CommandLength(512U) || IsValidFx3CommandLength(1024U)) {
    std::cerr << "IsValidFx3CommandLength check failed\n";
    return false;
  }

  // 2. Check (0x01): FA FF 01 00
  {
    std::vector<std::byte> cmd;
    if (!EncodeCheckCommand(cmd) || cmd.size() != 4U ||
        ByteAt(cmd, 0) != 0xFAU || ByteAt(cmd, 1) != 0xFFU ||
        ByteAt(cmd, 2) != 0x01U || ByteAt(cmd, 3) != 0x00U) {
      std::cerr << "EncodeCheckCommand mismatch\n";
      return false;
    }
    std::array<std::byte, 4> span_buf{};
    std::size_t written = 0;
    if (!EncodeCheckCommand(MutableByteSpan{span_buf.data(), span_buf.size()}, written) ||
        written != 4U ||
        !std::equal(cmd.begin(), cmd.end(), span_buf.begin())) {
      std::cerr << "EncodeCheckCommand span mismatch\n";
      return false;
    }
  }

  // 3. Reg1 (0x02) and Reg0 (0x03) + strict 512-byte multiple rejection (127 / 255 chips).
  {
    std::vector<std::byte> reg1;
    if (!EncodeReg1UniformCommand(0x07U, 6U, kFx3DefaultReg1, reg1) || reg1.size() != 28U ||
        ByteAt(reg1, 0) != 0xFAU || ByteAt(reg1, 1) != 0x07U ||
        ByteAt(reg1, 2) != 0x02U || ByteAt(reg1, 3) != 0x00U ||
        ByteAt(reg1, 4) != 0x00U || ByteAt(reg1, 5) != 0xACU ||
        ByteAt(reg1, 6) != 0x08U || ByteAt(reg1, 7) != 0x37U ||
        ByteAt(reg1, 24) != 0x05U || ByteAt(reg1, 25) != 0xACU ||
        ByteAt(reg1, 26) != 0x08U || ByteAt(reg1, 27) != 0x37U) {
      std::cerr << "EncodeReg1UniformCommand 6-chip mismatch\n";
      return false;
    }

    std::vector<std::byte> reg0;
    if (!EncodeReg0UniformCommand(0x01U, 6U, kFx3DefaultReg0, reg0) || reg0.size() != 28U ||
        ByteAt(reg0, 0) != 0xFAU || ByteAt(reg0, 1) != 0x01U ||
        ByteAt(reg0, 2) != 0x03U || ByteAt(reg0, 3) != 0x00U ||
        ByteAt(reg0, 4) != 0x00U || ByteAt(reg0, 5) != 0x80U ||
        ByteAt(reg0, 6) != 0x01U || ByteAt(reg0, 7) != 0x0FU) {
      std::cerr << "EncodeReg0UniformCommand 6-chip mismatch\n";
      return false;
    }

    // 24 chips = 100 bytes (valid, 100 % 512 != 0).
    std::vector<std::byte> reg1_24;
    if (!EncodeReg1UniformCommand(0x01U, 24U, kFx3DefaultReg1, reg1_24) || reg1_24.size() != 100U) {
      std::cerr << "EncodeReg1UniformCommand 24-chip failed\n";
      return false;
    }

    // 127 chips -> 4 + 127*4 = 512 bytes: MUST BE REJECTED!
    std::vector<std::byte> bad_512;
    if (EncodeReg1UniformCommand(0x01U, 127U, kFx3DefaultReg1, bad_512) || !bad_512.empty()) {
      std::cerr << "127-chip Reg1 (512 B) was not rejected\n";
      return false;
    }
    if (EncodeReg0UniformCommand(0x01U, 127U, kFx3DefaultReg0, bad_512) || !bad_512.empty()) {
      std::cerr << "127-chip Reg0 (512 B) was not rejected\n";
      return false;
    }
    // 255 chips -> 4 + 255*4 = 1024 bytes: MUST BE REJECTED!
    if (EncodeReg1UniformCommand(0x01U, 255U, kFx3DefaultReg1, bad_512) || !bad_512.empty()) {
      std::cerr << "255-chip Reg1 (1024 B) was not rejected\n";
      return false;
    }
    // Empty entries, adm_select == 0, or reg_value > 24 bits: MUST BE REJECTED!
    std::vector<Fx3RegisterEntry> empty_entries;
    if (EncodeReg1Command(0x01U, empty_entries, bad_512)) {
      std::cerr << "empty Reg1 was not rejected\n";
      return false;
    }
    std::vector<Fx3RegisterEntry> overflow_entry = {{0U, kFx3MaxUInt24 + 1U}};
    if (EncodeReg0Command(0x01U, overflow_entry, bad_512) ||
        EncodeReg1UniformCommand(0x00U, 6U, kFx3DefaultReg1, bad_512)) {
      std::cerr << "overflow reg_value or adm_select=0 was not rejected\n";
      return false;
    }
  }

  // 4. Th_data (0x04): 516 B, 0-based 0x00..0x7F, kLabAbsolute vs kFieldRelative.
  {
    std::uint32_t lab_word = 0;
    std::uint32_t field_word = 0;
    // Lab: floor(0x4000 - 3 * 12.5) = floor(16384 - 37.5) = 16346 = 0x3FDA
    if (!ComputeFx3ThresholdWireValue(16384.0, 12.5, 3.0, ThresholdConvention::kLabAbsolute,
                                      lab_word) ||
        lab_word != 16346U) {
      std::cerr << "ComputeFx3ThresholdWireValue kLabAbsolute failed (got " << lab_word << ")\n";
      return false;
    }
    // Field: floor(16420.4 + 3 * 12.5) - 0x4000 = floor(16457.9) - 16384 = 73
    if (!ComputeFx3ThresholdWireValue(16420.4, 12.5, 3.0, ThresholdConvention::kFieldRelative,
                                      field_word) ||
        field_word != 73U) {
      std::cerr << "ComputeFx3ThresholdWireValue kFieldRelative failed (got " << field_word << ")\n";
      return false;
    }

    std::array<std::uint32_t, kFx3ChannelsPerChip> abs_thresholds{};
    for (std::size_t ch = 0; ch < kFx3ChannelsPerChip; ++ch) {
      abs_thresholds[ch] = kFx3PedestalCenter + 0x0120U + static_cast<std::uint32_t>(ch);
    }

    std::vector<std::byte> th_lab;
    if (!EncodeThresholdDataCommand(0x02U, 3U, abs_thresholds, ThresholdConvention::kLabAbsolute,
                                    th_lab) ||
        th_lab.size() != kFx3ThresholdDataFrameBytes ||
        ByteAt(th_lab, 0) != 0xFAU || ByteAt(th_lab, 1) != 0x02U ||
        ByteAt(th_lab, 2) != 0x04U || ByteAt(th_lab, 3) != 0x03U) {
      std::cerr << "EncodeThresholdDataCommand kLabAbsolute header/size mismatch\n";
      return false;
    }

    std::vector<std::byte> th_field;
    if (!EncodeThresholdDataCommand(0x02U, 3U, abs_thresholds, ThresholdConvention::kFieldRelative,
                                    th_field) ||
        th_field.size() != kFx3ThresholdDataFrameBytes) {
      std::cerr << "EncodeThresholdDataCommand kFieldRelative failed\n";
      return false;
    }

    for (std::size_t ch = 0; ch < kFx3ChannelsPerChip; ++ch) {
      const std::size_t off = 4U + (ch * 4U);
      if (ByteAt(th_lab, off) != static_cast<std::uint8_t>(ch) ||
          ByteAt(th_field, off) != static_cast<std::uint8_t>(ch)) {
        std::cerr << "Th_data channel ID is not 0-based 0x00..0x7F at ch=" << ch << "\n";
        return false;
      }
      const std::uint32_t lab_v =
          (static_cast<std::uint32_t>(ByteAt(th_lab, off + 1)) << 16U) |
          (static_cast<std::uint32_t>(ByteAt(th_lab, off + 2)) << 8U) |
          static_cast<std::uint32_t>(ByteAt(th_lab, off + 3));
      const std::uint32_t field_v =
          (static_cast<std::uint32_t>(ByteAt(th_field, off + 1)) << 16U) |
          (static_cast<std::uint32_t>(ByteAt(th_field, off + 2)) << 8U) |
          static_cast<std::uint32_t>(ByteAt(th_field, off + 3));
      if (lab_v != abs_thresholds[ch] || field_v != (abs_thresholds[ch] - kFx3PedestalCenter)) {
        std::cerr << "Th_data payload mismatch at ch=" << ch << "\n";
        return false;
      }
    }

    // Field-relative underflow (< 0x4000) MUST fail cleanly.
    std::array<std::uint32_t, kFx3ChannelsPerChip> underflow_th = abs_thresholds;
    underflow_th[17] = kFx3PedestalCenter - 1U;
    std::vector<std::byte> bad_th;
    if (EncodeThresholdDataCommand(0x02U, 0U, underflow_th, ThresholdConvention::kFieldRelative,
                                   bad_th) ||
        !bad_th.empty()) {
      std::cerr << "kFieldRelative underflow was not rejected\n";
      return false;
    }

    // Raw threshold encoder checks 24-bit limit and emits exact wire bytes.
    std::array<std::uint32_t, kFx3ChannelsPerChip> raw_th{};
    raw_th.fill(0x000055U);
    std::vector<std::byte> th_raw;
    if (!EncodeThresholdDataRawCommand(0x04U, 5U, raw_th, th_raw) || th_raw.size() != 516U ||
        ByteAt(th_raw, 4) != 0x00U || ByteAt(th_raw, 7) != 0x55U ||
        ByteAt(th_raw, 512) != 0x7FU || ByteAt(th_raw, 515) != 0x55U) {
      std::cerr << "EncodeThresholdDataRawCommand mismatch\n";
      return false;
    }

    // ConvertFx3ThresholdToWire sanity check.
    std::uint32_t conv = 0;
    if (!ConvertFx3ThresholdToWire(0x004123U, ThresholdConvention::kFieldRelative, conv) ||
        conv != 0x000123U ||
        !ConvertFx3ThresholdToWire(0x003F00U, ThresholdConvention::kLabAbsolute, conv) ||
        conv != 0x003F00U) {
      std::cerr << "ConvertFx3ThresholdToWire mismatch\n";
      return false;
    }
  }

  // 5. Th_num (0x05), AcquisitionMode (0x06), Start/Stop (0x07), TriggerLayers (0x81).
  {
    std::vector<std::byte> cmd;
    if (!EncodeThresholdCountCommand(0x07U, 2U, cmd) || cmd.size() != 4U ||
        ByteAt(cmd, 0) != 0xFAU || ByteAt(cmd, 1) != 0x07U ||
        ByteAt(cmd, 2) != 0x05U || ByteAt(cmd, 3) != 0x02U) {
      std::cerr << "EncodeThresholdCountCommand mismatch\n";
      return false;
    }
    if (!EncodeAcquisitionModeCommand(0x07U, Fx3AcquisitionMode::kBaseline, cmd) ||
        ByteAt(cmd, 2) != 0x06U || ByteAt(cmd, 3) != 0x00U) {
      std::cerr << "EncodeAcquisitionModeCommand baseline mismatch\n";
      return false;
    }
    if (!EncodeAcquisitionModeCommand(0x07U, Fx3AcquisitionMode::kCosmic, cmd) ||
        ByteAt(cmd, 2) != 0x06U || ByteAt(cmd, 3) != 0x01U) {
      std::cerr << "EncodeAcquisitionModeCommand cosmic mismatch\n";
      return false;
    }
    if (!EncodeStartCommand(0x07U, cmd) ||
        ByteAt(cmd, 0) != 0xFAU || ByteAt(cmd, 1) != 0x07U ||
        ByteAt(cmd, 2) != 0x07U || ByteAt(cmd, 3) != 0x01U) {
      std::cerr << "EncodeStartCommand mismatch\n";
      return false;
    }
    if (!EncodeStopCommand(cmd) ||
        ByteAt(cmd, 0) != 0xFAU || ByteAt(cmd, 1) != 0xFFU ||
        ByteAt(cmd, 2) != 0x07U || ByteAt(cmd, 3) != 0x00U) {
      std::cerr << "EncodeStopCommand default broadcast mismatch\n";
      return false;
    }
    if (!EncodeTriggerLayersCommand(3U, cmd) ||
        ByteAt(cmd, 0) != 0xFAU || ByteAt(cmd, 1) != 0x00U ||
        ByteAt(cmd, 2) != 0x81U || ByteAt(cmd, 3) != 0x03U) {
      std::cerr << "EncodeTriggerLayersCommand mismatch\n";
      return false;
    }
    if (EncodeStartCommand(0x00U, cmd) || EncodeStopCommand(cmd, 0x00U) ||
        EncodeThresholdCountCommand(0x00U, 1U, cmd) ||
        EncodeAcquisitionModeCommand(0x00U, Fx3AcquisitionMode::kCosmic, cmd)) {
      std::cerr << "adm_select=0 front-end command was not rejected\n";
      return false;
    }
  }

  return true;
}

struct FixtureCheckSink final : IDemuxSink {
  WrappingTickUnwrapper32 unwrapper;
  std::size_t usb_frames{0};
  std::size_t status_frames{0};
  std::uint64_t total_chips{0};
  std::uint64_t total_hits{0};
  std::uint64_t prev_unwrapped{0};
  bool first_frame_captured{false};
  ParseDiagnosticsRecord first_diag{};
  std::vector<std::byte> first_usb_frame;
  bool any_decode_failure{false};

  void OnControlStatusBytes(ByteSpan, TimePoint) override { ++status_frames; }

  void OnAcquisitionFrame(ByteSpan frame, const DemuxFrameMeta& meta, TimePoint) override {
    const std::uint64_t unwrapped = unwrapper.Unwrap(meta.device_timestamp_ticks);
    const std::uint64_t mono_ns = 1000000000ULL + (usb_frames * 1000ULL);
    ParseDiagnosticsRecord diag{};
    const bool ok = DecodeUsbFrameDiagnostics(frame, unwrapped, mono_ns, diag);
    if (!ok || !diag.crc_ok || !diag.sync_ok || diag.error_flags != kFx3ParseErrNone ||
        diag.frame_index != meta.frame_index ||
        diag.device_timestamp_ticks != meta.device_timestamp_ticks ||
        diag.unwrapped_ticks != unwrapped ||
        diag.byte_length != static_cast<std::uint32_t>(frame.size) ||
        diag.observed_at_mono_ns != mono_ns ||
        diag.chip_frame_count != 6U ||
        diag.cr0_raw != 0x010FU ||
        diag.cr1_raw != 0x0837U) {
      any_decode_failure = true;
    }
    if (usb_frames > 0 && unwrapped < prev_unwrapped) {
      any_decode_failure = true;
    }
    prev_unwrapped = unwrapped;
    if (!first_frame_captured) {
      first_frame_captured = true;
      first_diag = diag;
      first_usb_frame.assign(frame.data, frame.data + frame.size);
    }
    ++usb_frames;
    total_chips += diag.chip_frame_count;
    total_hits += diag.hit_count;
  }
};

bool TestFixtureDiagnosticsAndFaultInjection() {
  // 1. Baseline T0 fixture (f1_baseline_t0.dat): 198 USB frames, 6 chips * 128 channels each.
  {
    const std::string f1_path = ResolveFixturePath("f1_baseline_t0.dat");
    const std::vector<std::byte> raw = ReadFileBytes(f1_path);
    if (raw.size() != 640740U) {
      std::cerr << "failed to read f1_baseline_t0.dat at " << f1_path << " (size=" << raw.size()
                << ")\n";
      return false;
    }
    FixtureCheckSink sink;
    Fx3StreamDemuxer demuxer;
    demuxer.IngestChunk(ByteSpan{raw.data(), raw.size()}, Clock::now(), sink);
    demuxer.FinishStream();
    if (sink.any_decode_failure || sink.usb_frames != 198U || sink.status_frames != 3U ||
        sink.total_chips != 198U * 6U || sink.total_hits != 198U * 6U * 128U ||
        sink.first_diag.temp_raw != 0x5DA5U || sink.first_diag.sr_raw != 0x0004U ||
        sink.first_diag.vt_raw != 0xC207U || sink.first_diag.cr0_raw != 0x010FU ||
        sink.first_diag.cr1_raw != 0x0837U) {
      std::cerr << "f1_baseline_t0.dat diagnostics check failed (frames=" << sink.usb_frames
                << ", hits=" << sink.total_hits << ", fail=" << sink.any_decode_failure << ")\n";
      return false;
    }
  }

  // 2. Cosmic T0 fixture (f2_cosmic_t0.dat): 330 USB frames, 6 zero-suppressed chips, 1 ts wrap.
  std::vector<std::byte> sample_cosmic_frame;
  {
    const std::string f2_path = ResolveFixturePath("f2_cosmic_t0.dat");
    const std::vector<std::byte> raw = ReadFileBytes(f2_path);
    if (raw.size() != 129880U) {
      std::cerr << "failed to read f2_cosmic_t0.dat at " << f2_path << " (size=" << raw.size()
                << ")\n";
      return false;
    }
    FixtureCheckSink sink;
    Fx3StreamDemuxer demuxer;
    demuxer.IngestChunk(ByteSpan{raw.data(), raw.size()}, Clock::now(), sink);
    demuxer.FinishStream();
    if (sink.any_decode_failure || sink.usb_frames != 330U || sink.status_frames != 3U ||
        sink.total_chips != 330U * 6U || sink.unwrapper.wrap_count() != 1U ||
        sink.first_diag.temp_raw != 0x64F4U || sink.first_diag.sr_raw != 0x0002U ||
        sink.first_diag.vt_raw != 0xC269U || sink.first_diag.cr0_raw != 0x010FU ||
        sink.first_diag.cr1_raw != 0x0837U || sink.total_hits == 0U) {
      std::cerr << "f2_cosmic_t0.dat diagnostics check failed (frames=" << sink.usb_frames
                << ", wraps=" << sink.unwrapper.wrap_count() << ")\n";
      return false;
    }
    sample_cosmic_frame = std::move(sink.first_usb_frame);
  }

  // 3. Targeted fault injections on a verified cosmic USBFrame.
  // (a) Truncated / undersized input
  {
    ParseDiagnosticsRecord diag{};
    if (DecodeUsbFrameDiagnostics(ByteSpan{sample_cosmic_frame.data(), 20U}, 0, 0, diag) ||
        (diag.error_flags & kFx3ParseErrInvalidSize) == 0U) {
      std::cerr << "truncated frame not rejected with InvalidSize\n";
      return false;
    }
  }

  // (b) Single bit flip -> CRC-32/MPEG-2 mismatch
  {
    std::vector<std::byte> bad = sample_cosmic_frame;
    bad[35] ^= std::byte{0x01};
    ParseDiagnosticsRecord diag{};
    if (DecodeUsbFrameDiagnostics(ByteSpan{bad.data(), bad.size()}, 100, 200, diag) ||
        diag.crc_ok || (diag.error_flags & kFx3ParseErrCrcMismatch) == 0U) {
      std::cerr << "bit-flip did not flag CrcMismatch\n";
      return false;
    }
  }

  // (c) dcm_sync_id != adm_sync_id (with valid CRC) -> SyncMismatch
  {
    std::vector<std::byte> bad = sample_cosmic_frame;
    bad[23] ^= std::byte{0x01};
    UpdateFrameCrc(bad);
    ParseDiagnosticsRecord diag{};
    if (DecodeUsbFrameDiagnostics(ByteSpan{bad.data(), bad.size()}, 100, 200, diag) ||
        !diag.crc_ok || diag.sync_ok || (diag.error_flags & kFx3ParseErrSyncMismatch) == 0U) {
      std::cerr << "sync mismatch did not flag SyncMismatch\n";
      return false;
    }
  }

  // (d) Corrupted ADM trailer 0xFFFEAAAA (with valid CRC) -> BadAdmTrailer
  {
    std::vector<std::byte> bad = sample_cosmic_frame;
    bad[bad.size() - 13U] ^= std::byte{0x01};
    UpdateFrameCrc(bad);
    ParseDiagnosticsRecord diag{};
    if (DecodeUsbFrameDiagnostics(ByteSpan{bad.data(), bad.size()}, 100, 200, diag) ||
        !diag.crc_ok || (diag.error_flags & kFx3ParseErrBadAdmTrailer) == 0U) {
      std::cerr << "bad ADM trailer did not flag BadAdmTrailer\n";
      return false;
    }
  }

  // (e) Corrupted USB trailer 0xFFCC0000 (with valid CRC) -> BadUsbTrailer
  {
    std::vector<std::byte> bad = sample_cosmic_frame;
    bad[bad.size() - 5U] ^= std::byte{0x01};
    UpdateFrameCrc(bad);
    ParseDiagnosticsRecord diag{};
    if (DecodeUsbFrameDiagnostics(ByteSpan{bad.data(), bad.size()}, 100, 200, diag) ||
        !diag.crc_ok || (diag.error_flags & kFx3ParseErrBadUsbTrailer) == 0U) {
      std::cerr << "bad USB trailer did not flag BadUsbTrailer\n";
      return false;
    }
  }

  // (f) Strict 1-based hit channel ID check: 0x00 and 0x81 MUST be rejected (only 0x01..0x80 valid).
  // Chip 0 in sample_cosmic_frame starts at byte 28; first hit word starts at byte 28 + 8 = 36.
  for (const std::uint8_t bad_ch : {std::uint8_t{0x00U}, std::uint8_t{0x81U}}) {
    std::vector<std::byte> bad = sample_cosmic_frame;
    bad[36] = static_cast<std::byte>(bad_ch);
    UpdateFrameCrc(bad);
    ParseDiagnosticsRecord diag{};
    if (DecodeUsbFrameDiagnostics(ByteSpan{bad.data(), bad.size()}, 100, 200, diag) ||
        !diag.crc_ok || (diag.error_flags & kFx3ParseErrBadHitChannel) == 0U) {
      std::cerr << "invalid hit channel 0x" << std::hex << static_cast<int>(bad_ch)
                << " did not flag BadHitChannel\n";
      return false;
    }
  }

  // (g) Tampered chip word_count (ee != hits + 4) -> rejected with chip error flags.
  {
    std::vector<std::byte> bad = sample_cosmic_frame;
    bad[31] = static_cast<std::byte>(static_cast<std::uint8_t>(bad[31]) + 1U);
    UpdateFrameCrc(bad);
    ParseDiagnosticsRecord diag{};
    if (DecodeUsbFrameDiagnostics(ByteSpan{bad.data(), bad.size()}, 100, 200, diag) ||
        (diag.error_flags &
         (kFx3ParseErrBadChipHeader | kFx3ParseErrBadHitChannel | kFx3ParseErrBadChipTrailer)) ==
            0U) {
      std::cerr << "tampered word_count was not rejected\n";
      return false;
    }
  }

  // (h) Corrupted chip trailer tag 0x82 -> BadChipTrailer.
  {
    std::vector<std::byte> bad = sample_cosmic_frame;
    const std::size_t chip0_ee = static_cast<std::size_t>(bad[31]);
    const std::size_t tag82_off = 28U + (chip0_ee - 2U) * 4U + 4U;
    bad[tag82_off] = std::byte{0x84};
    UpdateFrameCrc(bad);
    ParseDiagnosticsRecord diag{};
    if (DecodeUsbFrameDiagnostics(ByteSpan{bad.data(), bad.size()}, 100, 200, diag) ||
        !diag.crc_ok || (diag.error_flags & kFx3ParseErrBadChipTrailer) == 0U) {
      std::cerr << "bad chip 0x82 trailer tag did not flag BadChipTrailer\n";
      return false;
    }
  }

  return true;
}

}  // namespace

int main() {
  if (!TestCommandPolicyAndEncoders()) {
    return EXIT_FAILURE;
  }
  if (!TestFixtureDiagnosticsAndFaultInjection()) {
    return EXIT_FAILURE;
  }
  std::cout << "fx3_wire_codec_test ok (f1_baseline_t0 + f2_cosmic_t0 + command encoders + fault injections)\n";
  return EXIT_SUCCESS;
}
