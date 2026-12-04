#include "muon/preprocess/fx3_board_frame_decoder.hh"

#include <cstddef>
#include <cstdint>

#include "muon/daq/hardware/fx3_protocol.hh"
#include "muon/daq/hardware/fx3_stream_demuxer.hh"

namespace muon::preprocess {

namespace {

constexpr std::size_t kUsbHeaderBytes = 12U;
constexpr std::size_t kAdmHeaderBytes = 16U;
constexpr std::size_t kUsbFooterBytes = 16U;
constexpr std::size_t kMinUsbFrameBytes = kUsbHeaderBytes + kAdmHeaderBytes + kUsbFooterBytes;
constexpr std::uint8_t kMaxAcquisitionRamId = 3U;
constexpr std::uint8_t kMinChipWordCount = 4U;
constexpr std::uint8_t kMaxChipWordCount = 132U;
constexpr std::uint8_t kChipTagSrVt = 0x81U;
constexpr std::uint8_t kChipTagCr0 = 0x82U;
constexpr std::uint8_t kChipTagCr1 = 0x83U;

[[nodiscard]] inline std::uint8_t ByteAt(const std::byte* p, std::size_t idx) noexcept {
  return static_cast<std::uint8_t>(p[idx]);
}

[[nodiscard]] inline std::uint16_t ReadBe16(const std::byte* p) noexcept {
  return static_cast<std::uint16_t>((static_cast<std::uint16_t>(ByteAt(p, 0)) << 8U) |
                                    static_cast<std::uint16_t>(ByteAt(p, 1)));
}

[[nodiscard]] inline std::uint32_t ReadBe24(const std::byte* p) noexcept {
  return (static_cast<std::uint32_t>(ByteAt(p, 0)) << 16U) |
         (static_cast<std::uint32_t>(ByteAt(p, 1)) << 8U) |
         static_cast<std::uint32_t>(ByteAt(p, 2));
}

[[nodiscard]] inline std::uint32_t ReadBe32(const std::byte* p) noexcept {
  return (static_cast<std::uint32_t>(ByteAt(p, 0)) << 24U) |
         (static_cast<std::uint32_t>(ByteAt(p, 1)) << 16U) |
         (static_cast<std::uint32_t>(ByteAt(p, 2)) << 8U) |
         static_cast<std::uint32_t>(ByteAt(p, 3));
}

inline void PutBe16(std::uint8_t* dst, std::uint16_t v) noexcept {
  dst[0] = static_cast<std::uint8_t>((v >> 8U) & 0xFFU);
  dst[1] = static_cast<std::uint8_t>(v & 0xFFU);
}

inline void PutBe32(std::uint8_t* dst, std::uint32_t v) noexcept {
  dst[0] = static_cast<std::uint8_t>((v >> 24U) & 0xFFU);
  dst[1] = static_cast<std::uint8_t>((v >> 16U) & 0xFFU);
  dst[2] = static_cast<std::uint8_t>((v >> 8U) & 0xFFU);
  dst[3] = static_cast<std::uint8_t>(v & 0xFFU);
}

inline void PutBe64(std::uint8_t* dst, std::uint64_t v) noexcept {
  for (std::size_t i = 0; i < 8U; ++i) {
    dst[i] = static_cast<std::uint8_t>((v >> (56U - i * 8U)) & 0xFFU);
  }
}

}  // namespace

void HashDecodedFrame(muon::daq::Sha256Hasher& hasher, const DecodedBoardFrame& frame) noexcept {
  // Fixed big-endian encoding of all mode-invariant scientific fields.
  // Intentionally excludes run_id, stream_id, host_receive_mono_ns, recorded_mono_ns,
  // clock_policy, and raw_stream_offset so live ZMQ and offline MCAP/.dat replay match.
  std::uint8_t hdr[54];
  std::size_t off = 0;
  hdr[off++] = frame.source_index;
  hdr[off++] = frame.trigger_mode;
  PutBe16(hdr + off, frame.frame_index);
  off += 2U;
  PutBe32(hdr + off, frame.trigger_id);
  off += 4U;
  PutBe32(hdr + off, frame.dcm_sync_id);
  off += 4U;
  PutBe32(hdr + off, frame.adm_sync_id);
  off += 4U;
  PutBe64(hdr + off, frame.event_key);
  off += 8U;
  PutBe32(hdr + off, frame.device_timestamp_ticks);
  off += 4U;
  PutBe64(hdr + off, frame.unwrapped_device_ticks);
  off += 8U;
  PutBe32(hdr + off, frame.raw_byte_length);
  off += 4U;
  hdr[off++] = frame.crc_ok ? 1U : 0U;
  hdr[off++] = frame.index_gap ? 1U : 0U;
  PutBe32(hdr + off, frame.validation_flags);
  off += 4U;
  PutBe32(hdr + off, frame.decode_warnings);
  off += 4U;
  PutBe32(hdr + off, static_cast<std::uint32_t>(frame.chips.size()));
  off += 4U;
  hasher.Update(hdr, off);

  for (const auto& chip : frame.chips) {
    std::uint8_t chdr[24];
    std::size_t coff = 0;
    chdr[coff++] = chip.chip_id;
    chdr[coff++] = chip.acquisition_ram_id;
    PutBe16(chdr + coff, chip.temp_raw);
    coff += 2U;
    PutBe16(chdr + coff, chip.vt_raw);
    coff += 2U;
    chdr[coff++] = chip.sr_raw;
    PutBe32(chdr + coff, chip.cr0_raw);
    coff += 4U;
    PutBe32(chdr + coff, chip.cr1_raw);
    coff += 4U;
    const std::uint8_t presence =
        static_cast<std::uint8_t>((chip.has_temp ? 1U : 0U) | (chip.has_vt ? 2U : 0U) |
                                  (chip.has_cr0 ? 4U : 0U) | (chip.has_cr1 ? 8U : 0U));
    chdr[coff++] = presence;
    PutBe32(chdr + coff, chip.chip_error_flags);
    coff += 4U;
    PutBe32(chdr + coff, static_cast<std::uint32_t>(chip.hits.size()));
    coff += 4U;
    hasher.Update(chdr, coff);

    for (const auto& hit : chip.hits) {
      std::uint8_t hbuf[10];
      hbuf[0] = hit.channel_id;
      PutBe32(hbuf + 1, hit.adc_raw);
      PutBe32(hbuf + 5, static_cast<std::uint32_t>(hit.adc_signed));
      hbuf[9] = hit.underflow_wrapped ? 1U : 0U;
      hasher.Update(hbuf, sizeof(hbuf));
    }
  }
}

void Fx3BoardFrameDecoder::Reset() noexcept { tick_unwrapper_.Reset(); }

bool Fx3BoardFrameDecoder::DecodeFrame(muon::daq::ByteSpan usb_frame,
                                       const Fx3DecodeContext& ctx,
                                       DecodedBoardFrame& out) {
  out.schema_version = kDecodedBoardFrameSchemaVersion;
  out.run_id.assign(ctx.run_id.data(), ctx.run_id.size());
  out.stream_id.assign(ctx.stream_id.data(), ctx.stream_id.size());
  out.source_index = 0;
  out.trigger_mode = 0;
  out.frame_index = 0;
  out.trigger_id = 0;
  out.dcm_sync_id = 0;
  out.adm_sync_id = 0;
  out.event_key = 0;
  out.device_timestamp_ticks = 0;
  out.unwrapped_device_ticks = 0;
  out.host_receive_mono_ns = ctx.host_receive_mono_ns;
  out.recorded_mono_ns = ctx.recorded_mono_ns;
  out.clock_policy = ctx.clock_policy;
  out.raw_stream_offset = ctx.raw_stream_offset;
  out.raw_byte_length = static_cast<std::uint32_t>(usb_frame.size);
  out.crc_ok = false;
  out.index_gap = ctx.index_gap;
  out.validation_flags = kValidOk;
  out.decode_warnings = 0;
  out.chips.clear();

  if (ctx.index_gap) {
    out.validation_flags |= kErrIndexGap;
    ++out.decode_warnings;
  }

  if (usb_frame.data == nullptr || usb_frame.size < kMinUsbFrameBytes ||
      (usb_frame.size % 4U) != 0U) {
    out.validation_flags |= kErrInvalidSize;
    ++out.decode_warnings;
    return false;
  }

  const std::byte* const base = usb_frame.data;

  // 1. USB Frame header (DW 0..2, bytes 0..11).
  const std::uint8_t b0 = ByteAt(base, 0);
  const std::uint8_t b1 = ByteAt(base, 1);
  const std::uint8_t b2 = ByteAt(base, 2);
  const std::uint8_t trigger_mode = ByteAt(base, 3);
  const std::uint16_t frame_index = ReadBe16(base + 4);
  const std::uint8_t dw1_marker = ByteAt(base, 6);
  const std::uint8_t adm_index = ByteAt(base, 7);
  const std::uint32_t dcm_sync_id = ReadBe32(base + 8);

  out.trigger_mode = trigger_mode;
  out.frame_index = frame_index;
  out.source_index = adm_index;
  out.dcm_sync_id = dcm_sync_id;

  if (b0 != muon::daq::kFx3UsbHeaderByte0 || b1 != muon::daq::kFx3UsbHeaderByte1 ||
      b2 != muon::daq::kFx3UsbHeaderByte2 ||
      (trigger_mode != muon::daq::kFx3UsbModeCosmic &&
       trigger_mode != muon::daq::kFx3UsbModeBaseline) ||
      dw1_marker != muon::daq::kFx3UsbDw1Marker || adm_index >= muon::daq::kFx3MaxAdms) {
    out.validation_flags |= kErrBadUsbHeader;
    ++out.decode_warnings;
  }

  // 2. ADM Frame header (DW 3..6, bytes 12..27).
  const std::uint16_t adm_prefix = ReadBe16(base + 12);
  const std::uint16_t frame_length_words = ReadBe16(base + 14);
  const std::uint32_t trigger_id = ReadBe32(base + 16);
  const std::uint32_t adm_sync_id = ReadBe32(base + 20);
  const std::uint32_t adm_byte_length = ReadBe32(base + 24);

  out.trigger_id = trigger_id;
  out.event_key = static_cast<std::uint64_t>(trigger_id);
  out.adm_sync_id = adm_sync_id;

  if (dcm_sync_id != adm_sync_id) {
    out.validation_flags |= kErrSyncMismatch;
    ++out.decode_warnings;
  }

  const bool adm_header_ok =
      (adm_prefix == muon::daq::kFx3AdmHeaderPrefixBe) && ((adm_byte_length % 4U) == 0U) &&
      (frame_length_words >= 5U) &&
      (static_cast<std::uint32_t>(frame_length_words) == (adm_byte_length / 4U) + 5U);
  if (!adm_header_ok) {
    out.validation_flags |= kErrBadAdmHeader;
    ++out.decode_warnings;
  }

  const std::size_t expected_total_bytes =
      kUsbHeaderBytes + kAdmHeaderBytes + static_cast<std::size_t>(adm_byte_length) +
      kUsbFooterBytes;
  if (expected_total_bytes != usb_frame.size) {
    out.validation_flags |= kErrInvalidSize;
    ++out.decode_warnings;
  }

  // 3. Footer (last 16 bytes): ADM trailer, device_timestamp, USB trailer, CRC-32/MPEG-2.
  const std::byte* const footer = base + (usb_frame.size - kUsbFooterBytes);
  const std::uint32_t adm_trailer = ReadBe32(footer + 0);
  const std::uint32_t dev_timestamp = ReadBe32(footer + 4);
  const std::uint32_t usb_trailer = ReadBe32(footer + 8);
  const std::uint32_t wire_crc = ReadBe32(footer + 12);

  out.device_timestamp_ticks = dev_timestamp;
  out.unwrapped_device_ticks = tick_unwrapper_.Unwrap(dev_timestamp);

  if (adm_trailer != muon::daq::kFx3AdmTrailerBe) {
    out.validation_flags |= kErrBadAdmTrailer;
    ++out.decode_warnings;
  }
  if (usb_trailer != muon::daq::kFx3UsbTrailerBe) {
    out.validation_flags |= kErrBadUsbTrailer;
    ++out.decode_warnings;
  }

  const std::uint32_t calc_crc =
      muon::daq::ComputeCrc32Mpeg2(muon::daq::ByteSpan{base, usb_frame.size - 4U});
  out.crc_ok = (calc_crc == wire_crc);
  if (!out.crc_ok) {
    out.validation_flags |= kErrCrcMismatch;
    ++out.decode_warnings;
  }

  // 4. Inner ChipFrame[] decoding (only if ADM payload bounds are structurally valid).
  if (!adm_header_ok || expected_total_bytes != usb_frame.size) {
    return false;
  }
  if (adm_byte_length == 0U) {
    out.validation_flags |= kErrEmptyAdmChips;
    ++out.decode_warnings;
    return false;
  }

  const std::size_t payload_begin = kUsbHeaderBytes + kAdmHeaderBytes;
  const std::size_t payload_end = payload_begin + static_cast<std::size_t>(adm_byte_length);
  std::size_t cpos = payload_begin;

  while (cpos < payload_end) {
    const std::size_t rem = payload_end - cpos;
    if (rem < 8U) {
      out.validation_flags |= kErrBadChipHeader;
      ++out.decode_warnings;
      break;
    }

    const std::uint8_t hdr_fa = ByteAt(base, cpos + 0);
    const std::uint8_t chip_id = ByteAt(base, cpos + 1);
    const std::uint8_t ram_id = ByteAt(base, cpos + 2);
    const std::uint8_t word_count = ByteAt(base, cpos + 3);
    const std::uint16_t temp_prefix = ReadBe16(base + cpos + 4);
    const std::uint16_t temp_raw = ReadBe16(base + cpos + 6);

    if (hdr_fa != muon::daq::kFx3ChipHeaderByte || word_count < kMinChipWordCount ||
        word_count > kMaxChipWordCount) {
      out.validation_flags |= kErrBadChipHeader;
      ++out.decode_warnings;
      break;
    }

    const std::size_t chip_bytes = (static_cast<std::size_t>(word_count) + 1U) * 4U;
    if (chip_bytes > rem) {
      out.validation_flags |= kErrBadChipHeader;
      ++out.decode_warnings;
      break;
    }

    DecodedChipFrame chip{};
    chip.chip_id = chip_id;
    chip.acquisition_ram_id = ram_id;

    if (ram_id > kMaxAcquisitionRamId) {
      chip.chip_error_flags |= kErrBadChipHeader;
      out.validation_flags |= kErrBadChipHeader;
      ++out.decode_warnings;
    }

    if (temp_prefix == muon::daq::kFx3ChipTempPrefixBe) {
      chip.temp_raw = temp_raw;
      chip.has_temp = true;
    } else {
      chip.chip_error_flags |= kErrBadChipHeader;
      out.validation_flags |= kErrBadChipHeader;
      ++out.decode_warnings;
    }

    const std::size_t num_hits = static_cast<std::size_t>(word_count - kMinChipWordCount);
    chip.hits.reserve(num_hits);
    std::size_t cur = cpos + 8U;
    for (std::size_t i = 0; i < num_hits; ++i) {
      const std::uint8_t chn_id = ByteAt(base, cur);
      const std::uint32_t adc_raw = ReadBe24(base + cur + 1U);
      const std::int32_t adc_signed = SignExtendAdc24(adc_raw);

      if (chn_id < kFx3MinChannelId || chn_id > kFx3MaxChannelId) {
        chip.chip_error_flags |= kErrBadHitChannel;
        out.validation_flags |= kErrBadHitChannel;
        ++out.decode_warnings;
      }

      DecodedHit hit{};
      hit.channel_id = chn_id;
      hit.adc_raw = adc_raw;
      hit.adc_signed = adc_signed;
      hit.underflow_wrapped = (adc_signed < 0);
      chip.hits.push_back(hit);
      cur += 4U;
    }

    // 3 trailer telemetry words (12 bytes): 0x81 (SR+VT), 0x82 (CR0), 0x83 (CR1).
    const std::uint8_t tag81 = ByteAt(base, cur + 0);
    const std::uint8_t sr = ByteAt(base, cur + 1);
    const std::uint16_t vt = ReadBe16(base + cur + 2);
    if (tag81 == kChipTagSrVt) {
      chip.sr_raw = sr;
      chip.vt_raw = vt;
      chip.has_vt = true;
    } else {
      chip.chip_error_flags |= kErrBadChipTrailer;
      out.validation_flags |= kErrBadChipTrailer;
      ++out.decode_warnings;
    }

    const std::uint8_t tag82 = ByteAt(base, cur + 4);
    const std::uint32_t cr0 = ReadBe24(base + cur + 5);
    if (tag82 == kChipTagCr0) {
      chip.cr0_raw = cr0;
      chip.has_cr0 = true;
    } else {
      chip.chip_error_flags |= kErrBadChipTrailer;
      out.validation_flags |= kErrBadChipTrailer;
      ++out.decode_warnings;
    }

    const std::uint8_t tag83 = ByteAt(base, cur + 8);
    const std::uint32_t cr1 = ReadBe24(base + cur + 9);
    if (tag83 == kChipTagCr1) {
      chip.cr1_raw = cr1;
      chip.has_cr1 = true;
    } else {
      chip.chip_error_flags |= kErrBadChipTrailer;
      out.validation_flags |= kErrBadChipTrailer;
      ++out.decode_warnings;
    }

    out.chips.push_back(std::move(chip));
    cpos += chip_bytes;
  }

  return out.validation_flags == kValidOk;
}

}  // namespace muon::preprocess
