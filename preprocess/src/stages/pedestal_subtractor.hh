#pragma once

#include <cstdint>
#include <mutex>
#include <unordered_map>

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
  double online_ema_alpha_{0.0};
  double online_ema_guard_sigma_{3.0};
  mutable std::mutex ema_mu_{};
  std::unordered_map<std::uint32_t, float> online_means_{};
};

void RegisterPedestalSubtractorStage();

}  // namespace muon::preprocess
