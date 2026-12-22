#pragma once

#include <string>

#include "muon/pipeline/stage.hh"

namespace muon::recon {

// Fits calibrated cluster centroids, pos_local_mm, and continuous S/N-aware pos_sigma_mm
// using v3 PlanarEffectiveGeometry from ConditionsSlice.
class ClusterCentroidFitter final : public muon::pipeline::IStage {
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
  muon::edm::SlotId in_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId out_slot_{muon::edm::kInvalidSlotId};
  std::string weighting_{"log"};  // "log" | "linear" | "core_window"
  bool has_explicit_log_w0_{false};
  double log_w0_{4.5};
  int core_half_width_{2};
};

void RegisterClusterCentroidFitterStage();

}  // namespace muon::recon
