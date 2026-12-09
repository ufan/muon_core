#pragma once

#include <array>
#include <memory>
#include <string>

#include "muon/conditions/detector_geometry.hh"
#include "muon/pipeline/stage.hh"

namespace muon::recon {

// Fits calibrated cluster centroids, pos_local_mm, and continuous S/N-aware pos_sigma_mm.
// Supports weighting = "log" (Awes 1992 logarithmic charge weighting w_i = max(0, w0 + ln(q_i/Q)),
// default w0 = 4.5, verified -29.9% MAD resolution improvement on real Micromegas cosmic data),
// "linear" (charge center-of-gravity), and "core_window" (|strip - seed| <= core_half_width).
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
  std::shared_ptr<const muon::conditions::DetectorGeometry> geom_{};
  std::string weighting_{"log"};  // "log" | "linear" | "core_window"
  double log_w0_{4.5};
  int core_half_width_{2};
  std::array<double, 16> layer_log_w0_{};
  std::array<double, 16> layer_sigma_scale_{};
};

void RegisterClusterCentroidFitterStage();

}  // namespace muon::recon
