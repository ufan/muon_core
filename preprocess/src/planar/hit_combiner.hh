#pragma once

#include "muon/pipeline/stage.hh"

namespace muon::preprocess {

// Deterministically merges parallel StripHit branches into one sorted StripHit column.
class HitCombiner final : public muon::pipeline::IStage {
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
  muon::edm::SlotId slot_a_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId slot_b_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId out_slot_{muon::edm::kInvalidSlotId};
};

void RegisterHitCombinerStage();

}  // namespace muon::preprocess
