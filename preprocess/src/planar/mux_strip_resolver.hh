#pragma once

#include <unordered_set>

#include "muon/conditions/v3/types.hh"
#include "muon/pipeline/stage.hh"
#include "v3_slice_lookup.hh"

namespace muon::preprocess {

// Multiplexed strip resolver backed by v3 ConditionsSlice.
class MuxStripResolver final : public muon::pipeline::IStage {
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
  muon::edm::SlotId in_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId out_slot_{muon::edm::kInvalidSlotId};
  muon::conditions::v3::CondSlotId cmap_slot_{muon::conditions::v3::kInvalidCondSlotId};
  detail::EpochChannelMapHolder cmap_cache_{};
  std::unordered_set<int> chip_filter_{};
  int max_neighbor_dist_{3};
  int mux_factor_{1};
  int mux_stride_{64};
  bool emit_ambiguous_{false};
};

void RegisterMuxStripResolverStage();

}  // namespace muon::preprocess
