#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>

#include "muon/conditions/v3/builtin_types.hh"
#include "muon/edm/ids.hh"

namespace muon::preprocess {

struct PedestalCalibEntry {
  float mean{16384.0f};
  float sigma{640.0f};
  bool valid{false};
  bool masked{false};
};

// ElecID32-keyed pedestal & mask store supporting v3 PlanarPedestal / PlanarTriggerThreshold
// payloads as well as standalone CSV files, with O(1) dense flat array lookup for standard
// FX3 channels (adm < 8, chip < 8, ch < 128) and overflow hash-table fallback.
class PedestalCalibStore {
 public:
  static constexpr std::size_t kDenseAdms = 8U;
  static constexpr std::size_t kDenseChips = 8U;
  static constexpr std::size_t kDenseChannels = 128U;
  static constexpr std::size_t kDenseTotal = kDenseAdms * kDenseChips * kDenseChannels;

  PedestalCalibStore() { Clear(); }

  void Clear() noexcept;
  void SetDefaults(float default_mean, float default_sigma) noexcept;

  void LoadFromPlanarPedestal(
      const muon::conditions::v3::PlanarPedestal& ped,
      const muon::conditions::v3::PlanarTriggerThreshold* thr = nullptr);

  [[nodiscard]] bool LoadFromCsvString(std::string_view csv_text, std::string& error_out);
  [[nodiscard]] bool LoadFromCsvFile(const std::string& path, std::string& error_out);

  [[nodiscard]] PedestalCalibEntry Lookup(std::uint32_t elec_id) const noexcept {
    const auto f = muon::edm::UnpackElecId32(elec_id);
    if (f.board < kDenseAdms && f.group < kDenseChips && f.channel < kDenseChannels) {
      const std::size_t idx =
          (static_cast<std::size_t>(f.board) * kDenseChips + static_cast<std::size_t>(f.group)) *
              kDenseChannels +
          static_cast<std::size_t>(f.channel);
      const auto& e = dense_[idx];
      if (e.valid) {
        return e;
      }
      return PedestalCalibEntry{default_mean_, default_sigma_, false, false};
    }
    const auto it = overflow_.find(elec_id);
    if (it != overflow_.end()) {
      return it->second;
    }
    return PedestalCalibEntry{default_mean_, default_sigma_, false, false};
  }

  [[nodiscard]] std::size_t size() const noexcept { return count_; }

 private:
  void InsertEntry(std::uint32_t elec_id, const PedestalCalibEntry& entry);

  float default_mean_{16384.0f};
  float default_sigma_{640.0f};
  std::size_t count_{0U};
  std::array<PedestalCalibEntry, kDenseTotal> dense_{};
  std::unordered_map<std::uint32_t, PedestalCalibEntry> overflow_{};
};

}  // namespace muon::preprocess
