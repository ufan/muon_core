#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "fx3_golden_expectations.hh"
#include "muon/daq/hardware/fx3_protocol.hh"
#include "muon/daq/hardware/fx3_stream_demuxer.hh"

namespace {

using muon::daq::ByteSpan;
using muon::daq::Clock;
using muon::daq::ComputeCrc32Mpeg2;
using muon::daq::DemuxFrameMeta;
using muon::daq::Fx3ScanSummary;
using muon::daq::Fx3StreamDemuxer;
using muon::daq::IDemuxSink;
using muon::daq::ScanFx3RawStream;
using muon::daq::TimePoint;
using muon::daq::golden_test::ExpectedStreamSpec;
using muon::daq::golden_test::kT0Fixtures;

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

void WriteBe32(std::byte* dst, std::uint32_t v) noexcept {
  dst[0] = static_cast<std::byte>((v >> 24U) & 0xFFU);
  dst[1] = static_cast<std::byte>((v >> 16U) & 0xFFU);
  dst[2] = static_cast<std::byte>((v >> 8U) & 0xFFU);
  dst[3] = static_cast<std::byte>(v & 0xFFU);
}

std::vector<std::byte> StripStatusFramesReference(const std::vector<std::byte>& raw) {
  std::vector<std::byte> out;
  out.reserve(raw.size());
  std::size_t pos = 0;
  while (pos < raw.size()) {
    if (pos + 4U <= raw.size() &&
        static_cast<std::uint8_t>(raw[pos]) == 0xFAU &&
        static_cast<std::uint8_t>(raw[pos + 3U]) == 0xFEU) {
      pos += 4U;
      continue;
    }
    const auto adm_len_words = static_cast<std::uint16_t>(
        (static_cast<std::uint16_t>(raw[pos + 14U]) << 8U) |
        static_cast<std::uint16_t>(raw[pos + 15U]));
    const std::size_t frame_bytes = (6U + static_cast<std::size_t>(adm_len_words)) * 4U;
    out.insert(out.end(), raw.begin() + static_cast<std::ptrdiff_t>(pos),
               raw.begin() + static_cast<std::ptrdiff_t>(pos + frame_bytes));
    pos += frame_bytes;
  }
  return out;
}

bool VerifySummaryMatches(const Fx3ScanSummary& got, const ExpectedStreamSpec& exp) {
  if (got.demux.usb_frames != exp.usb_frames ||
      got.demux.status_frames != exp.status_frames ||
      (got.demux.data_bytes + got.demux.status_bytes) != exp.total_bytes ||
      got.demux.observed_mode != exp.mode_byte ||
      got.min_chips_per_frame != exp.chips_per_frame ||
      got.max_chips_per_frame != exp.chips_per_frame ||
      got.demux.first_frame_index != exp.first_frame_index ||
      got.demux.last_frame_index != exp.last_frame_index ||
      got.demux.continuity_gaps != exp.continuity_gaps ||
      got.demux.timestamp_wraps != exp.timestamp_wraps ||
      got.demux.crc_errors != exp.crc_errors ||
      got.demux.sync_mismatches != exp.sync_mismatches ||
      got.demux.trailer_errors != 0 ||
      got.demux.framing_errors != 0 ||
      got.demux.truncated_tail_errors != 0 ||
      got.chip_word_errors != exp.chip_word_errors ||
      got.demux.adm_frame_counts != exp.adm_frame_counts) {
    return false;
  }
  if (got.captured_status_frames.size() != exp.status_frames) {
    return false;
  }
  for (std::size_t i = 0; i < got.captured_status_frames.size(); ++i) {
    if (got.captured_status_frames[i] != exp.status_bytes[i]) {
      return false;
    }
  }
  return true;
}

struct CaptureSink final : IDemuxSink {
  std::vector<std::byte> data_stream;
  std::vector<std::array<std::uint8_t, 4>> status_log;

  void OnControlStatusBytes(ByteSpan frame, TimePoint) override {
    if (frame.size == 4U) {
      status_log.push_back({
          static_cast<std::uint8_t>(frame.data[0]),
          static_cast<std::uint8_t>(frame.data[1]),
          static_cast<std::uint8_t>(frame.data[2]),
          static_cast<std::uint8_t>(frame.data[3]),
      });
    }
  }

  void OnAcquisitionFrame(ByteSpan frame, const DemuxFrameMeta&, TimePoint) override {
    data_stream.insert(data_stream.end(), frame.data, frame.data + frame.size);
  }
};

}  // namespace

int main() {
  const std::string tests_dir = MUON_DAQ_TESTS_SOURCE_DIR;

  // 1. Verify T0 fixtures, byte-identical capture without status frames (DAQ-10),
  //    and arbitrary chunk-size invariance including non-frame-aligned splits (DAQ-12).
  for (const auto& exp : kT0Fixtures) {
    const std::string path = tests_dir + "/" + std::string(exp.relpath);
    const std::vector<std::byte> raw = ReadFileBytes(path);
    if (raw.size() != exp.total_bytes) {
      std::cerr << "failed to read T0 fixture " << path << " (got " << raw.size() << " B)\n";
      return EXIT_FAILURE;
    }

    const Fx3ScanSummary whole = ScanFx3RawStream(ByteSpan{raw.data(), raw.size()}, 0);
    if (!VerifySummaryMatches(whole, exp)) {
      std::cerr << "T0 whole-buffer scan mismatch on " << exp.fixture_id << "\n";
      return EXIT_FAILURE;
    }

    const std::vector<std::byte> expected_clean_data = StripStatusFramesReference(raw);
    for (const std::size_t chunk_sz : {std::size_t{1}, std::size_t{13}, std::size_t{512}, std::size_t{4096}}) {
      CaptureSink sink;
      sink.data_stream.reserve(raw.size());
      Fx3StreamDemuxer demuxer;
      const TimePoint now = Clock::now();
      std::size_t off = 0;
      while (off < raw.size()) {
        const std::size_t step = std::min(chunk_sz, raw.size() - off);
        demuxer.IngestChunk(ByteSpan{raw.data() + off, step}, now, sink);
        off += step;
      }
      demuxer.FinishStream();

      if (sink.data_stream != expected_clean_data) {
        std::cerr << "DAQ-10/DAQ-12 byte-identical data stream mismatch for chunk_sz="
                  << chunk_sz << " on " << exp.fixture_id << "\n";
        return EXIT_FAILURE;
      }
      if (sink.status_log.size() != exp.status_frames ||
          demuxer.stats().usb_frames != exp.usb_frames ||
          demuxer.stats().crc_errors != 0 ||
          demuxer.stats().continuity_gaps != 0 ||
          demuxer.stats().truncated_tail_errors != 0) {
        std::cerr << "chunked demux stats mismatch for chunk_sz=" << chunk_sz
                  << " on " << exp.fixture_id << "\n";
        return EXIT_FAILURE;
      }
    }
  }

  // 2. Verify fault-injection detection (daq:FR-009, golden-data.md §4):
  //    flipped bit -> 1 crc_error; dropped frame -> 1 continuity_gap;
  //    truncated tail -> 1 truncated_tail_error; altered adm_sync -> 1 sync_mismatch.
  {
    const std::string f2_path = tests_dir + "/" + std::string(kT0Fixtures[1].relpath);
    const std::vector<std::byte> clean_f2 = StripStatusFramesReference(ReadFileBytes(f2_path));

    // (a) Single bit flip inside first USB frame payload -> exactly 1 CRC error.
    {
      std::vector<std::byte> bit_flip = clean_f2;
      bit_flip[32] ^= std::byte{0x01};
      const Fx3ScanSummary res = ScanFx3RawStream(ByteSpan{bit_flip.data(), bit_flip.size()});
      if (res.demux.crc_errors != 1 || res.demux.continuity_gaps != 0 ||
          res.demux.truncated_tail_errors != 0) {
        std::cerr << "bit-flip injection expected crc_errors=1, got " << res.demux.crc_errors
                  << "\n";
        return EXIT_FAILURE;
      }
    }

    // (b) Drop the 2nd USB frame -> exactly 1 continuity gap.
    {
      const auto adm0_words = static_cast<std::uint16_t>(
          (static_cast<std::uint16_t>(clean_f2[14]) << 8U) |
          static_cast<std::uint16_t>(clean_f2[15]));
      const std::size_t f0_bytes = (6U + static_cast<std::size_t>(adm0_words)) * 4U;
      const auto adm1_words = static_cast<std::uint16_t>(
          (static_cast<std::uint16_t>(clean_f2[f0_bytes + 14U]) << 8U) |
          static_cast<std::uint16_t>(clean_f2[f0_bytes + 15U]));
      const std::size_t f1_bytes = (6U + static_cast<std::size_t>(adm1_words)) * 4U;

      std::vector<std::byte> dropped;
      dropped.reserve(clean_f2.size() - f1_bytes);
      dropped.insert(dropped.end(), clean_f2.begin(),
                     clean_f2.begin() + static_cast<std::ptrdiff_t>(f0_bytes));
      dropped.insert(dropped.end(),
                     clean_f2.begin() + static_cast<std::ptrdiff_t>(f0_bytes + f1_bytes),
                     clean_f2.end());

      const Fx3ScanSummary res = ScanFx3RawStream(ByteSpan{dropped.data(), dropped.size()});
      if (res.demux.continuity_gaps != 1 || res.demux.crc_errors != 0 ||
          res.demux.usb_frames != kT0Fixtures[1].usb_frames - 1) {
        std::cerr << "dropped-frame injection expected continuity_gaps=1, got "
                  << res.demux.continuity_gaps << "\n";
        return EXIT_FAILURE;
      }
    }

    // (c) Truncated tail -> exactly 1 truncated_tail_error.
    {
      std::vector<std::byte> truncated(clean_f2.begin(), clean_f2.end() - 12);
      const Fx3ScanSummary res = ScanFx3RawStream(ByteSpan{truncated.data(), truncated.size()});
      if (res.demux.truncated_tail_errors != 1 ||
          res.demux.usb_frames != kT0Fixtures[1].usb_frames - 1) {
        std::cerr << "truncated-tail injection expected truncated_tail_errors=1, got "
                  << res.demux.truncated_tail_errors << "\n";
        return EXIT_FAILURE;
      }
    }

    // (d) Perturb adm_sync_id in frame 0 and recompute CRC -> exactly 1 sync_mismatch.
    {
      std::vector<std::byte> sync_bad = clean_f2;
      const auto adm0_words = static_cast<std::uint16_t>(
          (static_cast<std::uint16_t>(sync_bad[14]) << 8U) |
          static_cast<std::uint16_t>(sync_bad[15]));
      const std::size_t f0_bytes = (6U + static_cast<std::size_t>(adm0_words)) * 4U;
      sync_bad[23] ^= std::byte{0x01};  // flip LSB of adm_sync_id
      const std::uint32_t new_crc =
          ComputeCrc32Mpeg2(ByteSpan{sync_bad.data(), f0_bytes - 4U});
      WriteBe32(sync_bad.data() + f0_bytes - 4U, new_crc);

      const Fx3ScanSummary res = ScanFx3RawStream(ByteSpan{sync_bad.data(), sync_bad.size()});
      if (res.demux.sync_mismatches != 1 || res.demux.crc_errors != 0) {
        std::cerr << "sync-mismatch injection expected sync_mismatches=1, got "
                  << res.demux.sync_mismatches << "\n";
        return EXIT_FAILURE;
      }
    }
  }

  std::cout << "fx3_stream_demux_t0 ok (t0_fixtures=" << kT0Fixtures.size() << ")\n";
  return EXIT_SUCCESS;
}
