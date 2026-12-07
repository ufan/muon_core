#pragma once

#include "muon/pipeline/stage.hh"

namespace muon::recon {

// Groups contiguous StripHits per (event_key, layer, axis) with max_gap tolerance,
// splash-plane rejection, optional multi-peak valley splitting, and seed gating.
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
  muon::edm::SlotId hits_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId out_slot_{muon::edm::kInvalidSlotId};
  int max_gap_{1};
  bool require_seed_{true};
  float min_cluster_charge_{0.0f};
  std::size_t max_plane_hits_{64U};
  bool split_merged_clusters_{true};
  double valley_ratio_{0.5};
};

void RegisterStripClusterFinderStage();

}  // namespace muon::recon
