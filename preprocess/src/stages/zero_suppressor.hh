#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <tbb/enumerable_thread_specific.h>

#include "muon/conditions/channel_map.hh"
#include "muon/pipeline/stage.hh"

namespace muon::preprocess {

// Dual-threshold seed + adjacent-neighbor S/N filter skipping masked/unconnected channels.
// Keeps neighbor_sn hits iff an adjacent physical strip (via ChannelMap) or (when no ChannelMap
// is configured) an adjacent electronics channel in the same event passed seed_sn & min_signal_adc.
class ZeroSuppressor final : public muon::pipeline::IStage {
 public:
  [[nodiscard]] muon::pipeline::StageDescriptor Describe() const override;

  [[nodiscard]] bool Configure(const muon::pipeline::StageConfig& cfg,
                               const muon::pipeline::ConditionsBundle& conds,
                               const muon::edm::BatchSchema& schema,
                               std::string& error_out) override;

  [[nodiscard]] bool Process(muon::edm::BatchFrame& frame,
                             muon::pipeline::StageExecContext& ctx,
                             std::string& error_out) override;

 private:
  struct SeedKey {
    std::uint64_t event_key{0};
    std::uint32_t id{0};
    bool operator<(const SeedKey& o) const noexcept {
      if (event_key != o.event_key) return event_key < o.event_key;
      return id < o.id;
    }
    bool operator==(const SeedKey& o) const noexcept {
      return event_key == o.event_key && id == o.id;
    }
  };

  struct ChipOccKey {
    std::uint64_t event_key{0};
    std::uint32_t chip_prefix{0};
    bool operator<(const ChipOccKey& o) const noexcept {
      if (event_key != o.event_key) return event_key < o.event_key;
      return chip_prefix < o.chip_prefix;
    }
    bool operator==(const ChipOccKey& o) const noexcept {
      return event_key == o.event_key && chip_prefix == o.chip_prefix;
    }
  };

  struct ZsScratch {
    std::vector<SeedKey> det_seeds{};
    std::vector<SeedKey> elec_seeds{};
    std::vector<std::pair<std::uint64_t, std::uint32_t>> event_seeds{};
    std::vector<std::uint64_t> event_keys{};
    std::vector<ChipOccKey> chip_keys{};
    std::vector<ChipOccKey> dense_chips{};
    std::vector<float> hist_vals{};
  };

  muon::edm::SlotId in_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId out_slot_{muon::edm::kInvalidSlotId};
  std::shared_ptr<const muon::conditions::ChannelMap> cmap_{};
  struct LayerThresholds {
    float seed_sn{5.0f};
    float neighbor_sn{3.0f};
    float min_signal_adc{10.0f};
  };
  std::vector<LayerThresholds> layer_thresholds_{};
  float seed_sn_{5.0f};
  float neighbor_sn_{3.0f};
  float min_signal_adc_{10.0f};
  int neighbor_radius_{1};
  std::size_t dense_chip_occupancy_{96U};
  bool passthrough_sparse_fallback_{true};
  double hot_strip_occupancy_limit_{0.0};
  std::size_t hot_strip_window_events_{1000U};
  std::size_t hot_strip_min_events_{100U};
  std::size_t coherent_burst_seed_threshold_{48U};
  std::unordered_set<std::uint32_t> static_masked_eids_{};
  std::unordered_set<std::uint32_t> static_masked_dids_{};
  mutable std::mutex hot_mu_{};
  std::uint64_t hot_window_events_{0};
  std::unordered_map<std::uint32_t, std::uint64_t> hot_seed_counts_{};
  std::unordered_set<std::uint32_t> quarantined_eids_{};
  mutable tbb::enumerable_thread_specific<ZsScratch> tls_scratch_{};
};

void RegisterZeroSuppressorStage();

}  // namespace muon::preprocess
