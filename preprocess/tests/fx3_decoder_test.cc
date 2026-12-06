#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include <muon/wire/fx3/common.hh>
#include <muon/wire/fx3/protocol.hh>
#include <muon/wire/fx3/stream_demuxer.hh>

#include "muon/edm/sha256.hh"
#include "muon/edm/time.hh"
#include "muon/preprocess/decoded_board_frame.hh"
#include "muon/preprocess/fx3_board_frame_decoder.hh"
#include "muon/preprocess/preprocess_runner.hh"
#include "muon/preprocess/raw_chunk_source.hh"

namespace {

using muon::edm::ByteSpan;
using muon::edm::RawClockPolicy;
using muon::edm::Sha256Hasher;
using muon::preprocess::DecodedBoardFrame;
using muon::preprocess::Fx3BoardFrameDecoder;
using muon::preprocess::Fx3DecodeContext;
using muon::preprocess::HashDecodedFrame;
using muon::preprocess::IDecodedFrameSink;
using muon::preprocess::IRawChunkSource;
using muon::preprocess::kErrBadAdmTrailer;
using muon::preprocess::kErrBadChipHeader;
using muon::preprocess::kErrBadChipTrailer;
using muon::preprocess::kErrBadHitChannel;
using muon::preprocess::kErrBadUsbTrailer;
using muon::preprocess::kErrCrcMismatch;
using muon::preprocess::kErrInvalidSize;
using muon::preprocess::kErrSyncMismatch;
using muon::preprocess::kFx3MaxChannelId;
using muon::preprocess::kFx3MinChannelId;
using muon::preprocess::kValidOk;
using muon::preprocess::PreprocessRunner;
using muon::preprocess::PreprocessRunnerConfig;
using muon::preprocess::PreprocessSummary;
using muon::preprocess::RawReadStatus;
using muon::preprocess::RawSourceMetadata;
using muon::preprocess::RawStreamChunk;
using muon::preprocess::SignExtendAdc24;
using muon::wire::fx3::ComputeCrc32Mpeg2;
using muon::wire::fx3::DemuxFrameMeta;
using muon::wire::fx3::Fx3StreamDemuxer;
using muon::wire::fx3::IDemuxSink;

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
#ifdef MUON_CORE_FIXTURES_DIR
  candidates.push_back(std::string(MUON_CORE_FIXTURES_DIR) + "/" + filename);
#endif
  candidates.push_back(std::string("core/tests/fixtures/") + filename);
  candidates.push_back(std::string("../tests/fixtures/") + filename);
  for (const auto& p : candidates) {
    std::ifstream probe(p, std::ios::binary);
    if (probe.good()) {
      return p;
    }
  }
  return candidates.front();
}

void AppendBe16(std::vector<std::byte>& out, std::uint16_t v) {
  out.push_back(static_cast<std::byte>((v >> 8U) & 0xFFU));
  out.push_back(static_cast<std::byte>(v & 0xFFU));
}

void AppendBe32(std::vector<std::byte>& out, std::uint32_t v) {
  out.push_back(static_cast<std::byte>((v >> 24U) & 0xFFU));
  out.push_back(static_cast<std::byte>((v >> 16U) & 0xFFU));
  out.push_back(static_cast<std::byte>((v >> 8U) & 0xFFU));
  out.push_back(static_cast<std::byte>(v & 0xFFU));
}

void WriteBe32(std::byte* dst, std::uint32_t v) noexcept {
  dst[0] = static_cast<std::byte>((v >> 24U) & 0xFFU);
  dst[1] = static_cast<std::byte>((v >> 16U) & 0xFFU);
  dst[2] = static_cast<std::byte>((v >> 8U) & 0xFFU);
  dst[3] = static_cast<std::byte>(v & 0xFFU);
}

void UpdateFrameCrc(std::vector<std::byte>& frame) {
  const std::uint32_t crc = ComputeCrc32Mpeg2(
      muon::wire::fx3::ByteSpan{frame.data(), frame.size() - 4U});
  WriteBe32(frame.data() + frame.size() - 4U, crc);
}

// Builds a spec-compliant synthetic FX3 USBFrame containing one ChipFrame with the
// specified hits (channel_id, 24-bit raw ADC).
std::vector<std::byte> BuildSyntheticUsbFrame(
    std::uint8_t adm_index,
    std::uint16_t frame_index,
    std::uint32_t trigger_id,
    std::uint32_t sync_id,
    std::uint32_t dev_ts,
    const std::vector<std::pair<std::uint8_t, std::uint32_t>>& chip0_hits) {
  std::vector<std::byte> chip_payload;
  const auto word_count = static_cast<std::uint8_t>(4U + chip0_hits.size());
  // Chip header: FA <chip_id=0> <ram_id=1> <word_count>
  chip_payload.push_back(std::byte{0xFA});
  chip_payload.push_back(std::byte{0x00});
  chip_payload.push_back(std::byte{0x01});
  chip_payload.push_back(static_cast<std::byte>(word_count));
  // TEMP word: 00 0A 6123
  AppendBe32(chip_payload, 0x000A6123U);
  // Hit words
  for (const auto& h : chip0_hits) {
    const std::uint32_t word =
        (static_cast<std::uint32_t>(h.first) << 24U) | (h.second & 0x00FFFFFFU);
    AppendBe32(chip_payload, word);
  }
  // Trailer words: 0x81 (SR=0x03, VT=0xC111), 0x82 (CR0=0x80010F), 0x83 (CR1=0xAC0837)
  AppendBe32(chip_payload, 0x8103C111U);
  AppendBe32(chip_payload, 0x8280010FU);
  AppendBe32(chip_payload, 0x83AC0837U);

  const auto adm_byte_len = static_cast<std::uint32_t>(chip_payload.size());
  const auto adm_len_words = static_cast<std::uint16_t>((adm_byte_len / 4U) + 5U);

  std::vector<std::byte> frame;
  frame.reserve(28U + chip_payload.size() + 16U);
  // USB Header DW 0..2
  frame.push_back(std::byte{0xFF});
  frame.push_back(std::byte{0xAB});
  frame.push_back(std::byte{0x53});
  frame.push_back(std::byte{0x0B});
  AppendBe16(frame, frame_index);
  frame.push_back(std::byte{0xD4});
  frame.push_back(static_cast<std::byte>(adm_index));
  AppendBe32(frame, sync_id);
  // ADM Header DW 3..6
  AppendBe16(frame, 0xAC0FU);
  AppendBe16(frame, adm_len_words);
  AppendBe32(frame, trigger_id);
  AppendBe32(frame, sync_id);
  AppendBe32(frame, adm_byte_len);
  // Chip payload
  frame.insert(frame.end(), chip_payload.begin(), chip_payload.end());
  // Footer: ADM trailer, device_timestamp, USB trailer, CRC placeholder
  AppendBe32(frame, 0xFFFEAAAAU);
  AppendBe32(frame, dev_ts);
  AppendBe32(frame, 0xFFCC0000U);
  AppendBe32(frame, 0x00000000U);
  UpdateFrameCrc(frame);
  return frame;
}

class TestMemoryChunkSource final : public IRawChunkSource {
 public:
  TestMemoryChunkSource(std::vector<std::byte> bytes,
                        std::size_t chunk_size,
                        std::string mode,
                        std::string run_id,
                        std::string source_id,
                        RawClockPolicy policy,
                        std::uint64_t mono_start_ns)
      : bytes_(std::move(bytes)),
        chunk_size_(chunk_size > 0U ? chunk_size : bytes_.size()),
        mode_(std::move(mode)),
        run_id_(std::move(run_id)),
        source_id_(std::move(source_id)),
        policy_(policy),
        mono_ns_(mono_start_ns) {}

  bool Open() override {
    offset_ = 0;
    seq_ = 0;
    return true;
  }

  RawReadStatus Read(RawStreamChunk& out, int) override {
    if (offset_ >= bytes_.size()) {
      return RawReadStatus::kEndOfStream;
    }
    const std::size_t take = std::min(chunk_size_, bytes_.size() - offset_);
    out = RawStreamChunk{};
    out.run_id = run_id_;
    out.source_id = source_id_;
    out.sequence_no = seq_++;
    out.stream_offset_bytes = offset_;
    out.clock_policy = policy_;
    out.observed_mono_ns = mono_ns_;
    out.recorded_mono_ns = (policy_ == RawClockPolicy::kReplayRecordedTime) ? mono_ns_ : 0ULL;
    mono_ns_ += 100000ULL;
    out.bytes.assign(bytes_.begin() + static_cast<std::ptrdiff_t>(offset_),
                     bytes_.begin() + static_cast<std::ptrdiff_t>(offset_ + take));
    offset_ += take;
    return RawReadStatus::kOk;
  }

  void Close() noexcept override {}

  RawSourceMetadata metadata() const override {
    RawSourceMetadata m{};
    m.mode = mode_;
    m.run_id = run_id_;
    m.source_id = source_id_;
    m.clock_policy = policy_;
    return m;
  }

  std::string last_error() const override { return {}; }

 private:
  std::vector<std::byte> bytes_;
  std::size_t chunk_size_{4096};
  std::string mode_;
  std::string run_id_;
  std::string source_id_;
  RawClockPolicy policy_{RawClockPolicy::kLiveEdge};
  std::uint64_t mono_ns_{0};
  std::size_t offset_{0};
  std::uint64_t seq_{0};
};

bool TestSigned24BitAndSyntheticFrames() {
  if (SignExtendAdc24(0x000000U) != 0 || SignExtendAdc24(0x004000U) != 16384 ||
      SignExtendAdc24(0x7FFFFFU) != 8388607 || SignExtendAdc24(0x800000U) != -8388608 ||
      SignExtendAdc24(0xFFFFFEU) != -2 || SignExtendAdc24(0xFFFFFFU) != -1) {
    std::cerr << "SignExtendAdc24 boundary checks failed\n";
    return false;
  }

  // Synthetic frame containing positive hits and 24-bit underflow-wrapped negative hits.
  const std::vector<std::pair<std::uint8_t, std::uint32_t>> hits = {
      {1U, 0x004123U},
      {64U, 0xFFFFFFU},    // -1 (underflow)
      {100U, 0xFFFE00U},   // -512 (underflow)
      {128U, 0x800000U},   // -8388608 (underflow)
  };
  const auto frame_bytes = BuildSyntheticUsbFrame(2U, 7U, 42U, 999U, 123456U, hits);

  Fx3BoardFrameDecoder decoder;
  Fx3DecodeContext ctx{};
  ctx.run_id = "synth-run";
  ctx.stream_id = "synth-stream";
  ctx.host_receive_mono_ns = 555555ULL;
  ctx.clock_policy = RawClockPolicy::kLiveEdge;

  DecodedBoardFrame decoded{};
  if (!decoder.DecodeFrame(ByteSpan{frame_bytes.data(), frame_bytes.size()}, ctx, decoded) ||
      decoded.validation_flags != kValidOk || !decoded.crc_ok || decoded.source_index != 2U ||
      decoded.frame_index != 7U || decoded.trigger_id != 42U || decoded.event_key != 42ULL ||
      decoded.dcm_sync_id != 999U || decoded.adm_sync_id != 999U ||
      decoded.device_timestamp_ticks != 123456U || decoded.unwrapped_device_ticks != 123456ULL ||
      decoded.chips.size() != 1U) {
    std::cerr << "synthetic frame header decode failed\n";
    return false;
  }

  const auto& chip = decoded.chips[0];
  if (chip.chip_id != 0U || chip.acquisition_ram_id != 1U || !chip.has_temp || !chip.has_vt ||
      !chip.has_cr0 || !chip.has_cr1 || chip.temp_raw != 0x6123U || chip.sr_raw != 0x03U ||
      chip.vt_raw != 0xC111U || chip.cr0_raw != 0x80010FU || chip.cr1_raw != 0xAC0837U ||
      chip.hits.size() != 4U || chip.chip_error_flags != kValidOk) {
    std::cerr << "synthetic chip metadata decode failed\n";
    return false;
  }

  if (chip.hits[0].channel_id != 1U || chip.hits[0].adc_raw != 0x004123U ||
      chip.hits[0].adc_signed != 0x4123 || chip.hits[0].underflow_wrapped ||
      chip.hits[1].channel_id != 64U || chip.hits[1].adc_raw != 0xFFFFFFU ||
      chip.hits[1].adc_signed != -1 || !chip.hits[1].underflow_wrapped ||
      chip.hits[2].channel_id != 100U || chip.hits[2].adc_signed != -512 ||
      !chip.hits[2].underflow_wrapped || chip.hits[3].channel_id != 128U ||
      chip.hits[3].adc_signed != -8388608 || !chip.hits[3].underflow_wrapped) {
    std::cerr << "synthetic hit/underflow decode mismatch\n";
    return false;
  }

  // Empty chip frame (0 hits, ee = 4) must decode cleanly.
  const auto empty_frame_bytes = BuildSyntheticUsbFrame(0U, 8U, 43U, 1000U, 200000U, {});
  DecodedBoardFrame empty_decoded{};
  if (!decoder.DecodeFrame(ByteSpan{empty_frame_bytes.data(), empty_frame_bytes.size()}, ctx,
                           empty_decoded) ||
      empty_decoded.validation_flags != kValidOk || empty_decoded.chips.size() != 1U ||
      !empty_decoded.chips[0].hits.empty() || !empty_decoded.chips[0].has_temp ||
      !empty_decoded.chips[0].has_vt || !empty_decoded.chips[0].has_cr0 ||
      !empty_decoded.chips[0].has_cr1) {
    std::cerr << "empty chip frame decode failed\n";
    return false;
  }

  // Verify PreprocessRunner counts underflow_hits accurately.
  TestMemoryChunkSource src(frame_bytes, frame_bytes.size(), "replay", "synth-underflow", "mem",
                            RawClockPolicy::kReplayRecordedTime, 1000ULL);
  PreprocessRunner runner;
  const PreprocessSummary sum = runner.Run(src);
  if (sum.decoded_frames != 1U || sum.total_hits != 4U || sum.underflow_hits != 3U ||
      sum.triggers != 1U || sum.coincidence_1p != 1U || sum.crc_errors != 0U) {
    std::cerr << "runner underflow summary mismatch (underflows=" << sum.underflow_hits << ")\n";
    return false;
  }

  return true;
}

bool TestRealFixturesAndParityInvariance() {
  // 1. Baseline T0 fixture: f1_baseline_t0.dat
  {
    const std::string f1_path = ResolveFixturePath("f1_baseline_t0.dat");
    const auto raw = ReadFileBytes(f1_path);
    if (raw.size() != 640740U) {
      std::cerr << "failed to read f1_baseline_t0.dat at " << f1_path << "\n";
      return false;
    }

    struct BaselineSink final : IDecodedFrameSink {
      bool first_seen{false};
      DecodedBoardFrame first_frame{};
      bool any_error{false};
      std::uint64_t prev_unwrapped{0};

      void OnDecodedFrame(const DecodedBoardFrame& frame) override {
        if (frame.validation_flags != kValidOk || !frame.crc_ok || frame.index_gap ||
            frame.chips.size() != 6U || frame.source_index > 2U || frame.trigger_mode != 0x0FU) {
          any_error = true;
        }
        if (first_seen && frame.unwrapped_device_ticks < prev_unwrapped) {
          any_error = true;
        }
        prev_unwrapped = frame.unwrapped_device_ticks;

        for (std::size_t c = 0; c < frame.chips.size(); ++c) {
          const auto& chip = frame.chips[c];
          if (chip.chip_id != c || chip.hits.size() != 128U || !chip.has_temp || !chip.has_vt ||
              !chip.has_cr0 || !chip.has_cr1 || (chip.cr0_raw & 0xFFFFU) != 0x010FU ||
              (chip.cr1_raw & 0xFFFFU) != 0x0837U || chip.chip_error_flags != kValidOk) {
            any_error = true;
          }
          std::array<bool, 128> seen_ch{};
          for (const auto& hit : chip.hits) {
            if (hit.channel_id < kFx3MinChannelId || hit.channel_id > kFx3MaxChannelId) {
              any_error = true;
              continue;
            }
            seen_ch[static_cast<std::size_t>(hit.channel_id - 1U)] = true;
          }
          if (!std::all_of(seen_ch.begin(), seen_ch.end(), [](bool v) { return v; })) {
            any_error = true;
          }
        }

        if (!first_seen) {
          first_seen = true;
          first_frame = frame;
        }
      }
    };

    TestMemoryChunkSource src(raw, 4096U, "replay", "f1-baseline", "mem",
                              RawClockPolicy::kReplayRecordedTime, 1000000ULL);
    BaselineSink sink;
    PreprocessRunner runner;
    const PreprocessSummary sum = runner.Run(src, &sink);

    if (sink.any_error || sum.decoded_frames != 198U || sum.valid_frames != 198U ||
        sum.invalid_frames != 0U || sum.status_frames_skipped != 3U ||
        sum.total_chips != 198U * 6U || sum.total_hits != 198U * 6U * 128U ||
        sum.crc_errors != 0U || sum.sync_mismatches != 0U || sum.index_gaps != 0U ||
        sum.chip_errors != 0U || sum.channel_errors != 0U || sum.triggers != 66U ||
        sum.coincidence_3p != 66U || sum.coincidence_2p != 0U || sum.coincidence_1p != 0U ||
        sum.canonical_sha256.size() != 64U) {
      std::cerr << "f1_baseline_t0.dat decode summary mismatch (frames=" << sum.decoded_frames
                << ", hits=" << sum.total_hits << ", triggers=" << sum.triggers
                << ", 3p=" << sum.coincidence_3p << ")\n";
      return false;
    }

    const auto& c0 = sink.first_frame.chips[0];
    if (c0.temp_raw != 0x5DA5U || c0.sr_raw != 0x04U || c0.vt_raw != 0xC207U ||
        (c0.cr0_raw & 0xFFFFU) != 0x010FU || (c0.cr1_raw & 0xFFFFU) != 0x0837U) {
      std::cerr << "f1_baseline_t0.dat first chip telemetry mismatch\n";
      return false;
    }
  }

  // 2. Cosmic T0 fixture: f2_cosmic_t0.dat + chunk-size & mode-metadata invariance
  {
    const std::string f2_path = ResolveFixturePath("f2_cosmic_t0.dat");
    const auto raw = ReadFileBytes(f2_path);
    if (raw.size() != 129880U) {
      std::cerr << "failed to read f2_cosmic_t0.dat at " << f2_path << "\n";
      return false;
    }

    std::string ref_sha;
    for (const std::size_t chunk_sz :
         {std::size_t{13}, std::size_t{512}, std::size_t{4096}, raw.size()}) {
      const bool as_live = (chunk_sz == 13U || chunk_sz == 4096U);
      TestMemoryChunkSource src(
          raw, chunk_sz, as_live ? "live" : "replay",
          as_live ? "live-run-A" : "replay-run-B",
          as_live ? "stream-a" : "stream-b",
          as_live ? RawClockPolicy::kLiveEdge : RawClockPolicy::kReplayHostNow,
          as_live ? 999999999ULL : 123456ULL);
      PreprocessRunner runner;
      const PreprocessSummary sum = runner.Run(src);

      if (sum.decoded_frames != 330U || sum.valid_frames != 330U || sum.invalid_frames != 0U ||
          sum.status_frames_skipped != 3U || sum.total_chips != 330U * 6U ||
          sum.total_hits != 18937U || sum.crc_errors != 0U || sum.sync_mismatches != 0U ||
          sum.index_gaps != 0U || sum.chip_errors != 0U || sum.channel_errors != 0U ||
          sum.timestamp_wraps != 1U || sum.triggers != 110U || sum.complete_frame_triggers != 110U ||
          sum.coincidence_0p != 0U || sum.coincidence_1p != 0U || sum.coincidence_2p != 60U ||
          sum.coincidence_3p != 50U || sum.canonical_sha256.size() != 64U) {
        std::cerr << "f2_cosmic_t0.dat decode summary mismatch for chunk_sz=" << chunk_sz
                  << " (frames=" << sum.decoded_frames << ", hits=" << sum.total_hits
                  << ", wraps=" << sum.timestamp_wraps << ", 2p=" << sum.coincidence_2p
                  << ", 3p=" << sum.coincidence_3p << ")\n";
        return false;
      }

      if (ref_sha.empty()) {
        ref_sha = sum.canonical_sha256;
      } else if (sum.canonical_sha256 != ref_sha) {
        std::cerr << "canonical_sha256 diverged for chunk_sz=" << chunk_sz << "\n";
        return false;
      }
    }
  }

  return true;
}

bool TestFaultInjections() {
  const std::string f2_path = ResolveFixturePath("f2_cosmic_t0.dat");
  const auto raw = ReadFileBytes(f2_path);
  if (raw.empty()) {
    std::cerr << "failed to read f2_cosmic_t0.dat for fault injection\n";
    return false;
  }

  // Extract first clean USB frame via Fx3StreamDemuxer.
  std::vector<std::byte> sample_frame;
  struct FirstFrameSink final : IDemuxSink {
    std::vector<std::byte>& out;
    explicit FirstFrameSink(std::vector<std::byte>& o) : out(o) {}
    void OnControlStatusBytes(muon::wire::fx3::ByteSpan, std::uint64_t) override {}
    void OnAcquisitionFrame(muon::wire::fx3::ByteSpan frame,
                            const DemuxFrameMeta&,
                            std::uint64_t) override {
      if (out.empty()) {
        out.assign(frame.data, frame.data + frame.size);
      }
    }
  };
  {
    FirstFrameSink sink(sample_frame);
    Fx3StreamDemuxer demuxer;
    demuxer.IngestChunk(muon::wire::fx3::ByteSpan{raw.data(), raw.size()}, 0ULL, sink);
  }
  if (sample_frame.empty()) {
    std::cerr << "failed to extract sample frame from f2_cosmic_t0.dat\n";
    return false;
  }

  Fx3DecodeContext ctx{};
  ctx.run_id = "fault-test";
  ctx.stream_id = "fault-stream";

  // (a) Truncated input
  {
    Fx3BoardFrameDecoder dec;
    DecodedBoardFrame out{};
    if (dec.DecodeFrame(ByteSpan{sample_frame.data(), 20U}, ctx, out) ||
        (out.validation_flags & kErrInvalidSize) == 0U) {
      std::cerr << "truncated frame not rejected with kErrInvalidSize\n";
      return false;
    }
  }

  // (b) Bit flip -> CRC mismatch
  {
    auto bad = sample_frame;
    bad[35] ^= std::byte{0x01};
    Fx3BoardFrameDecoder dec;
    DecodedBoardFrame out{};
    if (dec.DecodeFrame(ByteSpan{bad.data(), bad.size()}, ctx, out) || out.crc_ok ||
        (out.validation_flags & kErrCrcMismatch) == 0U) {
      std::cerr << "bit flip did not flag kErrCrcMismatch\n";
      return false;
    }
  }

  // (c) Sync mismatch with valid CRC
  {
    auto bad = sample_frame;
    bad[23] ^= std::byte{0x01};
    UpdateFrameCrc(bad);
    Fx3BoardFrameDecoder dec;
    DecodedBoardFrame out{};
    if (dec.DecodeFrame(ByteSpan{bad.data(), bad.size()}, ctx, out) || !out.crc_ok ||
        (out.validation_flags & kErrSyncMismatch) == 0U) {
      std::cerr << "sync mismatch did not flag kErrSyncMismatch\n";
      return false;
    }
  }

  // (d) Bad ADM trailer
  {
    auto bad = sample_frame;
    bad[bad.size() - 13U] ^= std::byte{0x01};
    UpdateFrameCrc(bad);
    Fx3BoardFrameDecoder dec;
    DecodedBoardFrame out{};
    if (dec.DecodeFrame(ByteSpan{bad.data(), bad.size()}, ctx, out) || !out.crc_ok ||
        (out.validation_flags & kErrBadAdmTrailer) == 0U) {
      std::cerr << "bad ADM trailer did not flag kErrBadAdmTrailer\n";
      return false;
    }
  }

  // (e) Bad USB trailer
  {
    auto bad = sample_frame;
    bad[bad.size() - 5U] ^= std::byte{0x01};
    UpdateFrameCrc(bad);
    Fx3BoardFrameDecoder dec;
    DecodedBoardFrame out{};
    if (dec.DecodeFrame(ByteSpan{bad.data(), bad.size()}, ctx, out) || !out.crc_ok ||
        (out.validation_flags & kErrBadUsbTrailer) == 0U) {
      std::cerr << "bad USB trailer did not flag kErrBadUsbTrailer\n";
      return false;
    }
  }

  // (f) Invalid hit channel IDs 0x00 and 0x81
  for (const std::uint8_t bad_ch : {std::uint8_t{0x00U}, std::uint8_t{0x81U}}) {
    auto bad = sample_frame;
    bad[36] = static_cast<std::byte>(bad_ch);
    UpdateFrameCrc(bad);
    Fx3BoardFrameDecoder dec;
    DecodedBoardFrame out{};
    if (dec.DecodeFrame(ByteSpan{bad.data(), bad.size()}, ctx, out) || !out.crc_ok ||
        (out.validation_flags & kErrBadHitChannel) == 0U || out.chips.empty() ||
        (out.chips[0].chip_error_flags & kErrBadHitChannel) == 0U) {
      std::cerr << "invalid hit channel did not flag kErrBadHitChannel\n";
      return false;
    }
  }

  // (g) Bad chip trailer tag 0x82 -> 0x84
  {
    auto bad = sample_frame;
    const std::size_t chip0_ee = static_cast<std::size_t>(bad[31]);
    const std::size_t tag82_off = 28U + (chip0_ee - 2U) * 4U + 4U;
    bad[tag82_off] = std::byte{0x84};
    UpdateFrameCrc(bad);
    Fx3BoardFrameDecoder dec;
    DecodedBoardFrame out{};
    if (dec.DecodeFrame(ByteSpan{bad.data(), bad.size()}, ctx, out) || !out.crc_ok ||
        (out.validation_flags & kErrBadChipTrailer) == 0U || out.chips.empty() ||
        (out.chips[0].chip_error_flags & kErrBadChipTrailer) == 0U || out.chips[0].has_cr0) {
      std::cerr << "bad chip trailer did not flag kErrBadChipTrailer\n";
      return false;
    }
  }

  // (h) HashDecodedFrame sensitivity: flipping any scientific field changes digest,
  //     changing mode-dependent fields does NOT change digest.
  {
    Fx3BoardFrameDecoder dec1;
    Fx3BoardFrameDecoder dec2;
    DecodedBoardFrame f1{};
    DecodedBoardFrame f2{};
    Fx3DecodeContext ctx2 = ctx;
    ctx2.run_id = "different-run";
    ctx2.stream_id = "different-stream";
    ctx2.host_receive_mono_ns = 987654321ULL;
    ctx2.recorded_mono_ns = 123456789ULL;
    ctx2.clock_policy = RawClockPolicy::kReplayHostNow;
    ctx2.raw_stream_offset = 4096ULL;

    if (!dec1.DecodeFrame(ByteSpan{sample_frame.data(), sample_frame.size()}, ctx, f1) ||
        !dec2.DecodeFrame(ByteSpan{sample_frame.data(), sample_frame.size()}, ctx2, f2)) {
      std::cerr << "clean frame decode failed during hash check\n";
      return false;
    }
    Sha256Hasher h1;
    Sha256Hasher h2;
    HashDecodedFrame(h1, f1);
    HashDecodedFrame(h2, f2);
    if (h1.FinalHex() != h2.FinalHex()) {
      std::cerr << "HashDecodedFrame unexpectedly depended on mode-specific metadata\n";
      return false;
    }

    f2.chips[0].temp_raw ^= 1U;
    Sha256Hasher h3;
    HashDecodedFrame(h3, f2);
    if (h1.FinalHex() == h3.FinalHex()) {
      std::cerr << "HashDecodedFrame failed to detect chip temp_raw mutation\n";
      return false;
    }
  }

  return true;
}

}  // namespace

int main() {
  if (!TestSigned24BitAndSyntheticFrames()) {
    return EXIT_FAILURE;
  }
  if (!TestRealFixturesAndParityInvariance()) {
    return EXIT_FAILURE;
  }
  if (!TestFaultInjections()) {
    return EXIT_FAILURE;
  }
  std::cout << "fx3_decoder_test ok (f1_baseline_t0 + f2_cosmic_t0 + signed24 + fault_injections)\n";
  return EXIT_SUCCESS;
}
