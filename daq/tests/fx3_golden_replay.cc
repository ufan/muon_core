#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "fx3_golden_expectations.hh"
#include "muon/daq/hardware/fx3_stream_demuxer.hh"

namespace {

constexpr int kSkipReturnCode = 77;

using muon::daq::ByteSpan;
using muon::daq::Fx3ScanSummary;
using muon::daq::ScanFx3RawStream;
using muon::daq::golden_test::ExpectedStreamSpec;
using muon::daq::golden_test::kGoldenFixtures;

std::filesystem::path ResolveDataRoot() {
  if (const char* env = std::getenv("MUON_DATA_ROOT"); env != nullptr && env[0] != '\0') {
    return std::filesystem::path(env);
  }
  return std::filesystem::path(MUON_DEFAULT_DATA_ROOT);
}

std::vector<std::byte> ReadFileBytes(const std::filesystem::path& path) {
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

bool MatchesGolden(const Fx3ScanSummary& got, const ExpectedStreamSpec& exp) {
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
      got.demux.adm_frame_counts != exp.adm_frame_counts ||
      got.captured_status_frames.size() != exp.status_frames) {
    return false;
  }
  for (std::size_t i = 0; i < got.captured_status_frames.size(); ++i) {
    if (got.captured_status_frames[i] != exp.status_bytes[i]) {
      return false;
    }
  }
  return true;
}

}  // namespace

int main() {
  const std::filesystem::path root = ResolveDataRoot();

  for (const auto& exp : kGoldenFixtures) {
    const std::filesystem::path ds_dir =
        root / std::string(exp.dataset_id) / std::string(exp.dataset_ver);
    if (!std::filesystem::is_directory(ds_dir)) {
      // Per testdata/README.md: skip (do not fail) when dataset version is absent locally,
      // naming the missing <id>@<version>.
      std::cout << "SKIP: missing golden dataset " << exp.dataset_ref << " under " << root << "\n";
      return kSkipReturnCode;
    }
  }

  std::uint64_t total_verified_frames = 0;
  for (const auto& exp : kGoldenFixtures) {
    const std::filesystem::path file_path = root / std::string(exp.dataset_id) /
                                            std::string(exp.dataset_ver) /
                                            std::string(exp.relpath);
    const std::vector<std::byte> raw = ReadFileBytes(file_path);
    if (raw.size() != exp.total_bytes) {
      std::cerr << "golden file size mismatch for " << exp.fixture_id << " (" << file_path
                << "): expected " << exp.total_bytes << ", got " << raw.size() << "\n";
      return EXIT_FAILURE;
    }

    const Fx3ScanSummary summary =
        ScanFx3RawStream(ByteSpan{raw.data(), raw.size()}, 65536U);
    if (!MatchesGolden(summary, exp)) {
      std::cerr << "golden verification failed on " << exp.fixture_id << " ("
                << exp.dataset_ref << "): frames=" << summary.demux.usb_frames
                << " status=" << summary.demux.status_frames
                << " crc_err=" << summary.demux.crc_errors
                << " gaps=" << summary.demux.continuity_gaps
                << " sync_err=" << summary.demux.sync_mismatches
                << " chip_err=" << summary.chip_word_errors << "\n";
      return EXIT_FAILURE;
    }
    total_verified_frames += summary.demux.usb_frames;
  }

  std::cout << "fx3_golden_replay ok (fixtures=" << kGoldenFixtures.size()
            << ", total_usb_frames=" << total_verified_frames << ")\n";
  return EXIT_SUCCESS;
}
