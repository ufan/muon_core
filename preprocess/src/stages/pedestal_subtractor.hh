#pragma once

#include <cstdint>
#include <mutex>
#include <unordered_map>

#include "muon/conditions/cached_iov_resolver.hh"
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

  void OnConditionsReloaded(const muon::pipeline::ConditionsBundle& conds) override {
    if (conds.conditions_store && !ped_iov_resolver_.enabled()) {
      ped_iov_resolver_.SetStore(conds.conditions_store);
    } else {
      ped_iov_resolver_.Invalidate();
    }
  }

  [[nodiscard]] std::uint64_t iov_store_queries() const noexcept {
    return ped_iov_resolver_.store_queries();
  }

 private:
  muon::edm::SlotId in_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId out_slot_{muon::edm::kInvalidSlotId};
  muon::pipeline::SignalPolarity polarity_{muon::pipeline::SignalPolarity::kNegative};
  float default_mean_{16384.0f};
  float default_sigma_{640.0f};
  bool use_static_csv_{false};
  PedestalCalibStore store_{};
  muon::conditions::CachedIovResolver<PedestalCalibStore> ped_iov_resolver_{};
  double online_ema_alpha_{0.0};
  double online_ema_guard_sigma_{3.0};
  bool online_ema_baseline_only_{true};
  mutable std::mutex ema_mu_{};
  std::unordered_map<std::uint32_t, double> online_means_{};
};

void RegisterPedestalSubtractorStage();

}  // namespace muon::preprocess
