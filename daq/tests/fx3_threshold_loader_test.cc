#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

#include <nlohmann/json.hpp>

#include "muon/daq/hardware/fx3_threshold_loader.hh"
#include "muon/daq/hardware/fx3_wire_codec.hh"

namespace {

namespace fs = std::filesystem;

using muon::daq::kFx3ChannelsPerChip;
using muon::daq::kFx3PedestalCenter;
using muon::daq::LoadFx3ThresholdsFromCsv;
using muon::daq::LoadFx3ThresholdsFromFile;
using muon::daq::LoadFx3ThresholdsFromJson;
using muon::daq::ThresholdConvention;

std::string BuildValidChannelsJson(std::size_t adms,
                                   std::size_t chips_per_adm,
                                   const std::string& domain) {
  nlohmann::json root;
  root["schema_version"] = 1;
  root["chips_per_adm"] = chips_per_adm;
  root["value_domain"] = domain;
  nlohmann::json channels = nlohmann::json::array();
  for (std::size_t adm = 0; adm < adms; ++adm) {
    for (std::size_t chip = 0; chip < chips_per_adm; ++chip) {
      for (std::size_t ch = 0; ch < kFx3ChannelsPerChip; ++ch) {
        const std::uint32_t base = (domain == "wire") ? 0x0500U : (kFx3PedestalCenter + 0x0500U);
        const std::uint32_t val =
            base + static_cast<std::uint32_t>((adm * 1000U) + (chip * 100U) + ch);
        channels.push_back({{"adm", adm}, {"chip", chip}, {"ch", ch}, {"threshold", val}});
      }
    }
  }
  root["channels"] = std::move(channels);
  return root.dump();
}

std::string BuildValidChipsJson(std::size_t adms, std::size_t chips_per_adm) {
  nlohmann::json root;
  root["value_domain"] = "absolute";
  root["threshold_convention"] = "field_relative";
  nlohmann::json chips = nlohmann::json::array();
  for (std::size_t adm = 0; adm < adms; ++adm) {
    for (std::size_t chip = 0; chip < chips_per_adm; ++chip) {
      nlohmann::json arr = nlohmann::json::array();
      for (std::size_t ch = 0; ch < kFx3ChannelsPerChip; ++ch) {
        arr.push_back(kFx3PedestalCenter + 0x0800U + static_cast<std::uint32_t>(ch));
      }
      chips.push_back({{"adm", adm}, {"chip", chip}, {"thresholds", std::move(arr)}});
    }
  }
  root["chips"] = std::move(chips);
  return root.dump();
}

std::string BuildValidCsv(std::size_t adms, std::size_t chips_per_adm, bool wire_domain) {
  std::ostringstream oss;
  oss << "# per-channel threshold test file\n";
  oss << "adm,chip,ch," << (wire_domain ? "wire_threshold" : "threshold") << "\n";
  for (std::size_t adm = 0; adm < adms; ++adm) {
    for (std::size_t chip = 0; chip < chips_per_adm; ++chip) {
      for (std::size_t ch = 0; ch < kFx3ChannelsPerChip; ++ch) {
        const std::uint32_t val =
            (wire_domain ? 0x0700U : (kFx3PedestalCenter + 0x0700U)) +
            static_cast<std::uint32_t>((adm * 256U) + ch);
        if ((ch % 2U) == 0U) {
          oss << adm << "," << chip << "," << ch << ",0x" << std::hex << val << std::dec << "\n";
        } else {
          oss << adm << "," << chip << "," << ch << "," << val << "\n";
        }
      }
    }
  }
  return oss.str();
}

}  // namespace

int main() {
  // 1. Valid JSON (channels array, absolute domain) for 3 ADMs x 6 chips = 2,304 channels.
  {
    const std::string json_txt = BuildValidChannelsJson(3, 6, "absolute");
    const auto res =
        LoadFx3ThresholdsFromJson(json_txt, 6, ThresholdConvention::kFieldRelative);
    if (!res.ok || res.adm_count != 3U || res.chip_count != 18U || res.channel_count != 2304U ||
        res.chip_thresholds.size() != 18U || res.content_sha256.size() != 64U) {
      std::cerr << "valid channels JSON failed: " << res.error << "\n";
      return EXIT_FAILURE;
    }
    const std::uint32_t expected_2_5_127 = kFx3PedestalCenter + 0x0500U + 2000U + 500U + 127U;
    if (res.chip_thresholds[2 * 6 + 5][127] != expected_2_5_127) {
      std::cerr << "channels JSON value mismatch at (2,5,127): got "
                << res.chip_thresholds[2 * 6 + 5][127] << " expected " << expected_2_5_127 << "\n";
      return EXIT_FAILURE;
    }
  }

  // 2. Valid JSON (channels array, wire domain -> normalized to absolute + 0x4000).
  {
    const std::string json_txt = BuildValidChannelsJson(1, 2, "wire");
    const auto res =
        LoadFx3ThresholdsFromJson(json_txt, 2, ThresholdConvention::kFieldRelative);
    if (!res.ok || res.channel_count != 256U ||
        res.chip_thresholds[0][0] != (kFx3PedestalCenter + 0x0500U) ||
        res.chip_thresholds[1][10] != (kFx3PedestalCenter + 0x0500U + 100U + 10U)) {
      std::cerr << "wire-domain JSON normalization failed: " << res.error << "\n";
      return EXIT_FAILURE;
    }
  }

  // 3. Valid JSON (compact chips array).
  {
    const std::string json_txt = BuildValidChipsJson(2, 6);
    const auto res =
        LoadFx3ThresholdsFromJson(json_txt, 6, ThresholdConvention::kFieldRelative);
    if (!res.ok || res.adm_count != 2U || res.chip_count != 12U || res.channel_count != 1536U ||
        res.chip_thresholds[6][42] != (kFx3PedestalCenter + 0x0800U + 42U)) {
      std::cerr << "compact chips JSON failed: " << res.error << "\n";
      return EXIT_FAILURE;
    }
  }

  // 4. Valid CSV (decimal + hex, absolute & wire_threshold).
  {
    const auto abs_res = LoadFx3ThresholdsFromCsv(
        BuildValidCsv(3, 6, false), 6, ThresholdConvention::kFieldRelative);
    const auto wire_res = LoadFx3ThresholdsFromCsv(
        BuildValidCsv(3, 6, true), 6, ThresholdConvention::kFieldRelative);
    if (!abs_res.ok || !wire_res.ok || abs_res.channel_count != 2304U ||
        abs_res.chip_thresholds != wire_res.chip_thresholds) {
      std::cerr << "CSV absolute vs wire parity failed: abs=" << abs_res.error
                << " wire=" << wire_res.error << "\n";
      return EXIT_FAILURE;
    }
  }

  // 5. File auto-detection roundtrip for both JSON and CSV.
  {
    const fs::path tmp_dir =
        fs::temp_directory_path() / "muon_daq_threshold_loader_test_files";
    fs::remove_all(tmp_dir);
    fs::create_directories(tmp_dir);

    const fs::path json_path = tmp_dir / "th.json";
    const fs::path csv_path = tmp_dir / "th.csv";
    {
      std::ofstream out(json_path);
      out << BuildValidChipsJson(1, 6);
    }
    {
      std::ofstream out(csv_path);
      out << BuildValidCsv(1, 6, true);
    }

    const auto fj =
        LoadFx3ThresholdsFromFile(json_path.string(), 6, ThresholdConvention::kFieldRelative);
    const auto fc =
        LoadFx3ThresholdsFromFile(csv_path.string(), 6, ThresholdConvention::kFieldRelative);
    fs::remove_all(tmp_dir);
    if (!fj.ok || !fc.ok || fj.channel_count != 768U || fc.channel_count != 768U) {
      std::cerr << "LoadFx3ThresholdsFromFile roundtrip failed: json=" << fj.error
                << " csv=" << fc.error << "\n";
      return EXIT_FAILURE;
    }
  }

  // 6. Strict rejection cases: incomplete channels, duplicates, out-of-range adm/chip/ch,
  //    below-0x4000 absolute under field_relative, convention mismatch, missing file.
  {
    // Incomplete chip (127 channels instead of 128).
    nlohmann::json incomplete;
    incomplete["chips"] = nlohmann::json::array(
        {{{"adm", 0}, {"chip", 0}, {"thresholds", std::vector<std::uint32_t>(127, 0x4A00U)}}});
    if (LoadFx3ThresholdsFromJson(incomplete.dump(), 6, ThresholdConvention::kFieldRelative).ok) {
      std::cerr << "expected rejection for 127-channel chip\n";
      return EXIT_FAILURE;
    }

    // Duplicate channel in CSV.
    std::ostringstream dup_csv;
    dup_csv << "adm,chip,ch,threshold\n";
    for (std::size_t ch = 0; ch < 128; ++ch) {
      dup_csv << "0,0," << ch << ",0x4A00\n";
    }
    dup_csv << "0,0,5,0x4B00\n";
    if (LoadFx3ThresholdsFromCsv(dup_csv.str(), 6, ThresholdConvention::kFieldRelative).ok) {
      std::cerr << "expected rejection for duplicate CSV channel\n";
      return EXIT_FAILURE;
    }

    // Out-of-bounds channel (ch=128) in CSV.
    if (LoadFx3ThresholdsFromCsv("adm,chip,ch,threshold\n0,0,128,0x4A00\n", 6,
                                 ThresholdConvention::kFieldRelative)
            .ok) {
      std::cerr << "expected rejection for ch=128\n";
      return EXIT_FAILURE;
    }

    // Out-of-bounds chip (chip=6 when chips_per_adm=6).
    if (LoadFx3ThresholdsFromCsv("adm,chip,ch,threshold\n0,6,0,0x4A00\n", 6,
                                 ThresholdConvention::kFieldRelative)
            .ok) {
      std::cerr << "expected rejection for chip=6\n";
      return EXIT_FAILURE;
    }

    // Out-of-bounds value (< 0x4000 absolute under field_relative).
    nlohmann::json low_val;
    low_val["chips"] = nlohmann::json::array(
        {{{"adm", 0}, {"chip", 0}, {"thresholds", std::vector<std::uint32_t>(128, 0x3FFFU)}}});
    if (LoadFx3ThresholdsFromJson(low_val.dump(), 6, ThresholdConvention::kFieldRelative).ok) {
      std::cerr << "expected rejection for absolute < 0x4000 under field_relative\n";
      return EXIT_FAILURE;
    }
    // Same value MUST succeed under lab_absolute!
    if (!LoadFx3ThresholdsFromJson(low_val.dump(), 6, ThresholdConvention::kLabAbsolute).ok) {
      std::cerr << "expected 0x3FFF to succeed under lab_absolute\n";
      return EXIT_FAILURE;
    }

    // Convention mismatch in JSON header.
    const std::string field_json = BuildValidChipsJson(1, 6);
    if (LoadFx3ThresholdsFromJson(field_json, 6, ThresholdConvention::kLabAbsolute).ok) {
      std::cerr << "expected rejection for threshold_convention mismatch\n";
      return EXIT_FAILURE;
    }

    // Missing file.
    if (LoadFx3ThresholdsFromFile("/nonexistent/muon_th_missing.json", 6,
                                  ThresholdConvention::kFieldRelative)
            .ok) {
      std::cerr << "expected rejection for missing threshold file\n";
      return EXIT_FAILURE;
    }
  }

  std::cout << "fx3_threshold_loader_test ok\n";
  return EXIT_SUCCESS;
}
