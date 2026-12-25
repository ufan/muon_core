#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "muon/component/component_registry.hh"
#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/provider.hh"

namespace muon::conditions::v3 {

struct AcceptanceViewState {
  std::int32_t chamber_id{0};
  std::string view_id{};
  double view_efficiency{1.0};
  double relative_gain_scale{1.0};
  std::uint32_t total_channels{0U};
  std::uint32_t active_channels{0U};
  // 1 byte per channel (1 = active/unmasked, 0 = masked/dead).
  std::vector<std::uint8_t> active_channel_mask{};
};

struct AcceptanceSnapshot {
  std::string model_id{};
  std::vector<AcceptanceViewState> view_states{};
  std::shared_ptr<const void> geometry_context{};

  [[nodiscard]] double EffectiveEfficiency(std::int32_t chamber_id,
                                           std::string_view view_id) const noexcept {
    for (const auto& vs : view_states) {
      if (vs.chamber_id == chamber_id && vs.view_id == view_id) {
        return vs.view_efficiency;
      }
    }
    return 0.0;
  }

  [[nodiscard]] double ActiveFraction(std::int32_t chamber_id,
                                      std::string_view view_id) const noexcept {
    for (const auto& vs : view_states) {
      if (vs.chamber_id == chamber_id && vs.view_id == view_id) {
        return (vs.total_channels > 0U)
                   ? (static_cast<double>(vs.active_channels) /
                      static_cast<double>(vs.total_channels))
                   : 0.0;
      }
    }
    return 0.0;
  }
};

struct ExposureEpochSummary {
  std::uint32_t epoch_idx{0U};
  std::int64_t valid_from_utc_ns{0};
  std::int64_t valid_to_utc_ns{0};
  double valid_live_seconds{0.0};
  double daq_deadtime_seconds{0.0};
  std::string slice_digest_sha256{};
  Transform3d T_level_from_det{};
  Transform3d T_site_from_det{};
  std::string acceptance_model{};
  AcceptanceSnapshot acceptance_state{};
};

// Open-set `Muon::Component` acceptance seam (`ComponentKind::kAcceptanceModel`).
class IAcceptanceModel {
 public:
  virtual ~IAcceptanceModel() = default;

  [[nodiscard]] virtual std::string_view ModelId() const noexcept = 0;

  [[nodiscard]] virtual bool ComputeAcceptance(const ConditionsSlice& slice,
                                               AcceptanceSnapshot& out,
                                               std::string& error_out) const = 0;

  [[nodiscard]] virtual double EvaluateRayAcceptance(
      const AcceptanceSnapshot& state,
      const std::array<double, 3>& origin_det_mm,
      const std::array<double, 3>& dir_det) const noexcept = 0;
};

class PlanarAcceptanceModel final : public IAcceptanceModel {
 public:
  [[nodiscard]] std::string_view ModelId() const noexcept override { return "planar.acceptance"; }

  [[nodiscard]] bool ComputeAcceptance(const ConditionsSlice& slice,
                                       AcceptanceSnapshot& out,
                                       std::string& error_out) const override;

  [[nodiscard]] double EvaluateRayAcceptance(
      const AcceptanceSnapshot& state,
      const std::array<double, 3>& origin_det_mm,
      const std::array<double, 3>& dir_det) const noexcept override;
};

class AcceptanceModelRegistry {
 public:
  [[nodiscard]] static AcceptanceModelRegistry& Instance();

  AcceptanceModelRegistry(const AcceptanceModelRegistry&) = delete;
  AcceptanceModelRegistry& operator=(const AcceptanceModelRegistry&) = delete;

  bool RegisterModel(std::string id,
                     std::function<std::unique_ptr<IAcceptanceModel>()> factory);
  [[nodiscard]] std::unique_ptr<IAcceptanceModel> Create(std::string_view id) const;
  [[nodiscard]] std::vector<std::string> ListIds() const;

  [[nodiscard]] muon::component::ComponentRegistry<IAcceptanceModel>& ComponentRegistry() {
    return components_;
  }

 private:
  AcceptanceModelRegistry();
  muon::component::ComponentRegistry<IAcceptanceModel> components_{
      muon::component::ComponentKind::kAcceptanceModel};
};

void RegisterBuiltinAcceptanceModels();

}  // namespace muon::conditions::v3
