#pragma once

#include <memory>

#include "muon/conditions/channel_map.hh"
#include "muon/pipeline/stage.hh"

namespace muon::preprocess {

// Dual-threshold seed + adjacent-neighbor S/N filter skipping masked channels.
// Keeps neighbor_sn hits iff an adjacent physical strip (via ChannelMap) or
// adjacent electronics channel in the same event passed seed_sn.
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
  muon::edm::SlotId in_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId out_slot_{muon::edm::kInvalidSlotId};
  std::shared_ptr<const muon::conditions::ChannelMap> cmap_{};
  float seed_sn_{5.0f};
  float neighbor_sn_{3.0f};
  float min_signal_adc_{10.0f};
  int neighbor_radius_{1};
};

void RegisterZeroSuppressorStage();

}  // namespace muon::preprocess
