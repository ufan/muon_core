#include "muon/daq/hardware/fx3_stream_demuxer.hh"

#include <algorithm>
#include <cstring>

#include "muon/daq/hardware/fx3_protocol.hh"

namespace muon::daq {

namespace {

constexpr std::size_t kUsbMinHeaderBytes = 28;  // 3 USB hdr DWs + 4 ADM hdr DWs
constexpr std::size_t kMaxAdmLengthWords = 8192;

[[nodiscard]] inline std::uint8_t ByteAt(const std::byte* p, std::size_t idx) noexcept {
  return static_cast<std::uint8_t>(p[idx]);
}

[[nodiscard]] inline std::uint16_t ReadBe16(const std::byte* p) noexcept {
  return static_cast<std::uint16_t>((static_cast<std::uint16_t>(ByteAt(p, 0)) << 8U) |
                                    static_cast<std::uint16_t>(ByteAt(p, 1)));
}

[[nodiscard]] inline std::uint32_t ReadBe32(const std::byte* p) noexcept {
  return (static_cast<std::uint32_t>(ByteAt(p, 0)) << 24U) |
         (static_cast<std::uint32_t>(ByteAt(p, 1)) << 16U) |
         (static_cast<std::uint32_t>(ByteAt(p, 2)) << 8U) |
         static_cast<std::uint32_t>(ByteAt(p, 3));
}

enum class HeaderProbe {
  kNeedMoreBytes,
  kStatusFrame,
  kUsbFrame,
  kInvalid,
};

struct ProbeResult {
  HeaderProbe kind{HeaderProbe::kNeedMoreBytes};
  std::size_t frame_bytes{0};
};

[[nodiscard]] ProbeResult ProbeNextFrame(const std::byte* data, std::size_t avail) noexcept {
  if (avail == 0) {
    return {HeaderProbe::kNeedMoreBytes, 0};
  }

  const std::uint8_t b0 = ByteAt(data, 0);
  if (b0 == kFx3StatusHeaderByte) {
    if (avail < kFx3StatusFrameBytes) {
      return {HeaderProbe::kNeedMoreBytes, kFx3StatusFrameBytes};
    }
    if (ByteAt(data, 3) == kFx3StatusTailByte) {
      return {HeaderProbe::kStatusFrame, kFx3StatusFrameBytes};
    }
    return {HeaderProbe::kInvalid, 0};
  }

  if (b0 != kFx3UsbHeaderByte0) {
    return {HeaderProbe::kInvalid, 0};
  }
  if (avail >= 2 && ByteAt(data, 1) != kFx3UsbHeaderByte1) {
    return {HeaderProbe::kInvalid, 0};
  }
  if (avail >= 3 && ByteAt(data, 2) != kFx3UsbHeaderByte2) {
    return {HeaderProbe::kInvalid, 0};
  }
  if (avail < kUsbMinHeaderBytes) {
    return {HeaderProbe::kNeedMoreBytes, kUsbMinHeaderBytes};
  }

  const std::uint8_t mode = ByteAt(data, 3);
  if (mode != kFx3UsbModeCosmic && mode != kFx3UsbModeBaseline) {
    return {HeaderProbe::kInvalid, 0};
  }
  if (ByteAt(data, 6) != kFx3UsbDw1Marker) {
    return {HeaderProbe::kInvalid, 0};
  }
  if (ByteAt(data, 7) >= kFx3MaxAdms) {
    return {HeaderProbe::kInvalid, 0};
  }

  const std::uint16_t adm_prefix = ReadBe16(data + 12);
  const std::uint16_t adm_len_words = ReadBe16(data + 14);
  const std::uint32_t adm_byte_len = ReadBe32(data + 24);
  if (adm_prefix != kFx3AdmHeaderPrefixBe ||
      adm_len_words < 5 ||
      adm_len_words > kMaxAdmLengthWords ||
      (adm_byte_len % 4U) != 0U ||
      static_cast<std::uint32_t>(adm_len_words) != (adm_byte_len / 4U) + 5U) {
    return {HeaderProbe::kInvalid, 0};
  }

  const std::size_t total_bytes = (6U + static_cast<std::size_t>(adm_len_words)) * 4U;
  return {HeaderProbe::kUsbFrame, total_bytes};
}

[[nodiscard]] bool ValidateInnerChipFrames(ByteSpan usb_frame,
                                           std::size_t& out_chip_count) noexcept {
  out_chip_count = 0;
  if (usb_frame.size < 44) {
    return false;
  }
  const std::uint32_t adm_byte_len = ReadBe32(usb_frame.data + 24);
  const std::size_t cend = 28U + static_cast<std::size_t>(adm_byte_len);
  if (cend + 16U != usb_frame.size) {
    return false;
  }

  std::size_t cpos = 28U;
  while (cpos < cend) {
    if (cpos + 8U > cend) {
      return false;
    }
    const std::uint32_t cw0 = ReadBe32(usb_frame.data + cpos);
    const std::uint32_t cw1 = ReadBe32(usb_frame.data + cpos + 4U);
    if (((cw0 >> 24U) & 0xFFU) != kFx3ChipHeaderByte ||
        ((cw1 >> 16U) & 0xFFFFU) != kFx3ChipTempPrefixBe) {
      return false;
    }
    const std::size_t ee = static_cast<std::size_t>(cw0 & 0xFFU);
    const std::size_t chip_bytes = (ee + 1U) * 4U;
    if (ee < 4U || cpos + chip_bytes > cend) {
      return false;
    }
    const std::size_t tr_off = cpos + (ee - 2U) * 4U;
    for (std::size_t hit_off = cpos + 8U; hit_off < tr_off; hit_off += 4U) {
      const std::uint8_t chn_id = ByteAt(usb_frame.data, hit_off);
      if (chn_id < 0x01U || chn_id > 0x80U) {
        return false;
      }
    }
    if (ByteAt(usb_frame.data, tr_off) != 0x81U ||
        ByteAt(usb_frame.data, tr_off + 4U) != 0x82U ||
        ByteAt(usb_frame.data, tr_off + 8U) != 0x83U) {
      return false;
    }
    ++out_chip_count;
    cpos += chip_bytes;
  }
  return cpos == cend;
}

}  // namespace

Fx3StreamDemuxer::Fx3StreamDemuxer(std::size_t reserve_bytes) {
  stash_.reserve(reserve_bytes);
}

void Fx3StreamDemuxer::Reset() noexcept {
  stash_.clear();
  stats_ = Fx3DemuxStats{};
  prev_device_timestamp_ = 0;
  has_prev_timestamp_ = false;
}

void Fx3StreamDemuxer::ResetStreamBoundary() noexcept {
  stash_.clear();
  stats_.has_usb_frame = false;
  prev_device_timestamp_ = 0;
  has_prev_timestamp_ = false;
}

void Fx3StreamDemuxer::FinishStream() noexcept {
  if (!stash_.empty()) {
    ++stats_.truncated_tail_errors;
    stash_.clear();
  }
}

void Fx3StreamDemuxer::ProcessCompleteUsbFrame(ByteSpan frame,
                                               TimePoint observed_at,
                                               IDemuxSink& sink) {
  const std::uint8_t mode = ByteAt(frame.data, 3);
  const std::uint16_t frame_index = ReadBe16(frame.data + 4);
  const std::uint8_t adm_index = ByteAt(frame.data, 7);
  const std::uint32_t dcm_sync = ReadBe32(frame.data + 8);
  const std::uint32_t adm_sync = ReadBe32(frame.data + 20);

  const std::uint32_t adm_trailer = ReadBe32(frame.data + frame.size - 16U);
  const std::uint32_t dev_timestamp = ReadBe32(frame.data + frame.size - 12U);
  const std::uint32_t usb_trailer = ReadBe32(frame.data + frame.size - 8U);
  const std::uint32_t wire_crc = ReadBe32(frame.data + frame.size - 4U);

  const bool trailers_ok =
      (adm_trailer == kFx3AdmTrailerBe) && (usb_trailer == kFx3UsbTrailerBe);
  if (!trailers_ok) {
    ++stats_.trailer_errors;
  }

  const std::uint32_t calc_crc =
      ComputeCrc32Mpeg2(ByteSpan{frame.data, frame.size - 4U});
  const bool crc_ok = trailers_ok && (calc_crc == wire_crc);
  if (!crc_ok) {
    ++stats_.crc_errors;
  }

  if (dcm_sync != adm_sync) {
    ++stats_.sync_mismatches;
  }

  bool index_gap = false;
  if (!stats_.has_usb_frame) {
    stats_.has_usb_frame = true;
    stats_.first_frame_index = frame_index;
    stats_.observed_mode = mode;
  } else {
    const auto expected_index =
        static_cast<std::uint16_t>((stats_.last_frame_index + 1U) & 0xFFFFU);
    if (frame_index != expected_index) {
      index_gap = true;
      ++stats_.continuity_gaps;
    }
  }
  stats_.last_frame_index = frame_index;

  if (has_prev_timestamp_ && dev_timestamp < prev_device_timestamp_) {
    ++stats_.timestamp_wraps;
  }
  prev_device_timestamp_ = dev_timestamp;
  has_prev_timestamp_ = true;

  if (adm_index < kFx3MaxAdms) {
    ++stats_.adm_frame_counts[adm_index];
  }
  ++stats_.usb_frames;
  stats_.data_bytes += frame.size;

  DemuxFrameMeta meta{};
  meta.frame_index = frame_index;
  meta.device_timestamp_ticks = dev_timestamp;
  meta.crc_ok = crc_ok;
  meta.index_gap = index_gap;
  sink.OnAcquisitionFrame(frame, meta, observed_at);
}

void Fx3StreamDemuxer::IngestChunk(ByteSpan chunk, TimePoint observed_at, IDemuxSink& sink) {
  if (chunk.data == nullptr || chunk.size == 0) {
    return;
  }

  std::size_t offset = 0;

  // 1. Drain any partial frame accumulated in stash_ from the previous chunk.
  while (!stash_.empty()) {
    const ProbeResult probe = ProbeNextFrame(stash_.data(), stash_.size());
    if (probe.kind == HeaderProbe::kInvalid) {
      ++stats_.framing_errors;
      stash_.erase(stash_.begin());
      continue;
    }
    if (probe.kind == HeaderProbe::kNeedMoreBytes || stash_.size() < probe.frame_bytes) {
      if (offset == chunk.size) {
        return;
      }
      const std::size_t to_copy =
          std::min(probe.frame_bytes - stash_.size(), chunk.size - offset);
      stash_.insert(stash_.end(), chunk.data + offset, chunk.data + offset + to_copy);
      offset += to_copy;
      continue;
    }

    if (probe.kind == HeaderProbe::kStatusFrame) {
      ++stats_.status_frames;
      stats_.status_bytes += kFx3StatusFrameBytes;
      sink.OnControlStatusBytes(ByteSpan{stash_.data(), kFx3StatusFrameBytes}, observed_at);
      stash_.erase(stash_.begin(),
                   stash_.begin() + static_cast<std::ptrdiff_t>(kFx3StatusFrameBytes));
    } else if (probe.kind == HeaderProbe::kUsbFrame) {
      ProcessCompleteUsbFrame(ByteSpan{stash_.data(), probe.frame_bytes}, observed_at, sink);
      stash_.erase(stash_.begin(),
                   stash_.begin() + static_cast<std::ptrdiff_t>(probe.frame_bytes));
    }
  }

  if (!stash_.empty()) {
    return;
  }

  // 2. Zero-copy fast path directly over the remaining bytes of chunk.
  while (offset < chunk.size) {
    const std::byte* cur = chunk.data + offset;
    const std::size_t rem = chunk.size - offset;
    const ProbeResult probe = ProbeNextFrame(cur, rem);

    if (probe.kind == HeaderProbe::kInvalid) {
      ++stats_.framing_errors;
      ++offset;
      continue;
    }
    if (probe.kind == HeaderProbe::kNeedMoreBytes || rem < probe.frame_bytes) {
      stash_.assign(cur, cur + rem);
      return;
    }
    if (probe.kind == HeaderProbe::kStatusFrame) {
      ++stats_.status_frames;
      stats_.status_bytes += kFx3StatusFrameBytes;
      sink.OnControlStatusBytes(ByteSpan{cur, kFx3StatusFrameBytes}, observed_at);
      offset += kFx3StatusFrameBytes;
    } else if (probe.kind == HeaderProbe::kUsbFrame) {
      ProcessCompleteUsbFrame(ByteSpan{cur, probe.frame_bytes}, observed_at, sink);
      offset += probe.frame_bytes;
    }
  }
}

Fx3ScanSummary ScanFx3RawStream(ByteSpan raw, std::size_t chunk_size) {
  struct ScanSink final : IDemuxSink {
    Fx3ScanSummary& summary;
    bool first_chip_seen{false};

    explicit ScanSink(Fx3ScanSummary& s) : summary(s) {}

    void OnControlStatusBytes(ByteSpan frame, TimePoint) override {
      if (frame.size == 4U) {
        summary.captured_status_frames.push_back({
            ByteAt(frame.data, 0),
            ByteAt(frame.data, 1),
            ByteAt(frame.data, 2),
            ByteAt(frame.data, 3),
        });
      }
    }

    void OnAcquisitionFrame(ByteSpan frame, const DemuxFrameMeta&, TimePoint) override {
      std::size_t chips = 0;
      if (!ValidateInnerChipFrames(frame, chips)) {
        ++summary.chip_word_errors;
        return;
      }
      if (!first_chip_seen) {
        first_chip_seen = true;
        summary.min_chips_per_frame = chips;
        summary.max_chips_per_frame = chips;
      } else {
        summary.min_chips_per_frame = std::min(summary.min_chips_per_frame, chips);
        summary.max_chips_per_frame = std::max(summary.max_chips_per_frame, chips);
      }
    }
  };

  Fx3ScanSummary summary{};
  ScanSink sink(summary);
  Fx3StreamDemuxer demuxer;
  const TimePoint now = Clock::now();

  if (chunk_size == 0 || chunk_size >= raw.size) {
    demuxer.IngestChunk(raw, now, sink);
  } else {
    std::size_t off = 0;
    while (off < raw.size) {
      const std::size_t step = std::min(chunk_size, raw.size - off);
      demuxer.IngestChunk(ByteSpan{raw.data + off, step}, now, sink);
      off += step;
    }
  }
  demuxer.FinishStream();
  summary.demux = demuxer.stats();
  return summary;
}

}  // namespace muon::daq
