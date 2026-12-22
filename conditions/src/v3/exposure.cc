#include "muon/conditions/v3/exposure.hh"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/registry.hh"

namespace muon::conditions::v3 {

bool PlanarAcceptanceModel::ComputeAcceptance(const ConditionsSlice& slice,
                                              AcceptanceSnapshot& out,
                                              std::string& error_out) const {
  out = AcceptanceSnapshot{};
  out.model_id = std::string(ModelId());
  error_out.clear();

  const auto& reg = ConditionTypeRegistry::Instance();
  const auto eff_geom = slice.GetDerived<PlanarEffectiveGeometry>();
  std::shared_ptr<const PlanarGeometry> raw_geom;
  if (!eff_geom) {
    raw_geom = slice.Get<PlanarGeometry>(reg.SlotForType(PlanarGeometry::kTypeId));
    if (!raw_geom) {
      error_out = "PlanarAcceptanceModel requires planar.effective_geometry or planar.geometry";
      return false;
    }
  }

  const auto cmap = slice.Get<PlanarChannelMap>(reg.SlotForType(PlanarChannelMap::kTypeId));
  const auto ped = slice.Get<PlanarPedestal>(reg.SlotForType(PlanarPedestal::kTypeId));
  const auto thresh =
      slice.Get<PlanarTriggerThreshold>(reg.SlotForType(PlanarTriggerThreshold::kTypeId));
  const auto gain_tbl = slice.GetDerived<PlanarGasGainTable>();

  auto is_channel_healthy = [&](std::uint8_t adm, std::uint8_t chip, std::uint8_t ch) -> bool {
    if (ped) {
      if (const auto* pe = ped->Lookup(adm, chip, ch)) {
        if (pe->status == "dead" || pe->status == "open_bond" || pe->status == "masked") {
          return false;
        }
      }
    }
    if (thresh) {
      if (const auto* te = thresh->Lookup(adm, chip, ch)) {
        if (te->masked) {
          return false;
        }
      }
    }
    return true;
  };

  auto populate_view = [&](std::int32_t chamber_id, bool enabled, const std::string& view_id,
                           std::uint32_t n_channels, double eff) {
    AcceptanceViewState vs{};
    vs.chamber_id = chamber_id;
    vs.view_id = view_id;
    vs.total_channels = n_channels;
    vs.relative_gain_scale = gain_tbl ? gain_tbl->GainScaleForChamber(chamber_id) : 1.0;

    if (!enabled || (gain_tbl && vs.relative_gain_scale <= 0.0)) {
      vs.view_efficiency = 0.0;
      vs.active_channels = 0U;
      vs.active_channel_mask.assign(n_channels, 0U);
      out.view_states.push_back(std::move(vs));
      return;
    }

    vs.view_efficiency = std::clamp(eff, 0.0, 1.0);
    if (cmap) {
      vs.active_channel_mask.assign(n_channels, 0U);
      for (const auto& e : cmap->entries) {
        if (!e.connected || e.chamber != chamber_id || e.view != view_id) {
          continue;
        }
        if (e.channel_idx < 0 || static_cast<std::uint32_t>(e.channel_idx) >= n_channels) {
          continue;
        }
        if (is_channel_healthy(e.adm, e.chip, e.ch)) {
          vs.active_channel_mask[static_cast<std::size_t>(e.channel_idx)] = 1U;
        }
      }
    } else {
      vs.active_channel_mask.assign(n_channels, 1U);
    }

    std::uint32_t active = 0U;
    for (std::uint8_t m : vs.active_channel_mask) {
      if (m != 0U) ++active;
    }
    vs.active_channels = active;
    out.view_states.push_back(std::move(vs));
  };

  if (eff_geom) {
    for (const auto& ch : eff_geom->chambers) {
      for (const auto& v : ch.views) {
        populate_view(ch.chamber_id, ch.enabled, v.view_id, v.n_channels, v.eff);
      }
    }
  } else {
    for (const auto& ch : raw_geom->chambers) {
      for (const auto& v : ch.views) {
        populate_view(ch.chamber_id, true, v.view_id, v.n_channels, 1.0);
      }
    }
  }

  return true;
}

double PlanarAcceptanceModel::EvaluateRayAcceptance(
    const AcceptanceSnapshot& state,
    const std::array<double, 3>& origin_det_mm,
    const std::array<double, 3>& dir_det) const noexcept {
  if (state.view_states.empty()) {
    return 0.0;
  }
  for (double x : origin_det_mm) {
    if (!std::isfinite(x)) return 0.0;
  }
  for (double x : dir_det) {
    if (!std::isfinite(x)) return 0.0;
  }
  if (std::abs(dir_det[2]) < 1e-9) {
    return 0.0;
  }

  double acc = 1.0;
  for (const auto& vs : state.view_states) {
    if (vs.total_channels == 0U || vs.active_channels == 0U || vs.view_efficiency <= 0.0) {
      return 0.0;
    }
    const double frac =
        static_cast<double>(vs.active_channels) / static_cast<double>(vs.total_channels);
    acc *= std::clamp(vs.view_efficiency * frac, 0.0, 1.0);
  }
  return std::clamp(acc, 0.0, 1.0);
}

AcceptanceModelRegistry::AcceptanceModelRegistry() = default;

AcceptanceModelRegistry& AcceptanceModelRegistry::Instance() {
  static AcceptanceModelRegistry instance;
  return instance;
}

bool AcceptanceModelRegistry::RegisterModel(
    std::string id,
    std::function<std::unique_ptr<IAcceptanceModel>()> factory) {
  if (id.empty() || !factory) {
    return false;
  }
  muon::component::ComponentMeta meta{};
  meta.kind = muon::component::ComponentKind::kAcceptanceModel;
  meta.type_id = id;
  meta.display_name = id;
  return components_.Register(std::move(meta), std::move(factory));
}

std::unique_ptr<IAcceptanceModel> AcceptanceModelRegistry::Create(std::string_view id) const {
  return components_.Create(id);
}

std::vector<std::string> AcceptanceModelRegistry::ListIds() const {
  const auto metas = components_.ListMetadata();
  std::vector<std::string> out;
  out.reserve(metas.size());
  for (const auto& m : metas) {
    out.push_back(m.type_id);
  }
  return out;
}

void RegisterBuiltinAcceptanceModels() {
  static std::once_flag once;
  std::call_once(once, []() {
    (void)AcceptanceModelRegistry::Instance().RegisterModel(
        "planar.acceptance", []() { return std::make_unique<PlanarAcceptanceModel>(); });
  });
}

}  // namespace muon::conditions::v3
