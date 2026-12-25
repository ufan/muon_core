#pragma once

#include <array>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string_view>
#include <unordered_set>

#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/provider.hh"
#include "muon/conditions/v3/registry.hh"
#include "muon/edm/batch_frame.hh"
#include "muon/edm/ids.hh"
#include "muon/pipeline/stage.hh"

namespace muon::recon::detail {

[[nodiscard]] inline const muon::conditions::v3::ConditionsSlice* ResolveSlicePtr(
    const muon::edm::BatchFrame& frame,
    const muon::pipeline::StageExecContext& ctx) noexcept {
  if (const auto& opaque = frame.conditions_slice_opaque()) {
    return static_cast<const muon::conditions::v3::ConditionsSlice*>(opaque.get());
  }
  if (ctx.slice != nullptr) {
    return ctx.slice;
  }
  if (ctx.conditions != nullptr && ctx.conditions->initial_slice) {
    return ctx.conditions->initial_slice.get();
  }
  return nullptr;
}

[[nodiscard]] inline std::shared_ptr<const muon::conditions::v3::PlanarEffectiveGeometry>
ResolveEffectiveGeometry(const muon::conditions::v3::ConditionsSlice* slice) {
  if (slice == nullptr) {
    return nullptr;
  }
  return slice->GetDerived<muon::conditions::v3::PlanarEffectiveGeometry>();
}

[[nodiscard]] inline bool IsChamberDisabledOrDut(
    std::int32_t chamber_id,
    const muon::conditions::v3::PlanarEffectiveGeometry* geom,
    const std::unordered_set<std::int32_t>& dut_chambers,
    const std::unordered_set<std::int32_t>& disabled_chambers,
    bool exclude_dut) noexcept {
  if (disabled_chambers.count(chamber_id) > 0U) {
    return true;
  }
  if (exclude_dut && dut_chambers.count(chamber_id) > 0U) {
    return true;
  }
  if (geom != nullptr) {
    if (const auto* ec = geom->FindChamber(chamber_id); ec != nullptr && !ec->enabled) {
      return true;
    }
  }
  return false;
}

[[nodiscard]] inline std::size_t CountTrackerChambers(
    const muon::conditions::v3::PlanarEffectiveGeometry* geom,
    const std::unordered_set<std::int32_t>& dut_chambers,
    const std::unordered_set<std::int32_t>& disabled_chambers) noexcept {
  if (geom == nullptr) {
    return 0U;
  }
  std::size_t n = 0U;
  for (const auto& c : geom->chambers) {
    if (!c.enabled) continue;
    if (dut_chambers.count(c.chamber_id) > 0U) continue;
    if (disabled_chambers.count(c.chamber_id) > 0U) continue;
    ++n;
  }
  return n;
}

[[nodiscard]] inline double MaxChamberHalfApertureMm(
    const muon::conditions::v3::PlanarEffectiveGeometry* geom) noexcept {
  if (geom == nullptr || geom->chambers.empty()) {
    return 215.0;
  }
  double max_dim = 0.0;
  for (const auto& ch : geom->chambers) {
    const auto& r = ch.apertures.readout;
    max_dim = std::max(max_dim, r.max_x_mm - r.min_x_mm);
    max_dim = std::max(max_dim, r.max_y_mm - r.min_y_mm);
  }
  return (max_dim > 0.0) ? (0.5 * max_dim + 15.0) : 215.0;
}

}  // namespace muon::recon::detail
