#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace muon::tools::legacy_convert {

struct LegacyConvertOptions {
  std::string legacy_dir{};
  std::string out_dir{};
  std::string package_id{};
  std::string detector_model{};
  std::string author{"muon-legacy-convert"};
  std::string created_utc{"2026-12-22T00:00:00Z"};
  std::string pedigree{"CONVERTED_LEGACY"};
  std::optional<std::string> pedestal_csv_path{};
  std::optional<std::string> threshold_csv_path{};
};

struct LegacyConvertReport {
  bool ok{false};
  std::string error{};
  std::string package_id{};
  std::string detector_model{};
  std::uint32_t chamber_count{0U};
  std::uint32_t adm_count{0U};
  std::vector<std::uint32_t> chips_per_adm_list{};
  std::size_t mapped_channels{0U};
  std::size_t unconnected_channels{0U};
  std::vector<std::string> written_files{};
};

[[nodiscard]] bool ConvertLegacySiteDir(const LegacyConvertOptions& opts,
                                        LegacyConvertReport& report_out);

}  // namespace muon::tools::legacy_convert
