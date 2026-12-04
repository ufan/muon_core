#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "muon/daq/hardware/fx3_wire_codec.hh"

namespace muon::daq {

inline constexpr std::size_t kFx3MaxAdmsCount = 8U;

struct Fx3ThresholdLoadResult {
  bool ok{false};
  std::string error{};
  std::size_t adm_count{0};
  std::size_t chip_count{0};
  std::size_t channel_count{0};
  // Indexed by (adm * chips_per_adm + chip)[ch], storing absolute ADC thresholds
  // suitable for Fx3BoardConfig::chip_thresholds and EncodeThresholdDataCommand().
  std::vector<std::array<std::uint32_t, kFx3ChannelsPerChip>> chip_thresholds{};
  std::string content_sha256{};
};

// Parses and strictly validates per-channel thresholds from a JSON string.
// Supported JSON shapes:
//   1. {"value_domain": "absolute"|"wire", "channels": [{"adm":0,"chip":0,"ch":0,"threshold":18944}, ...]}
//   2. {"value_domain": "absolute"|"wire", "chips": [{"adm":0,"chip":0,"thresholds":[...128...]}, ...]}
// Validates adm in [0, 7], chip in [0, chips_per_adm-1], ch in [0, 127], no duplicates,
// complete 128-channel coverage for every populated (adm, chip), and valid 24-bit wire range
// under `convention`.
[[nodiscard]] Fx3ThresholdLoadResult LoadFx3ThresholdsFromJson(
    std::string_view json_text,
    std::size_t chips_per_adm,
    ThresholdConvention convention,
    std::uint32_t default_absolute_threshold = 0x00004A00U);

// Parses and strictly validates per-channel thresholds from CSV text.
// Expected header (optional '#' comment lines):
//   adm,chip,ch,threshold      (absolute domain, default)
//   adm,chip,ch,wire_threshold (wire domain; converted via `convention`)
// Numeric values accept decimal or 0x-prefixed hexadecimal.
[[nodiscard]] Fx3ThresholdLoadResult LoadFx3ThresholdsFromCsv(
    std::string_view csv_text,
    std::size_t chips_per_adm,
    ThresholdConvention convention,
    std::uint32_t default_absolute_threshold = 0x00004A00U);

// Loads a JSON or CSV per-channel threshold file from disk (format auto-detected by extension
// or leading JSON '{' token) with strict validation.
[[nodiscard]] Fx3ThresholdLoadResult LoadFx3ThresholdsFromFile(
    const std::string& path,
    std::size_t chips_per_adm,
    ThresholdConvention convention,
    std::uint32_t default_absolute_threshold = 0x00004A00U);

}  // namespace muon::daq
