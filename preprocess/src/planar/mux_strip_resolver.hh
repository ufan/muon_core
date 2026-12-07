#pragma once

#include <memory>
#include <unordered_set>

#include "muon/conditions/channel_map.hh"
#include "muon/conditions/detector_geometry.hh"
#include "muon/pipeline/stage.hh"

namespace muon::preprocess {

// Multiplexed strip resolver: evaluates multi-candidate strip targets per multiplexed
// electronics channel using neighbor strip adjacency and orthogonal-plane support scoring.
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
  std::shared_ptr<const muon::conditions::ChannelMap> cmap_{};
  std::shared_ptr<const muon::conditions::DetectorGeometry> geom_{};
  std::unordered_set<int> chip_filter_{};
  int max_neighbor_dist_{3};
  int mux_factor_{1};
  int mux_stride_{64};
  bool emit_ambiguous_{false};
};

void RegisterMuxStripResolverStage();

}  // namespace muon::preprocess
