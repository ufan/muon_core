#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <unordered_map>

#include "muon/conditions/v3/types.hh"
#include "muon/pipeline/stage.hh"
#include "v3_slice_lookup.hh"

namespace muon::preprocess {

// Two-level physical charge & gas-gain normalization stage backed by v3 ConditionsSlice
// (`PlanarChannelMap::adc_fc_per_lsb`, `PlanarChamberResponse`, `PlanarGasGainTable`).
class GasGainNormalizer final : public muon::pipeline::IStage {
 public:
  static constexpr std::size_t kMaxGainLayers = 16U;
  static constexpr std::size_t kDenseGainTotal = 8U * 8U * 128U;
  static constexpr std::size_t kMaxDiagAdms = 8U;
  static constexpr std::size_t kMaxDiagChips = 32U;

  struct TownsendEnvFactors {
    float mean_factor{1.0f};
    std::array<float, kMaxGainLayers> layer_factors{};
    std::size_t layer_count{0U};

    [[nodiscard]] float ForLayer(std::int32_t layer) const noexcept {
      if (layer >= 0 && static_cast<std::size_t>(layer) < layer_count) {
        return layer_factors[static_cast<std::size_t>(layer)];
      }
      return mean_factor;
    }
  };

  [[nodiscard]] muon::pipeline::StageDescriptor Describe() const override;

  [[nodiscard]] bool Configure(const muon::pipeline::StageConfig& cfg,
                               const muon::pipeline::ConditionsBundle& conds,
                               const muon::edm::BatchSchema& schema,
                               std::string& error_out) override;

  [[nodiscard]] bool Process(muon::edm::BatchFrame& frame,
                             muon::pipeline::StageExecContext& ctx,
                             std::string& error_out) override;

 private:
  [[nodiscard]] float LookupChannelGain(std::uint32_t eid) const noexcept;

  muon::edm::SlotId in_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId diags_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId out_slot_{muon::edm::kInvalidSlotId};
  muon::conditions::v3::CondSlotId cmap_slot_{muon::conditions::v3::kInvalidCondSlotId};
  muon::conditions::v3::CondSlotId resp_slot_{muon::conditions::v3::kInvalidCondSlotId};
  detail::EpochChannelMapHolder cmap_cache_{};
  float default_fc_per_adc_{detail::kDefaultFcPerAdc};
  float default_gain_{1.0f};
  double ref_temperature_c_{25.0};
  double ref_pressure_kpa_{101.325};
  double ref_mesh_hv_v_{880.0};
  bool apply_townsend_{true};
  bool auto_scale_reg0_gain_{true};
  bool has_static_env_override_{false};
  double override_temp_c_{25.0};
  double override_pressure_kpa_{101.325};
  double override_mesh_hv_v_{880.0};
  bool has_override_mesh_hv_{false};
  std::array<float, kDenseGainTotal> dense_gains_{};
  std::array<std::uint8_t, kDenseGainTotal> dense_gain_valid_{};
  std::unordered_map<std::uint32_t, float> overflow_gains_{};
};

void RegisterGasGainNormalizerStage();

}  // namespace muon::preprocess
