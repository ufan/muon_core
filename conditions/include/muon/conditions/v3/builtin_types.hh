#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "muon/conditions/v3/types.hh"

namespace muon::conditions::v3 {

// ---------------------------------------------------------------------------
// 1. Station-wide condition R2 compiled structs (4 types)
// ---------------------------------------------------------------------------

struct StationImuMount {
  static constexpr const char* kTypeId = "station.imu_mount";

  std::string parent_frame_id{"inclinometer_body"};
  std::string child_frame_id{"detector_local"};
  std::array<double, 4> q_xyzw{{0.0, 0.0, 0.0, 1.0}};
  std::array<double, 3> t_mm{{0.0, 0.0, 0.0}};
};

struct StationAttitude {
  static constexpr const char* kTypeId = "station.attitude";

  std::string parent_frame_id{"local_level"};
  std::string child_frame_id{"inclinometer_body"};
  std::array<double, 4> q_xyzw{{0.0, 0.0, 0.0, 1.0}};
  std::vector<double> cov_rp_rad2{};
  double sensor_temp_c{20.0};
  bool tilt_shifted{false};
};

struct Wgs84Origin {
  double lat_deg{0.0};
  double lon_deg{0.0};
  double height_m{0.0};
};

struct StationExtrinsics {
  static constexpr const char* kTypeId = "station.extrinsics";

  std::string parent_frame_id{"site_metric"};
  std::string child_frame_id{"detector_local"};
  std::string site_origin_id{};
  std::string position_source{};
  std::array<double, 3> t_m{{0.0, 0.0, 0.0}};
  std::array<double, 4> q_xyzw{{0.0, 0.0, 0.0, 1.0}};
  std::array<double, 36> cov_6x6{};
  std::optional<std::int64_t> ring_no{};
  std::optional<double> chainage_m{};
  std::optional<Wgs84Origin> site_origin_wgs84{};
};

struct StationContext {
  static constexpr const char* kTypeId = "station.context";

  std::string noise_level{"quiet"};
  std::string motion_state{"stationary"};
  std::string regime_label{"nominal"};
  std::string origin_tier{"commissioned_default"};
};

// ---------------------------------------------------------------------------
// 2. Gas operating state R2 compiled struct (1 type)
// ---------------------------------------------------------------------------

struct GasOperatingState {
  static constexpr const char* kTypeId = "gas.operating_state";

  double box_temp_c{20.0};
  double box_humidity_rh{30.0};
  double ambient_baro_kpa{101.325};
  double box_gauge_kpa{0.0};
  std::string gas_mode{"continuous"};
  double effective_flow_in_sccm{0.0};
  double effective_flow_out_sccm{0.0};
  std::string gas_protection_state{"normal"};
  std::vector<double> chamber_mesh_hv_v{};
  std::vector<double> chamber_mesh_current_na{};
  double drift_hv_v{0.0};
  std::string hv_state{"off"};

  [[nodiscard]] double abs_pressure_kpa() const noexcept {
    return ambient_baro_kpa + box_gauge_kpa;
  }
};

// ---------------------------------------------------------------------------
// 3. Planar Micromegas family R2 compiled structs (7 types)
// ---------------------------------------------------------------------------

struct Box2dMm {
  double min_x_mm{-1e6};
  double max_x_mm{1e6};
  double min_y_mm{-1e6};
  double max_y_mm{1e6};

  [[nodiscard]] bool Contains(double x_mm, double y_mm) const noexcept {
    return x_mm >= min_x_mm && x_mm <= max_x_mm && y_mm >= min_y_mm && y_mm <= max_y_mm;
  }

  [[nodiscard]] double InwardMarginMm(double x_mm, double y_mm) const noexcept {
    const double dx = std::min(x_mm - min_x_mm, max_x_mm - x_mm);
    const double dy = std::min(y_mm - min_y_mm, max_y_mm - y_mm);
    return std::min(dx, dy);
  }
};

struct ChamberApertures {
  Box2dMm readout{};
  Box2dMm fiducial{};
  Box2dMm calib_core{};
};

struct PlanarViewGeom {
  std::string view_id{};  // e.g. "X", "Y", "U", "V", "PAD"
  std::string kind{};     // e.g. "strip", "pad", "pixel"
  double z_offset_mm{0.0};
  double angle_deg{0.0};
  std::uint32_t n_channels{0U};
  double pitch_mm{1.6};
  double offset_mm{0.0};
};

struct PlanarChamberGeom {
  std::int32_t chamber_id{0};
  double z_center_mm{0.0};
  double drift_gap_mm{5.0};
  std::optional<double> x_over_x0{};
  ChamberApertures apertures{};
  std::vector<PlanarViewGeom> views{};

  [[nodiscard]] const PlanarViewGeom* FindView(std::string_view view_id) const noexcept {
    for (const auto& v : views) {
      if (v.view_id == view_id) {
        return &v;
      }
    }
    return nullptr;
  }
};

struct PlanarGeometry {
  static constexpr const char* kTypeId = "planar.geometry";

  std::string frame_id{"detector_local"};
  std::vector<PlanarChamberGeom> chambers{};

  [[nodiscard]] const PlanarChamberGeom* FindChamber(std::int32_t chamber_id) const noexcept {
    for (const auto& c : chambers) {
      if (c.chamber_id == chamber_id) {
        return &c;
      }
    }
    return nullptr;
  }

  [[nodiscard]] const PlanarViewGeom* FindView(std::int32_t chamber_id,
                                               std::string_view view_id) const noexcept {
    const auto* ch = FindChamber(chamber_id);
    return (ch != nullptr) ? ch->FindView(view_id) : nullptr;
  }
};

struct PlanarChannelMapEntry {
  std::uint8_t adm{0};
  std::uint8_t chip{0};
  std::uint8_t ch{0};
  std::uint8_t mux_idx{0};
  bool connected{false};
  std::int16_t chamber{-1};
  std::string view{};
  std::int32_t channel_idx{-1};
};

struct PlanarChannelMap {
  static constexpr const char* kTypeId = "planar.channel_map";

  std::uint32_t adm_count{0U};
  std::vector<std::uint32_t> chips_per_adm_list{};
  std::uint32_t channels_per_chip{128U};
  std::vector<double> adc_fc_per_lsb{};
  std::vector<PlanarChannelMapEntry> entries{};

  [[nodiscard]] std::uint32_t ChipsOnAdm(std::uint8_t adm) const noexcept {
    if (adm >= adm_count || adm >= chips_per_adm_list.size()) {
      return 0U;
    }
    return chips_per_adm_list[adm];
  }

  [[nodiscard]] const PlanarChannelMapEntry* Lookup(std::uint8_t adm,
                                                    std::uint8_t chip,
                                                    std::uint8_t ch,
                                                    std::uint8_t mux_idx = 0U) const noexcept {
    for (const auto& e : entries) {
      if (e.adm == adm && e.chip == chip && e.ch == ch && e.mux_idx == mux_idx) {
        return &e;
      }
    }
    return nullptr;
  }
};

struct PlanarTriggerLogic {
  static constexpr const char* kTypeId = "planar.trigger_logic";

  std::uint32_t trigger_chambers_min{3U};
  std::uint32_t fired_strips_min{1U};
  std::uint32_t window_ticks{16U};
  std::uint32_t deadtime_ticks{0U};
};

struct PlanarPedestalEntry {
  std::uint8_t adm{0};
  std::uint8_t chip{0};
  std::uint8_t ch{0};
  double mean_adc{0.0};
  double sigma_adc{0.0};
  std::string status{"ok"};  // e.g. "ok" | "noisy" | "dead" | "open_bond"
};

struct PlanarPedestal {
  static constexpr const char* kTypeId = "planar.pedestal";

  std::string polarity{};
  std::vector<PlanarPedestalEntry> entries{};

  [[nodiscard]] const PlanarPedestalEntry* Lookup(std::uint8_t adm,
                                                  std::uint8_t chip,
                                                  std::uint8_t ch) const noexcept {
    for (const auto& e : entries) {
      if (e.adm == adm && e.chip == chip && e.ch == ch) {
        return &e;
      }
    }
    return nullptr;
  }
};

struct PlanarTriggerThresholdEntry {
  std::uint8_t adm{0};
  std::uint8_t chip{0};
  std::uint8_t ch{0};
  double pedestal_mean_adc{0.0};
  double threshold_delta_adc{0.0};
  bool masked{false};
  std::string mask_reason{};
};

struct PlanarTriggerThreshold {
  static constexpr const char* kTypeId = "planar.trigger_threshold";

  std::vector<PlanarTriggerThresholdEntry> entries{};

  [[nodiscard]] const PlanarTriggerThresholdEntry* Lookup(std::uint8_t adm,
                                                          std::uint8_t chip,
                                                          std::uint8_t ch) const noexcept {
    for (const auto& e : entries) {
      if (e.adm == adm && e.chip == chip && e.ch == ch) {
        return &e;
      }
    }
    return nullptr;
  }
};

struct PlanarChamberAlignment {
  std::int32_t chamber_id{0};
  double dx_mm{0.0};
  double dy_mm{0.0};
  double dz_mm{0.0};
  double dtheta_x_rad{0.0};
  double dtheta_y_rad{0.0};
  double dphi_z_rad{0.0};
  std::optional<double> sigma_dx_mm{};
  std::optional<double> sigma_dy_mm{};
  std::optional<double> sigma_dz_mm{};
  std::optional<double> sigma_dtheta_x_rad{};
  std::optional<double> sigma_dtheta_y_rad{};
  std::optional<double> sigma_dphi_z_rad{};
};

struct PlanarAlignment {
  static constexpr const char* kTypeId = "planar.alignment";

  std::vector<PlanarChamberAlignment> chambers{};

  [[nodiscard]] const PlanarChamberAlignment* FindChamber(
      std::int32_t chamber_id) const noexcept {
    for (const auto& c : chambers) {
      if (c.chamber_id == chamber_id) {
        return &c;
      }
    }
    return nullptr;
  }
};

struct GasGainModel {
  double ref_temp_c{20.0};
  double ref_abs_pressure_kpa{101.325};
  std::string gas_mixture{"Ar:CO2(93:7)"};
  double townsend_a{0.0};
  double townsend_b{0.0};
};

struct PlanarViewResponse {
  std::string view_id{};
  double eff{1.0};
  double sigma_eff{0.0};
};

struct PlanarChamberResponseEntry {
  std::int32_t chamber_id{0};
  bool enabled{true};
  double ref_mesh_hv_v{880.0};
  double log_w0{4.5};
  double pos_sigma_scale{1.0};
  double drift_broadening_mm_per_slope{0.58};
  std::vector<PlanarViewResponse> views{};
};

struct PlanarChamberResponse {
  static constexpr const char* kTypeId = "planar.chamber_response";

  GasGainModel gas_gain_model{};
  std::vector<PlanarChamberResponseEntry> chambers{};

  [[nodiscard]] const PlanarChamberResponseEntry* FindChamber(
      std::int32_t chamber_id) const noexcept {
    for (const auto& c : chambers) {
      if (c.chamber_id == chamber_id) {
        return &c;
      }
    }
    return nullptr;
  }
};

// ---------------------------------------------------------------------------
// 4. Derived once-per-bracket R2 structs (3 derivations)
// ---------------------------------------------------------------------------

struct PlanarEffectiveView {
  std::string view_id{};
  std::string kind{};
  double z_mm{0.0};
  double angle_rad{0.0};
  double cos_alpha{1.0};
  double sin_alpha{0.0};
  std::uint32_t n_channels{0U};
  double pitch_mm{1.6};
  double offset_mm{0.0};
  double eff{1.0};
  double sigma_eff{0.0};

  [[nodiscard]] double StripToLocalCoordMm(double channel_coord) const noexcept {
    return offset_mm + (channel_coord + 0.5) * pitch_mm;
  }
};

struct PlanarEffectiveChamber {
  std::int32_t chamber_id{0};
  bool enabled{true};
  double z_center_mm{0.0};
  double drift_gap_mm{5.0};
  std::optional<double> x_over_x0{};
  ChamberApertures apertures{};
  double dx_mm{0.0};
  double dy_mm{0.0};
  double dz_mm{0.0};
  double dtheta_x_rad{0.0};
  double dtheta_y_rad{0.0};
  double dphi_z_rad{0.0};
  double ref_mesh_hv_v{880.0};
  double log_w0{4.5};
  double pos_sigma_scale{1.0};
  double drift_broadening_mm_per_slope{0.58};
  std::vector<PlanarEffectiveView> views{};

  [[nodiscard]] const PlanarEffectiveView* FindView(std::string_view view_id) const noexcept {
    for (const auto& v : views) {
      if (v.view_id == view_id) {
        return &v;
      }
    }
    return nullptr;
  }
};

struct PlanarEffectiveGeometry {
  static constexpr const char* kDerivationId = "planar.effective_geometry";

  std::vector<PlanarEffectiveChamber> chambers{};

  [[nodiscard]] const PlanarEffectiveChamber* FindChamber(
      std::int32_t chamber_id) const noexcept {
    for (const auto& c : chambers) {
      if (c.chamber_id == chamber_id) {
        return &c;
      }
    }
    return nullptr;
  }
};

struct PlanarGasGainTable {
  static constexpr const char* kDerivationId = "planar.gas_gain_table";

  double box_temp_c{20.0};
  double abs_pressure_kpa{101.325};
  std::vector<std::int32_t> chamber_ids{};
  std::vector<double> relative_gain_per_chamber{};

  [[nodiscard]] double GainScaleForChamber(std::int32_t chamber_id) const noexcept {
    for (std::size_t i = 0; i < chamber_ids.size() && i < relative_gain_per_chamber.size(); ++i) {
      if (chamber_ids[i] == chamber_id) {
        return relative_gain_per_chamber[i];
      }
    }
    return 1.0;
  }
};

// Header-pure POD SE(3) transform keeping Eigen3 private inside implementation TUs.
struct Transform3d {
  std::array<double, 4> q_xyzw{{0.0, 0.0, 0.0, 1.0}};
  std::array<double, 3> t_m{{0.0, 0.0, 0.0}};
  // Row-major 4x4 homogeneous matrix [R | t; 0 0 0 1].
  std::array<double, 16> matrix_4x4{{
      1.0, 0.0, 0.0, 0.0,
      0.0, 1.0, 0.0, 0.0,
      0.0, 0.0, 1.0, 0.0,
      0.0, 0.0, 0.0, 1.0,
  }};

  [[nodiscard]] std::array<double, 3> TransformPoint(
      const std::array<double, 3>& p) const noexcept {
    return {{
        matrix_4x4[0] * p[0] + matrix_4x4[1] * p[1] + matrix_4x4[2] * p[2] + matrix_4x4[3],
        matrix_4x4[4] * p[0] + matrix_4x4[5] * p[1] + matrix_4x4[6] * p[2] + matrix_4x4[7],
        matrix_4x4[8] * p[0] + matrix_4x4[9] * p[1] + matrix_4x4[10] * p[2] + matrix_4x4[11],
    }};
  }

  [[nodiscard]] std::array<double, 3> TransformDirection(
      const std::array<double, 3>& d) const noexcept {
    return {{
        matrix_4x4[0] * d[0] + matrix_4x4[1] * d[1] + matrix_4x4[2] * d[2],
        matrix_4x4[4] * d[0] + matrix_4x4[5] * d[1] + matrix_4x4[6] * d[2],
        matrix_4x4[8] * d[0] + matrix_4x4[9] * d[1] + matrix_4x4[10] * d[2],
    }};
  }
};

struct StationFrameChain {
  static constexpr const char* kDerivationId = "station.frame_chain";

  Transform3d T_imu_from_det{};
  Transform3d T_level_from_imu{};
  Transform3d T_level_from_det{};
  Transform3d T_site_from_det{};
  Transform3d T_enu_from_site{};
  bool has_extrinsics{false};
  bool has_enu{false};
};

// Registers all 12 built-in IConditionCodecs and 3 built-in IConditionDerivations idempotently.
void RegisterBuiltinConditionTypes();

}  // namespace muon::conditions::v3
