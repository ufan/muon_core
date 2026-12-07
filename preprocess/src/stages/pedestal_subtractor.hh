#pragma once

#include "muon/pipeline/stage.hh"
#include "stages/pedestal_calib_store.hh"

namespace muon::preprocess {

// Subtracts baseline pedestals keyed by ElecID32 and marks masked/fallback channels.
class PedestalSubtractor final : public muon::pipeline::IStage {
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
  muon::pipeline::SignalPolarity polarity_{muon::pipeline::SignalPolarity::kNegative};
  PedestalCalibStore store_{};
};

void RegisterPedestalSubtractorStage();

}  // namespace muon::preprocess
