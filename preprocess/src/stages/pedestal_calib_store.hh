#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>

namespace muon::preprocess {

struct PedestalCalibEntry {
  float mean{16384.0f};
  float sigma{640.0f};
  bool valid{false};
  bool masked{false};
};

// ElecID32-keyed pedestal & mask store supporting header-based 4/5-col and
// 11/13-col muon_calib CSV formats (no fixed [8][8][128] array limits).
class PedestalCalibStore {
 public:
  void Clear() noexcept;
  void SetDefaults(float default_mean, float default_sigma) noexcept;

  [[nodiscard]] bool LoadFromCsvString(std::string_view csv_text, std::string& error_out);
  [[nodiscard]] bool LoadFromCsvFile(const std::string& path, std::string& error_out);

  [[nodiscard]] PedestalCalibEntry Lookup(std::uint32_t elec_id) const noexcept;
  [[nodiscard]] std::size_t size() const noexcept { return entries_.size(); }

 private:
  float default_mean_{16384.0f};
  float default_sigma_{640.0f};
  std::unordered_map<std::uint32_t, PedestalCalibEntry> entries_{};
};

}  // namespace muon::preprocess
