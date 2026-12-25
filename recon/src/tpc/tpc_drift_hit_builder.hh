#pragma once

#include <cstdint>

#include "muon/conditions/v3/types.hh"
#include "muon/pipeline/stage.hh"

namespace muon::recon {

// Converts TPC WaveformDigi rows into 3D drift coordinates (TpcHit3D) using configurable
// electron drift velocity (v_drift_mm_per_ns), t0 offset, and pad pitch geometry.
class TpcDriftHitBuilder final : public muon::pipeline::IStage {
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
  muon::conditions::v3::CondSlotId cmap_slot_{muon::conditions::v3::kInvalidCondSlotId};
  std::int8_t layer_{3};
  double v_drift_mm_per_ns_{0.05};
  double t0_ns_{0.0};
  double z_offset_mm_{0.0};
  double pad_pitch_x_mm_{2.0};
  double pad_pitch_y_mm_{2.0};
  std::uint16_t n_pad_cols_{16U};
  std::uint16_t n_pad_rows_{16U};
  double fc_per_adc_{0.05};
  double sigma_xy_mm_{0.6};
  double sigma_z_mm_{1.2};
  double max_drift_time_ns_{20000.0};
};

void RegisterTpcDriftHitBuilderStage();

}  // namespace muon::recon
