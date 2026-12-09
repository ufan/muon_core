#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

#include <tbb/enumerable_thread_specific.h>

#include "muon/pipeline/stage.hh"

namespace muon::recon {

// Groups contiguous StripHits per (event_key, layer, axis) with dead/masked-strip-aware gap
// bridging (`gap_policy = "masked_only"` default), splash-plane rejection, multi-peak valley
// splitting with proportional valley-strip charge sharing, and seed gating.
class StripClusterFinder final : public muon::pipeline::IStage {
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
  struct HitIdx {
    std::uint32_t row_idx{0};
    std::uint64_t event_key{0};
    std::int8_t layer{-1};
    char axis{'-'};
    std::int16_t strip{-1};
  };

  struct ClusterScratch {
    std::vector<HitIdx> order{};
    std::vector<std::size_t> split_valley_indices{};
  };

  [[nodiscard]] bool CanBridgeGap(std::int8_t layer,
                                  char axis,
                                  std::int16_t prev_strip,
                                  std::int16_t next_strip) const noexcept;

  muon::edm::SlotId hits_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId out_slot_{muon::edm::kInvalidSlotId};
  int max_gap_{1};
  std::string gap_policy_{"masked_only"};  // "masked_only" | "always" | "never"
  bool require_seed_{true};
  float min_cluster_charge_{0.0f};
  std::size_t max_plane_hits_{64U};
  bool split_merged_clusters_{true};
  bool share_valley_strip_{true};
  double valley_ratio_{0.5};
  std::unordered_set<std::uint32_t> masked_strips_{};
  mutable tbb::enumerable_thread_specific<ClusterScratch> tls_scratch_{};
};

void RegisterStripClusterFinderStage();

}  // namespace muon::recon
