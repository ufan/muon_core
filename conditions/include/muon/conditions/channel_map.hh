#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "muon/conditions/schema_validator.hh"

namespace muon::conditions {

inline constexpr std::uint32_t kDefaultChannelsPerChip = 128U;

struct ChannelMappingEntry {
  std::uint8_t adm{0};
  std::uint8_t chip{0};
  std::uint8_t ch{0};
  bool connected{false};
  std::int8_t layer{-1};
  char axis{'-'};  // 'X', 'Y', or '-'
  std::int16_t strip{-1};
};

struct ChannelMapMeta {
  int schema_version{1};
  std::string map_id{};
  std::string detector_model{};
  std::string site_id{};
  std::uint32_t layer_count{0};
  std::uint32_t adm_count{0};
  std::uint32_t chips_per_adm{0};
  // Optional per-ADM physical chip counts for mixed stations (e.g. [6, 8, 6] when mixing
  // 0.4/1.0/1.6 mm 6-chip ADMs with 0.8 mm x 512 8-chip ADMs). When empty, all ADMs have
  // `chips_per_adm` physical chips.
  std::vector<std::uint32_t> chips_per_adm_list{};
  std::uint32_t channels_per_chip{kDefaultChannelsPerChip};
  std::uint32_t mapped_count{0};
  std::uint32_t unconnected_count{0};
  std::string payload_format{"csv.v1"};
  std::string payload_sha256{};
};

// Immutable authoritative electronic-to-detector ChannelMap with O(1) lookup by (adm, chip, ch)
// and indexed per-plane (layer, axis) channel lists (ADR-017, Q5).
class ChannelMap {
 public:
  ChannelMap() = default;

  // Builds a validated ChannelMap from metadata and complete dense entries.
  [[nodiscard]] static bool Build(ChannelMapMeta meta,
                                  std::vector<ChannelMappingEntry> entries,
                                  ChannelMap& out,
                                  std::string& error_out);

  // O(1) lookup by electronic (adm, chip, ch). Returns nullptr if out of bounds.
  [[nodiscard]] const ChannelMappingEntry* Lookup(std::uint8_t adm,
                                                  std::uint8_t chip,
                                                  std::uint8_t ch) const noexcept;
  // Lookup by packed FX3/ElecID32.
  [[nodiscard]] const ChannelMappingEntry* LookupByElecId(std::uint32_t elec_id) const noexcept;

  // Multi-candidate multiplexed channel helpers.
  [[nodiscard]] const std::vector<ChannelMappingEntry>& MuxCandidates(
      std::uint8_t adm,
      std::uint8_t chip,
      std::uint8_t ch) const noexcept;
  [[nodiscard]] bool HasMuxMappings() const noexcept { return !mux_index_.empty(); }
  void RegisterMuxCandidates(std::uint8_t adm,
                             std::uint8_t chip,
                             std::uint8_t ch,
                             std::vector<ChannelMappingEntry> candidates);

  // Returns all connected entries on a given detector plane (layer, axis).
  [[nodiscard]] const std::vector<ChannelMappingEntry>& PlaneChannels(
      std::int8_t layer,
      char axis) const noexcept;

  // Returns all populated (layer, axis) planes in deterministic ascending order.
  [[nodiscard]] std::vector<std::pair<std::int8_t, char>> Planes() const;

  [[nodiscard]] const ChannelMapMeta& meta() const noexcept { return meta_; }
  [[nodiscard]] const std::vector<ChannelMappingEntry>& entries() const noexcept {
    return entries_;
  }
  [[nodiscard]] std::size_t mapped_count() const noexcept { return mapped_count_; }
  [[nodiscard]] std::size_t unconnected_count() const noexcept { return unconnected_count_; }
  [[nodiscard]] std::size_t total_count() const noexcept { return entries_.size(); }
  [[nodiscard]] std::uint32_t adm_count() const noexcept { return meta_.adm_count; }
  [[nodiscard]] std::uint32_t chips_per_adm() const noexcept { return meta_.chips_per_adm; }
  [[nodiscard]] std::uint32_t ChipsOnAdm(std::uint8_t adm) const noexcept {
    if (adm >= meta_.adm_count) {
      return 0U;
    }
    if (!meta_.chips_per_adm_list.empty() && adm < meta_.chips_per_adm_list.size()) {
      return meta_.chips_per_adm_list[adm];
    }
    return meta_.chips_per_adm;
  }
  [[nodiscard]] bool IsPhysicalChannel(std::uint8_t adm,
                                       std::uint8_t chip,
                                       std::uint8_t ch) const noexcept {
    return adm < meta_.adm_count && chip < ChipsOnAdm(adm) && ch < meta_.channels_per_chip;
  }
  [[nodiscard]] std::uint32_t channels_per_chip() const noexcept {
    return meta_.channels_per_chip;
  }
  [[nodiscard]] std::uint32_t layer_count() const noexcept { return meta_.layer_count; }

  // Serializes to canonical meta.json + RFC 4180 CSV (`csv.v1` or `csv.zst.v1`).
  [[nodiscard]] bool SerializeToCanonicalPayload(bool compress_zstd,
                                                 std::string& meta_json_out,
                                                 std::string& payload_out,
                                                 std::string& error_out) const;

  // Loads and validates a ChannelMap from canonical meta.json + CSV payload.
  // If `validator != nullptr`, validates `meta_json` against `channel_map_meta.schema.json`.
  [[nodiscard]] static bool LoadFromCanonicalPayload(std::string_view meta_json,
                                                     std::string_view payload,
                                                     const SchemaValidator* validator,
                                                     ChannelMap& out,
                                                     std::string& error_out);

  // Saves `meta.json` and `channel_map.csv` (or `channel_map.csv.zst`) into `dir_path`.
  [[nodiscard]] bool SaveToDirectory(const std::string& dir_path,
                                     bool compress_zstd,
                                     std::string& error_out) const;

  // Loads `meta.json` + `channel_map.csv[.zst]` from `dir_path`.
  [[nodiscard]] static bool LoadFromDirectory(const std::string& dir_path,
                                              const SchemaValidator* validator,
                                              ChannelMap& out,
                                              std::string& error_out);

 private:
  ChannelMapMeta meta_{};
  std::vector<ChannelMappingEntry> entries_{};
  std::size_t mapped_count_{0};
  std::size_t unconnected_count_{0};
  std::map<std::pair<std::int8_t, char>, std::vector<ChannelMappingEntry>> plane_index_{};
  std::unordered_map<std::uint32_t, std::vector<ChannelMappingEntry>> mux_index_{};
};

// Read-only importer for legacy site configuration directories such as `legacy/config/shentie`
// containing `system.json`, `link_mapping.csv`, and `channel_mapping/<link>.csv`.
[[nodiscard]] bool LoadChannelMapFromLegacySiteDir(const std::string& legacy_site_dir,
                                                   ChannelMap& out,
                                                   std::string& error_out);

}  // namespace muon::conditions
