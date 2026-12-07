#pragma once

#include <cstdint>
#include <memory>
#include <unordered_map>

#include "muon/conditions/channel_map.hh"
#include "muon/conditions/conditions_store.hh"
#include "muon/conditions/detector_geometry.hh"
#include "muon/pipeline/stage.hh"

namespace muon::preprocess {

// Converts ADC signal -> fC charge, keyed by ElecID32, applying per-channel gain
// and optional Townsend (T, P, V_mesh) environmental correction from conditions_store.
class GasGainNormalizer final : public muon::pipeline::IStage {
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
  std::shared_ptr<const muon::conditions::DetectorGeometry> geom_{};
  std::shared_ptr<muon::conditions::SqliteConditionsStore> cond_store_{};
  float default_fc_per_adc_{0.00475914f};
  float default_gain_{1.0f};
  bool apply_townsend_{true};
  float static_townsend_factor_{1.0f};
  std::unordered_map<std::uint32_t, float> gains_{};
};

void RegisterGasGainNormalizerStage();

}  // namespace muon::preprocess
