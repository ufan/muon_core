#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <unordered_map>

#include "muon/conditions/cached_iov_resolver.hh"
#include "muon/conditions/channel_map.hh"
#include "muon/conditions/conditions_store.hh"
#include "muon/conditions/detector_geometry.hh"
#include "muon/pipeline/stage.hh"

namespace muon::preprocess {

// Two-level physical charge & gas-gain normalization stage:
//   1. Electronic charge scale: PlaneGeom::fc_per_adc() = lsb * 2.048 * 0.15492e-3 fC/ADC
//      (ADAS1128 charge integrator full-scale calibration).
//   2. Per-layer relative Micromegas Townsend gas-gain stabilization anchored to explicit
//      reference operating conditions (ref_temperature_c = 25.0 C, ref_pressure_kpa = 101.325 kPa,
//      ref_mesh_hv_v = 880.0 V):
//        g_eff(l, t) = g_channel / f_l(t),   f_l(t) = G_l(T(t), P(t), V_l(t)) / G_{l,ref}
//      Dividing by f_l(t) stabilizes reconstructed charge against gas-density & mesh-HV drift.
class GasGainNormalizer final : public muon::pipeline::IStage {
 public:
  static constexpr std::size_t kMaxGainLayers = 16U;
  static constexpr std::size_t kDenseGainTotal = 8U * 8U * 128U;

  struct TownsendEnvFactors {
    float mean_factor{1.0f};
    std::array<float, kMaxGainLayers> layer_factors{};
    std::size_t layer_count{0U};

    [[nodiscard]] float ForLayer(std::int8_t layer) const noexcept {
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

  void OnConditionsReloaded(const muon::pipeline::ConditionsBundle& conds) override {
    if (conds.conditions_store && !gain_iov_resolver_.enabled()) {
      gain_iov_resolver_.SetStore(conds.conditions_store);
    } else {
      gain_iov_resolver_.Invalidate();
    }
  }

  [[nodiscard]] std::uint64_t iov_store_queries() const noexcept {
    return gain_iov_resolver_.store_queries();
  }

 private:
  [[nodiscard]] float LookupChannelGain(std::uint32_t eid) const noexcept;

  muon::edm::SlotId in_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId out_slot_{muon::edm::kInvalidSlotId};
  std::shared_ptr<const muon::conditions::ChannelMap> cmap_{};
  std::shared_ptr<const muon::conditions::DetectorGeometry> geom_{};
  float default_fc_per_adc_{0.00475914f};
  float default_gain_{1.0f};
  double ref_temperature_c_{25.0};
  double ref_pressure_kpa_{101.325};
  double ref_mesh_hv_v_{880.0};
  std::array<double, kMaxGainLayers> layer_ref_mesh_hv_v_{};
  bool apply_townsend_{true};
  bool has_static_env_override_{false};
  TownsendEnvFactors static_townsend_{};
  muon::conditions::CachedIovResolver<TownsendEnvFactors> gain_iov_resolver_{};
  std::array<float, kDenseGainTotal> dense_gains_{};
  std::array<std::uint8_t, kDenseGainTotal> dense_gain_valid_{};
  std::unordered_map<std::uint32_t, float> overflow_gains_{};
};

void RegisterGasGainNormalizerStage();

}  // namespace muon::preprocess
