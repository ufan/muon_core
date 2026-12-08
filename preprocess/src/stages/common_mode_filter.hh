#pragma once

#include <cstddef>
#include <string>

#include "muon/pipeline/stage.hh"

namespace muon::preprocess {

// Per-(event_key, chip_group) outlier-trimmed common-mode noise subtraction.
// Defaults to mode="dense_only" (min_chip_occupancy=96) so sparse zero-suppressed
// cosmic frames are never over-subtracted.
class CommonModeFilter final : public muon::pipeline::IStage {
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
  std::string mode_{"dense_only"};
  std::size_t min_chip_occupancy_{96U};
  std::size_t min_channels_{32U};
  double outlier_sigma_{3.5};
  double coherent_cm_threshold_adc_{120.0};
  std::size_t coherent_channel_threshold_{48U};
};

void RegisterCommonModeFilterStage();

}  // namespace muon::preprocess
