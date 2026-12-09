#include "muon/preprocess/fx3_board_frame_decoder.hh"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <unordered_map>

#include <muon/wire/fx3/codec.hh>
#include <muon/wire/fx3/common.hh>
#include <muon/wire/fx3/protocol.hh>

namespace muon::preprocess {
namespace {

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

struct Fx3BoardFrameDecoder::Impl {
  std::array<muon::wire::fx3::WrappingTickUnwrapper32, muon::wire::fx3::kMaxAdms>
      adm_unwrappers{};
  std::unordered_map<std::uint8_t, muon::wire::fx3::WrappingTickUnwrapper32> ext_unwrappers{};
  muon::wire::fx3::DecodedUsbFrame wire_decoded{};

  muon::wire::fx3::WrappingTickUnwrapper32& UnwrapperFor(std::uint8_t source_index) {
    if (source_index < muon::wire::fx3::kMaxAdms) {
      return adm_unwrappers[source_index];
    }
    return ext_unwrappers[source_index];
  }
};

Fx3BoardFrameDecoder::Fx3BoardFrameDecoder() : impl_(std::make_unique<Impl>()) {}
Fx3BoardFrameDecoder::~Fx3BoardFrameDecoder() = default;

void HashDecodedFrame(muon::edm::Sha256Hasher& hasher,
                      const DecodedBoardFrame& frame) noexcept {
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

void Fx3BoardFrameDecoder::Reset() noexcept {
  if (impl_) {
    for (auto& u : impl_->adm_unwrappers) {
      u.Reset();
    }
    impl_->ext_unwrappers.clear();
  }
}

std::uint64_t Fx3BoardFrameDecoder::timestamp_wraps() const noexcept {
  if (!impl_) {
    return 0U;
  }
  std::uint64_t max_wraps = 0U;
  for (const auto& u : impl_->adm_unwrappers) {
    max_wraps = std::max(max_wraps, u.wrap_count());
  }
  for (const auto& kv : impl_->ext_unwrappers) {
    max_wraps = std::max(max_wraps, kv.second.wrap_count());
  }
  return max_wraps;
}

bool Fx3BoardFrameDecoder::DecodeFrame(muon::edm::ByteSpan usb_frame,
                                       const Fx3DecodeContext& ctx,
                                       DecodedBoardFrame& out) {
  auto& wd = impl_->wire_decoded;
  (void)muon::wire::fx3::DecodeUsbFrame(
      muon::wire::fx3::ByteSpan{usb_frame.data, usb_frame.size}, wd);

  out.schema_version = kDecodedBoardFrameSchemaVersion;
  out.run_id.assign(ctx.run_id.data(), ctx.run_id.size());
  out.stream_id.assign(ctx.stream_id.data(), ctx.stream_id.size());
  out.source_index = wd.source_index;
  out.trigger_mode = wd.trigger_mode;
  out.frame_index = wd.frame_index;
  out.trigger_id = wd.trigger_id;
  out.dcm_sync_id = wd.dcm_sync_id;
  out.adm_sync_id = wd.adm_sync_id;
  out.event_key = wd.event_key;
  out.device_timestamp_ticks = wd.device_timestamp_ticks;
  const std::uint64_t ref_mono_ns =
      (ctx.recorded_mono_ns > 0U) ? ctx.recorded_mono_ns : ctx.host_receive_mono_ns;
  out.unwrapped_device_ticks =
      (wd.crc_ok && usb_frame.size >= muon::wire::fx3::kMinUsbFrameBytes &&
       (usb_frame.size % 4U) == 0U)
          ? impl_->UnwrapperFor(wd.source_index)
                .UnwrapWithHostMono(wd.device_timestamp_ticks, ref_mono_ns)
          : 0U;
  out.host_receive_mono_ns = ctx.host_receive_mono_ns;
  out.recorded_mono_ns = ctx.recorded_mono_ns;
  out.clock_policy = ctx.clock_policy;
  out.raw_stream_offset = ctx.raw_stream_offset;
  out.raw_byte_length = wd.raw_byte_length;
  out.crc_ok = wd.crc_ok;
  out.index_gap = ctx.index_gap;
  out.validation_flags = wd.validation_flags;
  out.decode_warnings = wd.decode_warnings;
  if (ctx.index_gap) {
    out.validation_flags |= kErrIndexGap;
    ++out.decode_warnings;
  }

  out.chips.clear();
  out.chips.reserve(wd.chips.size());
  for (const auto& wc : wd.chips) {
    DecodedChipFrame dc{};
    dc.chip_id = wc.chip_id;
    dc.acquisition_ram_id = wc.acquisition_ram_id;
    dc.temp_raw = wc.temp_raw;
    dc.vt_raw = wc.vt_raw;
    dc.sr_raw = wc.sr_raw;
    dc.cr0_raw = wc.cr0_raw;
    dc.cr1_raw = wc.cr1_raw;
    dc.has_temp = wc.has_temp;
    dc.has_vt = wc.has_vt;
    dc.has_cr0 = wc.has_cr0;
    dc.has_cr1 = wc.has_cr1;
    dc.chip_error_flags = wc.chip_error_flags;
    dc.hits.reserve(wc.hits.size());
    for (const auto& wh : wc.hits) {
      DecodedHit dh{};
      dh.channel_id = wh.channel_id;
      dh.adc_raw = wh.adc_raw;
      dh.adc_signed = wh.adc_signed;
      dh.underflow_wrapped = wh.underflow_wrapped;
      dc.hits.push_back(dh);
    }
    out.chips.push_back(std::move(dc));
  }

  return out.validation_flags == kValidOk;
}

}  // namespace muon::preprocess
