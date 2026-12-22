#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/types.hh"
#include "muon/pipeline/stage.hh"
#include "stages/pedestal_calib_store.hh"

namespace muon::preprocess {

// Subtracts baseline pedestals keyed by ElecID32 using v3 ConditionsSlice (PlanarPedestal +
// optional PlanarTriggerThreshold) or optional static CSV, marking masked/fallback channels.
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
  muon::conditions::v3::CondSlotId ped_slot_{muon::conditions::v3::kInvalidCondSlotId};
  muon::conditions::v3::CondSlotId thr_slot_{muon::conditions::v3::kInvalidCondSlotId};
  muon::pipeline::SignalPolarity polarity_{muon::pipeline::SignalPolarity::kNegative};
  float default_mean_{16384.0f};
  float default_sigma_{250.0f};
  bool use_static_csv_{false};
  PedestalCalibStore static_store_{};

  mutable std::mutex cache_mu_{};
  const muon::conditions::v3::PlanarPedestal* cached_ped_raw_{nullptr};
  const muon::conditions::v3::PlanarTriggerThreshold* cached_thr_raw_{nullptr};
  std::weak_ptr<const muon::conditions::v3::PlanarPedestal> cached_ped_owner_{};
  std::weak_ptr<const muon::conditions::v3::PlanarTriggerThreshold> cached_thr_owner_{};
  std::shared_ptr<const PedestalCalibStore> cached_store_{};

  double online_ema_alpha_{0.0};
  double online_ema_guard_sigma_{3.0};
  bool online_ema_baseline_only_{true};
  mutable std::mutex ema_mu_{};
  std::unordered_map<std::uint32_t, double> online_means_{};
};

void RegisterPedestalSubtractorStage();

}  // namespace muon::preprocess
