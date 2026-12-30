#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/registry.hh"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace muon::conditions::v3 {
namespace detail {
namespace {

constexpr double kPi = 3.14159265358979323846;

std::array<double, 4> NormalizeQuat(std::array<double, 4> q) noexcept {
  const double n2 = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
  if (!(n2 > 0.0) || !std::isfinite(n2)) {
    return {{0.0, 0.0, 0.0, 1.0}};
  }
  const double inv = 1.0 / std::sqrt(n2);
  return {{q[0] * inv, q[1] * inv, q[2] * inv, q[3] * inv}};
}

std::array<double, 4> QuatMul(const std::array<double, 4>& a,
                              const std::array<double, 4>& b) noexcept {
  // Hamilton product for q = [x, y, z, w].
  const double ax = a[0], ay = a[1], az = a[2], aw = a[3];
  const double bx = b[0], by = b[1], bz = b[2], bw = b[3];
  return NormalizeQuat({{
      aw * bx + ax * bw + ay * bz - az * by,
      aw * by - ax * bz + ay * bw + az * bx,
      aw * bz + ax * by - ay * bx + az * bw,
      aw * bw - ax * bx - ay * by - az * bz,
  }});
}

Transform3d MakeTransform(const std::array<double, 4>& q_in,
                          const std::array<double, 3>& t_m) noexcept {
  const auto q = NormalizeQuat(q_in);
  const double x = q[0], y = q[1], z = q[2], w = q[3];
  const double xx = x * x, yy = y * y, zz = z * z;
  const double xy = x * y, xz = x * z, yz = y * z;
  const double wx = w * x, wy = w * y, wz = w * z;

  Transform3d tf{};
  tf.q_xyzw = q;
  tf.t_m = t_m;
  tf.matrix_4x4 = {{
      1.0 - 2.0 * (yy + zz), 2.0 * (xy - wz),       2.0 * (xz + wy),       t_m[0],
      2.0 * (xy + wz),       1.0 - 2.0 * (xx + zz), 2.0 * (yz - wx),       t_m[1],
      2.0 * (xz - wy),       2.0 * (yz + wx),       1.0 - 2.0 * (xx + yy), t_m[2],
      0.0,                   0.0,                   0.0,                   1.0,
  }};
  return tf;
}

Transform3d ComposeTransforms(const Transform3d& a, const Transform3d& b) noexcept {
  const auto q = QuatMul(a.q_xyzw, b.q_xyzw);
  const auto t_rot = a.TransformDirection(b.t_m);
  const std::array<double, 3> t{{
      a.t_m[0] + t_rot[0],
      a.t_m[1] + t_rot[1],
      a.t_m[2] + t_rot[2],
  }};
  return MakeTransform(q, t);
}

class PlanarEffectiveGeometryDerivation final : public IConditionDerivation {
 public:
  std::string_view Id() const noexcept override {
    return PlanarEffectiveGeometry::kDerivationId;
  }

  std::vector<std::string_view> InputTypes() const override {
    return {
        PlanarGeometry::kTypeId,
        PlanarAlignment::kTypeId,
        PlanarChamberResponse::kTypeId,
    };
  }

  bool Derive(const std::vector<const void*>& inputs_in_order,
              CompiledPayloadPtr& out,
              std::string& error_out) const override {
    out.reset();
    error_out.clear();
    if (inputs_in_order.size() < 3U || inputs_in_order[0] == nullptr) {
      error_out = "planar.effective_geometry requires planar.geometry input";
      return false;
    }

    const auto* geom = static_cast<const PlanarGeometry*>(inputs_in_order[0]);
    const auto* align = static_cast<const PlanarAlignment*>(inputs_in_order[1]);
    const auto* resp = static_cast<const PlanarChamberResponse*>(inputs_in_order[2]);

    auto eff = std::make_shared<PlanarEffectiveGeometry>();
    eff->chambers.reserve(geom->chambers.size());

    for (const auto& ch : geom->chambers) {
      PlanarEffectiveChamber ec{};
      ec.chamber_id = ch.chamber_id;
      ec.z_center_mm = ch.z_center_mm;
      ec.drift_gap_mm = ch.drift_gap_mm;
      ec.x_over_x0 = ch.x_over_x0;
      ec.apertures = ch.apertures;

      if (align != nullptr) {
        if (const auto* al = align->FindChamber(ch.chamber_id)) {
          ec.dx_mm = al->dx_mm;
          ec.dy_mm = al->dy_mm;
          ec.dz_mm = al->dz_mm;
          ec.dtheta_x_rad = al->dtheta_x_rad;
          ec.dtheta_y_rad = al->dtheta_y_rad;
          ec.dphi_z_rad = al->dphi_z_rad;
        }
      }

      const PlanarChamberResponseEntry* cr =
          (resp != nullptr) ? resp->FindChamber(ch.chamber_id) : nullptr;
      if (cr != nullptr) {
        ec.enabled = cr->enabled;
        ec.ref_mesh_hv_v = cr->ref_mesh_hv_v;
        ec.log_w0 = cr->log_w0;
        ec.pos_sigma_scale = cr->pos_sigma_scale;
        ec.drift_broadening_mm_per_slope = cr->drift_broadening_mm_per_slope;
      }

      ec.views.reserve(ch.views.size());
      for (const auto& v : ch.views) {
        PlanarEffectiveView ev{};
        ev.view_id = v.view_id;
        ev.kind = v.kind;
        ev.z_mm = ch.z_center_mm + ec.dz_mm + v.z_offset_mm;
        ev.angle_rad = (v.angle_deg * kPi / 180.0) + ec.dphi_z_rad;
        ev.cos_alpha = std::cos(ev.angle_rad);
        ev.sin_alpha = std::sin(ev.angle_rad);
        ev.n_channels = v.n_channels;
        ev.pitch_mm = v.pitch_mm;
        ev.offset_mm = v.offset_mm;
        if (cr != nullptr) {
          for (const auto& vr : cr->views) {
            if (vr.view_id == v.view_id) {
              ev.eff = vr.eff;
              ev.sigma_eff = vr.sigma_eff;
              break;
            }
          }
        }
        ec.views.push_back(std::move(ev));
      }

      eff->chambers.push_back(std::move(ec));
    }

    out = std::move(eff);
    return true;
  }
};

class PlanarGasGainDerivation final : public IConditionDerivation {
 public:
  std::string_view Id() const noexcept override { return PlanarGasGainTable::kDerivationId; }

  std::vector<std::string_view> InputTypes() const override {
    return {
        GasOperatingState::kTypeId,
        PlanarChamberResponse::kTypeId,
    };
  }

  bool Derive(const std::vector<const void*>& inputs_in_order,
              CompiledPayloadPtr& out,
              std::string& error_out) const override {
    out.reset();
    error_out.clear();
    if (inputs_in_order.size() < 2U || inputs_in_order[0] == nullptr ||
        inputs_in_order[1] == nullptr) {
      error_out =
          "planar.gas_gain_table requires gas.operating_state and planar.chamber_response";
      return false;
    }

    const auto* gas = static_cast<const GasOperatingState*>(inputs_in_order[0]);
    const auto* resp = static_cast<const PlanarChamberResponse*>(inputs_in_order[1]);

    const double t_k = std::max(1.0, gas->box_temp_c + 273.15);
    const double t_ref_k = std::max(1.0, resp->gas_gain_model.ref_temp_c + 273.15);
    const double p_abs_kpa = std::max(1e-3, gas->abs_pressure_kpa());
    const double p_ref_kpa = std::max(1e-3, resp->gas_gain_model.ref_abs_pressure_kpa);
    const double rho_ratio = (p_abs_kpa / p_ref_kpa) * (t_ref_k / t_k);

    const double a = resp->gas_gain_model.townsend_a;
    const double b = resp->gas_gain_model.townsend_b;

    auto tbl = std::make_shared<PlanarGasGainTable>();
    tbl->box_temp_c = gas->box_temp_c;
    tbl->abs_pressure_kpa = p_abs_kpa;
    tbl->chamber_ids.reserve(resp->chambers.size());
    tbl->relative_gain_per_chamber.reserve(resp->chambers.size());

    const bool hv_disabled = (gas->hv_state == "off" || gas->hv_state == "tripped");

    for (std::size_t idx = 0U; idx < resp->chambers.size(); ++idx) {
      const auto& ch = resp->chambers[idx];
      tbl->chamber_ids.push_back(ch.chamber_id);

      if (!ch.enabled || hv_disabled) {
        tbl->relative_gain_per_chamber.push_back(0.0);
        continue;
      }

      double v_mesh = ch.ref_mesh_hv_v;
      if (idx < gas->chamber_mesh_hv_v.size()) {
        v_mesh = gas->chamber_mesh_hv_v[idx];
      } else if (!gas->chamber_mesh_hv_v.empty()) {
        v_mesh = gas->chamber_mesh_hv_v.back();
      }
      const double v_ref = ch.ref_mesh_hv_v;
      // When HV is not disabled ("off"/"tripped") and mesh HV is unpopulated (<= 0.0,
      // e.g. synthetic default gas state on standalone --conditions-package), fall back
      // to each chamber's nominal ref_mesh_hv_v so relative_gain == 1.0.
      if (!(v_mesh > 0.0) && v_ref > 0.0) {
        v_mesh = v_ref;
      }
      if (!(v_mesh > 0.0) || !(v_ref > 0.0)) {
        tbl->relative_gain_per_chamber.push_back(0.0);
        continue;
      }

      double ln_gain = 0.0;
      if (a <= 0.0 && b <= 0.0) {
        constexpr double kDefaultAlphaV = 0.022;
        constexpr double kDefaultAlphaRho = 6.5;
        ln_gain = kDefaultAlphaV * (v_mesh - v_ref) - kDefaultAlphaRho * (rho_ratio - 1.0);
      } else if (a < 1.0 && b < 50.0) {
        ln_gain = a * (v_mesh - v_ref) - b * (rho_ratio - 1.0);
      } else {
        constexpr double kKpaToTorr = 7.50061682704;
        constexpr double kMeshGapCm = 0.0128;
        const double p_torr = p_abs_kpa * kKpaToTorr * (t_ref_k / t_k);
        const double p_ref_torr = p_ref_kpa * kKpaToTorr;
        const double ad_cur =
            a * p_torr * kMeshGapCm * std::exp(-b * p_torr * kMeshGapCm / std::max(1.0, v_mesh));
        const double ad_ref = a * p_ref_torr * kMeshGapCm *
                              std::exp(-b * p_ref_torr * kMeshGapCm / std::max(1.0, v_ref));
        ln_gain = ad_cur - ad_ref;
      }
      const double clamped_ln = std::clamp(ln_gain, -2.5, 2.5);
      const double gain = std::exp(clamped_ln);
      tbl->relative_gain_per_chamber.push_back(std::isfinite(gain) ? gain : 1.0);
    }

    out = std::move(tbl);
    return true;
  }
};

class StationFrameChainDerivation final : public IConditionDerivation {
 public:
  std::string_view Id() const noexcept override { return StationFrameChain::kDerivationId; }

  std::vector<std::string_view> InputTypes() const override {
    return {
        StationImuMount::kTypeId,
        StationAttitude::kTypeId,
        StationExtrinsics::kTypeId,
    };
  }

  bool Derive(const std::vector<const void*>& inputs_in_order,
              CompiledPayloadPtr& out,
              std::string& error_out) const override {
    out.reset();
    error_out.clear();
    if (inputs_in_order.size() < 3U) {
      error_out = "station.frame_chain requires 3 input slots";
      return false;
    }

    const auto* imu = static_cast<const StationImuMount*>(inputs_in_order[0]);
    const auto* att = static_cast<const StationAttitude*>(inputs_in_order[1]);
    const auto* ext = static_cast<const StationExtrinsics*>(inputs_in_order[2]);

    if (imu == nullptr && att == nullptr && ext == nullptr) {
      error_out = "station.frame_chain requires at least one station pose input";
      return false;
    }

    auto chain = std::make_shared<StationFrameChain>();
    if (imu != nullptr) {
      const std::array<double, 3> t_m{{
          imu->t_mm[0] * 1e-3,
          imu->t_mm[1] * 1e-3,
          imu->t_mm[2] * 1e-3,
      }};
      chain->T_imu_from_det = MakeTransform(imu->q_xyzw, t_m);
    } else {
      chain->T_imu_from_det = MakeTransform({{0.0, 0.0, 0.0, 1.0}}, {{0.0, 0.0, 0.0}});
    }

    if (att != nullptr) {
      chain->T_level_from_imu = MakeTransform(att->q_xyzw, {{0.0, 0.0, 0.0}});
    } else {
      chain->T_level_from_imu = MakeTransform({{0.0, 0.0, 0.0, 1.0}}, {{0.0, 0.0, 0.0}});
    }

    chain->T_level_from_det = ComposeTransforms(chain->T_level_from_imu, chain->T_imu_from_det);

    auto is_nominal_placeholder = [](const StationExtrinsics& e) noexcept {
      if (e.position_source != "commissioned_default") return false;
      if (e.site_origin_wgs84.has_value()) return false;
      if (std::abs(e.t_m[0]) > 1e-12 || std::abs(e.t_m[1]) > 1e-12 ||
          std::abs(e.t_m[2]) > 1e-12) {
        return false;
      }
      if (std::abs(e.q_xyzw[0]) > 1e-12 || std::abs(e.q_xyzw[1]) > 1e-12 ||
          std::abs(e.q_xyzw[2]) > 1e-12 || std::abs(std::abs(e.q_xyzw[3]) - 1.0) > 1e-12) {
        return false;
      }
      return true;
    };

    if (ext != nullptr && !is_nominal_placeholder(*ext)) {
      chain->has_extrinsics = true;
      chain->T_site_from_det = MakeTransform(ext->q_xyzw, ext->t_m);
      chain->has_enu = ext->site_origin_wgs84.has_value();
      chain->T_enu_from_site = MakeTransform({{0.0, 0.0, 0.0, 1.0}}, {{0.0, 0.0, 0.0}});
    } else {
      chain->has_extrinsics = false;
      chain->has_enu = false;
      chain->T_site_from_det = chain->T_level_from_det;
      chain->T_enu_from_site = MakeTransform({{0.0, 0.0, 0.0, 1.0}}, {{0.0, 0.0, 0.0}});
    }

    out = std::move(chain);
    return true;
  }
};

}  // namespace

void RegisterBuiltinDerivations() {
  auto& reg = ConditionTypeRegistry::Instance();
  (void)reg.RegisterDerivation(std::make_shared<PlanarEffectiveGeometryDerivation>());
  (void)reg.RegisterDerivation(std::make_shared<PlanarGasGainDerivation>());
  (void)reg.RegisterDerivation(std::make_shared<StationFrameChainDerivation>());
}

}  // namespace detail
}  // namespace muon::conditions::v3
