#include <unistd.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "muon/edm/time.hh"
#include "muon/preprocess/preprocess_runner.hh"
#include "muon/preprocess/raw_chunk_source.hh"

namespace {

using json = nlohmann::json;
using namespace muon::preprocess;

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

std::vector<RawStreamChunk> ChunkBytes(const std::vector<std::byte>& bytes,
                                       std::size_t chunk_sz,
                                       muon::edm::RawClockPolicy policy,
                                       const std::string& run_id) {
  std::vector<RawStreamChunk> out;
  std::size_t off = 0U;
  std::uint64_t seq = 0U;
  std::uint64_t mono_ns = 1000000000ULL;
  while (off < bytes.size()) {
    const std::size_t take = std::min(chunk_sz, bytes.size() - off);
    RawStreamChunk c;
    c.sequence_no = seq++;
    c.stream_offset_bytes = off;
    c.observed_mono_ns = mono_ns;
    c.recorded_mono_ns = (policy == muon::edm::RawClockPolicy::kReplayRecordedTime) ? mono_ns : 0U;
    c.clock_policy = policy;
    c.run_id = run_id;
    c.source_id = "chunked-parity";
    c.bytes.assign(bytes.begin() + static_cast<std::ptrdiff_t>(off),
                   bytes.begin() + static_cast<std::ptrdiff_t>(off + take));
    mono_ns += 500000ULL;
    off += take;
    out.push_back(std::move(c));
  }
  return out;
}

bool AssertSummariesParity(const std::string& label,
                           const PreprocessSummary& a,
                           const PreprocessSummary& b) {
  if (a.canonical_sha256.size() != 64U || a.canonical_sha256 != b.canonical_sha256) {
    std::cerr << label << ": canonical_sha256 mismatch: a=" << a.canonical_sha256
              << " b=" << b.canonical_sha256 << "\n";
    return false;
  }
  if (a.decoded_frames != b.decoded_frames || a.valid_frames != b.valid_frames ||
      a.invalid_frames != b.invalid_frames || a.total_chips != b.total_chips ||
      a.total_hits != b.total_hits || a.underflow_hits != b.underflow_hits ||
      a.crc_errors != b.crc_errors || a.sync_mismatches != b.sync_mismatches ||
      a.index_gaps != b.index_gaps || a.chip_errors != b.chip_errors ||
      a.channel_errors != b.channel_errors || a.timestamp_wraps != b.timestamp_wraps ||
      a.triggers != b.triggers || a.coincidence_0p != b.coincidence_0p ||
      a.coincidence_1p != b.coincidence_1p || a.coincidence_2p != b.coincidence_2p ||
      a.coincidence_3p != b.coincidence_3p ||
      a.complete_frame_triggers != b.complete_frame_triggers ||
      a.peak_trigger_rate_hz != b.peak_trigger_rate_hz || a.burst_count != b.burst_count ||
      a.adm_frame_counts != b.adm_frame_counts) {
    std::cerr << label << ": aggregate counters mismatch\n";
    return false;
  }

  for (std::size_t adm = 0; adm < kMaxPreprocessAdms; ++adm) {
    for (std::size_t chip = 0; chip < kMaxPreprocessChipsPerAdm; ++chip) {
      const auto& ca = a.chip_stats[adm][chip];
      const auto& cb = b.chip_stats[adm][chip];
      if (ca.frames != cb.frames || ca.hits != cb.hits ||
          ca.underflow_hits != cb.underflow_hits || ca.error_frames != cb.error_frames ||
          ca.temp.count != cb.temp.count || ca.vt.count != cb.vt.count ||
          std::fabs(ca.temp.mean - cb.temp.mean) > 1e-12 ||
          std::fabs(ca.temp.stddev() - cb.temp.stddev()) > 1e-12 ||
          std::fabs(ca.vt.mean - cb.vt.mean) > 1e-12 ||
          std::fabs(ca.vt.stddev() - cb.vt.stddev()) > 1e-12 ||
          ca.channel_hit_counts != cb.channel_hit_counts) {
        std::cerr << label << ": chip_stats mismatch\n";
        return false;
      }
    }
  }
  return true;
}

bool RunParityCase(const char* fixture_name,
                   const std::string& tag,
                   std::uint64_t expected_frames,
                   std::uint64_t expected_hits,
                   std::uint64_t expected_triggers,
                   std::uint64_t expected_2p,
                   std::uint64_t expected_3p) {
  const std::string fixture_path = ResolveFixturePath(fixture_name);
  const auto raw = ReadFileBytes(fixture_path);
  if (raw.empty()) {
    std::cerr << "failed to read fixture " << fixture_path << "\n";
    return false;
  }

  const std::string telemetry_path =
      "/tmp/muon_preprocess_parity_" + std::to_string(static_cast<long>(::getpid())) + "_" + tag +
      ".jsonl";
  std::remove(telemetry_path.c_str());

  // 1. Small misaligned 13B chunks (live-edge policy).
  MemoryChunkSource tiny_src(
      RawSourceMetadata{"memory_13b", "run-13b-" + tag, "stream-a",
                        muon::edm::RawClockPolicy::kLiveEdge},
      ChunkBytes(raw, 13U, muon::edm::RawClockPolicy::kLiveEdge, "run-13b-" + tag));
  PreprocessRunnerConfig cfg;
  cfg.telemetry_jsonl_path = telemetry_path;
  cfg.telemetry_interval_s = 0.001;
  PreprocessRunner tiny_runner(cfg);
  const PreprocessSummary s_tiny = tiny_runner.Run(tiny_src);

  // 2. 4096B chunks (replay-recorded policy).
  MemoryChunkSource mid_src(
      RawSourceMetadata{"memory_4k", "run-4k-" + tag, "stream-b",
                        muon::edm::RawClockPolicy::kReplayRecordedTime},
      ChunkBytes(raw, 4096U, muon::edm::RawClockPolicy::kReplayRecordedTime, "run-4k-" + tag));
  PreprocessRunner mid_runner;
  const PreprocessSummary s_mid = mid_runner.Run(mid_src);

  // 3. Bare legacy .dat via RawDatChunkSource.
  RawDatChunkSource dat_src(fixture_path, 262144U, "dat-" + tag);
  PreprocessRunner dat_runner;
  const PreprocessSummary s_dat = dat_runner.Run(dat_src);

  const json doc = json::parse(PreprocessSummaryToJson(s_dat, false), nullptr, false);
  bool json_ok = !doc.is_discarded() &&
                 doc.value("decoded_frames", std::uint64_t{0}) == expected_frames &&
                 doc.value("triggers", std::uint64_t{0}) == expected_triggers;
  std::remove(telemetry_path.c_str());

  if (!json_ok || s_tiny.decoded_frames != expected_frames || s_tiny.total_hits != expected_hits ||
      s_tiny.triggers != expected_triggers || s_tiny.coincidence_2p != expected_2p ||
      s_tiny.coincidence_3p != expected_3p || s_tiny.crc_errors != 0U) {
    std::cerr << tag << ": summary assertion failed\n";
    return false;
  }

  return AssertSummariesParity(tag + " 13B vs 4K", s_tiny, s_mid) &&
         AssertSummariesParity(tag + " 13B vs RawDatChunkSource", s_tiny, s_dat);
}

bool RunBoundaryAndDropResetTest() {
  const auto f1 = ReadFileBytes(ResolveFixturePath("f1_baseline_t0.dat"));
  const auto f2 = ReadFileBytes(ResolveFixturePath("f2_cosmic_t0.dat"));
  if (f1.size() < 4096U || f2.size() < 4096U) {
    std::cerr << "boundary test: failed to load fixtures\n";
    return false;
  }

  RawStreamChunk c0{};
  c0.sequence_no = 1;
  c0.flags = kRawChunkFlagRunStart;
  c0.bytes.assign(f1.begin(), f1.begin() + 1500);

  RawStreamChunk c1{};
  c1.sequence_no = 2;
  c1.flags = kRawChunkFlagRunStart;
  c1.bytes.assign(f2.begin(), f2.begin() + 1500);

  RawStreamChunk c2{};
  c2.sequence_no = 6;
  c2.dropped_chunks_before = 3;
  c2.bytes.assign(f2.begin(), f2.begin() + 1500);

  RawStreamChunk c3{};
  c3.sequence_no = 9;
  c3.dropped_chunks_before = 2;
  c3.bytes = f2;

  MemoryChunkSource src(RawSourceMetadata{"scripted", "run-boundary-test", "scripted",
                                          muon::edm::RawClockPolicy::kLiveEdge},
                        {std::move(c0), std::move(c1), std::move(c2), std::move(c3)});
  PreprocessRunner runner;
  const PreprocessSummary sum = runner.Run(src);

  if (sum.crc_errors != 0U || sum.invalid_frames != 0U || sum.decoded_frames < 330U ||
      sum.dropped_chunks_reported != 5U) {
    std::cerr << "boundary/drop reset test failed: decoded=" << sum.decoded_frames
              << " crc=" << sum.crc_errors << " dropped=" << sum.dropped_chunks_reported << "\n";
    return false;
  }
  return true;
}

}  // namespace

int main() {
  if (!RunParityCase("f2_cosmic_t0.dat", "cosmic", 330U, 18937U, 110U, 60U, 50U)) {
    return EXIT_FAILURE;
  }
  if (!RunParityCase("f1_baseline_t0.dat", "baseline", 198U, 198U * 6U * 128U, 66U, 0U, 66U)) {
    return EXIT_FAILURE;
  }
  if (!RunBoundaryAndDropResetTest()) {
    return EXIT_FAILURE;
  }
  std::cout << "preprocess_parity_test ok (chunked vs RawDat parity on F1 & F2 + boundary/drop reset)\n";
  return EXIT_SUCCESS;
}
