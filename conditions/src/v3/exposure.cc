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

namespace {

struct ViewGeomDesc {
  std::int32_t chamber_id{0};
  std::string view_id{};
  double z_eff_mm{0.0};
  double dx_mm{0.0};
  double dy_mm{0.0};
  double dphi_z_rad{0.0};
  double cos_dphi{1.0};
  double sin_dphi{0.0};
  Box2dMm readout{};
  double cos_alpha{1.0};
  double sin_alpha{0.0};
  double offset_mm{0.0};
  double pitch_mm{1.6};
  std::uint32_t n_channels{0U};
  bool enabled{true};
};

struct PlanarAcceptanceGeomContext {
  std::vector<ViewGeomDesc> views{};
};

}  // namespace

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

  auto hw_key = [](std::uint8_t adm, std::uint8_t chip, std::uint8_t ch) noexcept -> std::uint32_t {
    return (static_cast<std::uint32_t>(adm) << 16U) |
           (static_cast<std::uint32_t>(chip) << 8U) |
           static_cast<std::uint32_t>(ch);
  };

  // Pre-index unhealthy channels from PlanarPedestal and PlanarTriggerThreshold in O(N log N)
  // preserving PlanarPedestal::Lookup / PlanarTriggerThreshold::Lookup first-match semantics.
  std::vector<std::uint32_t> unhealthy_keys;
  {
    std::vector<std::uint64_t> ped_records;
    if (ped) {
      ped_records.reserve(ped->entries.size());
      for (std::size_t i = 0U; i < ped->entries.size(); ++i) {
        const auto& pe = ped->entries[i];
        const bool bad = (pe.status == "dead" || pe.status == "open_bond" || pe.status == "masked");
        ped_records.push_back((static_cast<std::uint64_t>(hw_key(pe.adm, pe.chip, pe.ch)) << 40U) |
                              (static_cast<std::uint64_t>(i) << 1U) | (bad ? 1ULL : 0ULL));
      }
      std::sort(ped_records.begin(), ped_records.end());
      std::uint32_t prev_k = 0xFFFFFFFFU;
      for (const std::uint64_t rec : ped_records) {
        const std::uint32_t k = static_cast<std::uint32_t>(rec >> 40U);
        if (k != prev_k) {
          prev_k = k;
          if ((rec & 1ULL) != 0ULL) {
            unhealthy_keys.push_back(k);
          }
        }
      }
    }
    if (thresh) {
      std::vector<std::uint64_t> thr_records;
      thr_records.reserve(thresh->entries.size());
      for (std::size_t i = 0U; i < thresh->entries.size(); ++i) {
        const auto& te = thresh->entries[i];
        thr_records.push_back((static_cast<std::uint64_t>(hw_key(te.adm, te.chip, te.ch)) << 40U) |
                              (static_cast<std::uint64_t>(i) << 1U) | (te.masked ? 1ULL : 0ULL));
      }
      std::sort(thr_records.begin(), thr_records.end());
      std::uint32_t prev_k = 0xFFFFFFFFU;
      for (const std::uint64_t rec : thr_records) {
        const std::uint32_t k = static_cast<std::uint32_t>(rec >> 40U);
        if (k != prev_k) {
          prev_k = k;
          if ((rec & 1ULL) != 0ULL) {
            unhealthy_keys.push_back(k);
          }
        }
      }
    }
    std::sort(unhealthy_keys.begin(), unhealthy_keys.end());
    unhealthy_keys.erase(std::unique(unhealthy_keys.begin(), unhealthy_keys.end()),
                         unhealthy_keys.end());
  }

  auto is_channel_healthy = [&](std::uint32_t k) noexcept -> bool {
    return !std::binary_search(unhealthy_keys.begin(), unhealthy_keys.end(), k);
  };

  struct CmapViewRef {
    std::int32_t channel_idx{0};
    std::uint32_t key{0U};
  };
  std::map<std::pair<std::int32_t, std::string_view>, std::vector<CmapViewRef>> cmap_by_view;
  if (cmap) {
    for (const auto& e : cmap->entries) {
      if (!e.connected || e.channel_idx < 0) continue;
      cmap_by_view[{e.chamber, std::string_view(e.view)}].push_back(
          CmapViewRef{e.channel_idx, hw_key(e.adm, e.chip, e.ch)});
    }
  }

  auto gctx = std::make_shared<PlanarAcceptanceGeomContext>();

  auto populate_view = [&](std::int32_t chamber_id, bool enabled, const std::string& view_id,
                           std::uint32_t n_channels, double eff, const ViewGeomDesc& geom_desc) {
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
      gctx->views.push_back(geom_desc);
      gctx->views.back().enabled = false;
      return;
    }

    vs.view_efficiency = std::clamp(eff, 0.0, 1.0);
    if (cmap) {
      vs.active_channel_mask.assign(n_channels, 0U);
      const auto it = cmap_by_view.find({chamber_id, std::string_view(view_id)});
      if (it != cmap_by_view.end()) {
        for (const auto& cref : it->second) {
          if (static_cast<std::uint32_t>(cref.channel_idx) >= n_channels) {
            continue;
          }
          if (is_channel_healthy(cref.key)) {
            vs.active_channel_mask[static_cast<std::size_t>(cref.channel_idx)] = 1U;
          }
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
    gctx->views.push_back(geom_desc);
  };

  if (eff_geom) {
    for (const auto& ch : eff_geom->chambers) {
      const double cphi = std::cos(ch.dphi_z_rad);
      const double sphi = std::sin(ch.dphi_z_rad);
      for (const auto& v : ch.views) {
        ViewGeomDesc gd{};
        gd.chamber_id = ch.chamber_id;
        gd.view_id = v.view_id;
        gd.z_eff_mm = v.z_mm;
        gd.dx_mm = ch.dx_mm;
        gd.dy_mm = ch.dy_mm;
        gd.dphi_z_rad = ch.dphi_z_rad;
        gd.cos_dphi = cphi;
        gd.sin_dphi = sphi;
        gd.readout = ch.apertures.readout;
        gd.cos_alpha = v.cos_alpha;
        gd.sin_alpha = v.sin_alpha;
        gd.offset_mm = v.offset_mm;
        gd.pitch_mm = v.pitch_mm;
        gd.n_channels = v.n_channels;
        gd.enabled = ch.enabled;
        populate_view(ch.chamber_id, ch.enabled, v.view_id, v.n_channels, v.eff, gd);
      }
    }
  } else {
    constexpr double kDegToRad = 3.14159265358979323846 / 180.0;
    const auto align = slice.Get<PlanarAlignment>(reg.SlotForType(PlanarAlignment::kTypeId));
    for (const auto& ch : raw_geom->chambers) {
      const PlanarChamberAlignment* al = align ? align->FindChamber(ch.chamber_id) : nullptr;
      const double dx_mm = al ? al->dx_mm : 0.0;
      const double dy_mm = al ? al->dy_mm : 0.0;
      const double dz_mm = al ? al->dz_mm : 0.0;
      const double dphi_z_rad = al ? al->dphi_z_rad : 0.0;
      const double cphi = std::cos(dphi_z_rad);
      const double sphi = std::sin(dphi_z_rad);
      for (const auto& v : ch.views) {
        ViewGeomDesc gd{};
        gd.chamber_id = ch.chamber_id;
        gd.view_id = v.view_id;
        gd.z_eff_mm = ch.z_center_mm + dz_mm + v.z_offset_mm;
        gd.dx_mm = dx_mm;
        gd.dy_mm = dy_mm;
        gd.dphi_z_rad = dphi_z_rad;
        gd.cos_dphi = cphi;
        gd.sin_dphi = sphi;
        gd.readout = ch.apertures.readout;
        const double a_rad = v.angle_deg * kDegToRad + dphi_z_rad;
        gd.cos_alpha = std::cos(a_rad);
        gd.sin_alpha = std::sin(a_rad);
        gd.offset_mm = v.offset_mm;
        gd.pitch_mm = v.pitch_mm;
        gd.n_channels = v.n_channels;
        gd.enabled = true;
        populate_view(ch.chamber_id, true, v.view_id, v.n_channels, 1.0, gd);
      }
    }
  }

  out.geometry_context = std::move(gctx);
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

  const auto* gctx = static_cast<const PlanarAcceptanceGeomContext*>(state.geometry_context.get());
  if (gctx != nullptr && gctx->views.size() == state.view_states.size()) {
    double acc = 1.0;
    bool any_enabled = false;
    for (std::size_t i = 0; i < state.view_states.size(); ++i) {
      const auto& vs = state.view_states[i];
      const auto& vg = gctx->views[i];
      if (!vg.enabled) {
        continue;
      }
      any_enabled = true;
      if (vs.total_channels == 0U || vs.active_channels == 0U ||
          vs.view_efficiency <= 0.0 || vg.pitch_mm <= 0.0) {
        return 0.0;
      }
      const double t = (vg.z_eff_mm - origin_det_mm[2]) / dir_det[2];
      const double x = origin_det_mm[0] + t * dir_det[0];
      const double y = origin_det_mm[1] + t * dir_det[1];
      const double rx = x - vg.dx_mm;
      const double ry = y - vg.dy_mm;
      const double x_loc = rx * vg.cos_dphi + ry * vg.sin_dphi;
      const double y_loc = -rx * vg.sin_dphi + ry * vg.cos_dphi;
      if (vg.readout.max_x_mm > vg.readout.min_x_mm &&
          vg.readout.max_y_mm > vg.readout.min_y_mm) {
        if (!vg.readout.Contains(x_loc, y_loc)) {
          return 0.0;
        }
      }
      const double u = rx * vg.cos_alpha + ry * vg.sin_alpha;
      const double s_real = (u - vg.offset_mm) / vg.pitch_mm;
      if (s_real < -1e-9) {
        return 0.0;
      }
      std::size_t strip_idx =
          (s_real < 0.0) ? 0U : static_cast<std::size_t>(std::floor(s_real));
      if (strip_idx >= vs.total_channels) {
        if (std::abs(s_real - static_cast<double>(vs.total_channels)) < 1e-9 &&
            vs.total_channels > 0U) {
          strip_idx = vs.total_channels - 1U;
        } else {
          return 0.0;
        }
      }
      if (strip_idx >= vs.active_channel_mask.size() ||
          vs.active_channel_mask[strip_idx] == 0U) {
        return 0.0;
      }
      acc *= std::clamp(vs.view_efficiency, 0.0, 1.0);
    }
    return any_enabled ? std::clamp(acc, 0.0, 1.0) : 0.0;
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
