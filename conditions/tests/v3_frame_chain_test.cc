#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <array>
#include <chrono>
#include <cmath>
#include <memory>
#include <string>

#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/document.hh"
#include "muon/conditions/v3/exposure.hh"
#include "muon/conditions/v3/provider.hh"
#include "muon/conditions/v3/registry.hh"

using namespace muon::conditions::v3;
using Catch::Matchers::WithinAbs;

namespace {

ConditionMeta MakeMeta() {
  ConditionMeta m{};
  m.author = "FrameTester";
  m.created_utc = "2026-12-22T08:00:00Z";
  m.detector_model = "mm-planar-3c6v-400";
  m.pedigree = "SURVEY";
  return m;
}

}  // namespace

TEST_CASE("StationFrameChainDerivation SE(3) composition matches frames.md (< 1e-12)",
          "[v3][frames][derivation]") {
  RegisterBuiltinConditionTypes();
  auto& reg = ConditionTypeRegistry::Instance();

  const auto imu_codec = reg.FindCodec(StationImuMount::kTypeId);
  const auto att_codec = reg.FindCodec(StationAttitude::kTypeId);
  const auto ext_codec = reg.FindCodec(StationExtrinsics::kTypeId);
  const auto chain_deriv = reg.FindDerivation(StationFrameChain::kDerivationId);
  REQUIRE(imu_codec != nullptr);
  REQUIRE(att_codec != nullptr);
  REQUIRE(ext_codec != nullptr);
  REQUIRE(chain_deriv != nullptr);

  // Author station.imu_mount with intrinsic Z-Y-X Euler angles [yaw=90 deg, pitch=0, roll=0]
  // and t_mm = [1000, 0, 0] (1.0 m along inclinometer +X).
  std::string err;
  ConditionDocument imu_doc;
  REQUIRE(ConditionDocument::FromJsonTreeString(
      StationImuMount::kTypeId, "station.imu_mount.v1", MakeMeta(), std::nullopt,
      R"({"parent_frame_id":"inclinometer_body","child_frame_id":"detector_local","euler_intrinsic_zyx_deg":[90.0,0.0,0.0],"t_mm":[1000.0,0.0,0.0]})",
      imu_doc, err));
  CompiledPayloadPtr imu_r2;
  REQUIRE(imu_codec->Compile(imu_doc, imu_r2, err));
  const auto* imu = static_cast<const StationImuMount*>(imu_r2.get());
  const double qnorm = std::sqrt(imu->q_xyzw[0] * imu->q_xyzw[0] + imu->q_xyzw[1] * imu->q_xyzw[1] +
                                 imu->q_xyzw[2] * imu->q_xyzw[2] + imu->q_xyzw[3] * imu->q_xyzw[3]);
  REQUIRE_THAT(qnorm, WithinAbs(1.0, 1e-14));

  // station.attitude: +90 deg rotation around +Z of local_level.
  StationAttitude att{};
  const double s45 = std::sin(3.14159265358979323846 / 4.0);
  att.q_xyzw = {{0.0, 0.0, s45, s45}};
  att.cov_rp_rad2 = {1e-6};

  // station.extrinsics with WGS84 origin
  StationExtrinsics ext{};
  ext.site_origin_id = "shentie_shaft_02";
  ext.position_source = "static_survey";
  ext.t_m = {{10.0, 20.0, -30.0}};
  ext.q_xyzw = {{0.0, 0.0, 0.0, 1.0}};
  ext.site_origin_wgs84 = Wgs84Origin{22.5431, 114.0579, 15.0};

  CompiledPayloadPtr chain_ptr;
  REQUIRE(chain_deriv->Derive({imu_r2.get(), &att, &ext}, chain_ptr, err));
  const auto* chain = static_cast<const StationFrameChain*>(chain_ptr.get());
  REQUIRE(chain != nullptr);
  CHECK(chain->has_extrinsics);
  CHECK(chain->has_enu);

  // Point p_det = [1, 0, 0] m:
  //   1) T_imu_from_det rotates +X by +90 deg -> [0, 1, 0] + [1, 0, 0] = [1, 1, 0] m
  //   2) T_level_from_imu rotates [1, 1, 0] by +90 deg -> [-1, 1, 0] m
  const std::array<double, 3> p_det{{1.0, 0.0, 0.0}};
  const auto p_lvl = chain->T_level_from_det.TransformPoint(p_det);
  CHECK_THAT(p_lvl[0], WithinAbs(-1.0, 1e-12));
  CHECK_THAT(p_lvl[1], WithinAbs(1.0, 1e-12));
  CHECK_THAT(p_lvl[2], WithinAbs(0.0, 1e-12));

  const auto p_site = chain->T_site_from_det.TransformPoint(p_det);
  CHECK_THAT(p_site[0], WithinAbs(11.0, 1e-12));
  CHECK_THAT(p_site[1], WithinAbs(20.0, 1e-12));
  CHECK_THAT(p_site[2], WithinAbs(-30.0, 1e-12));

  // SLERP shortest-arc check even when rhs quaternion has flipped sign (-q)
  StationAttitude att_b = att;
  att_b.q_xyzw = {{-att.q_xyzw[0], -att.q_xyzw[1], -att.q_xyzw[2], -att.q_xyzw[3]}};
  CompiledPayloadPtr slerp_mid;
  REQUIRE(att_codec->Interpolate(&att, &att_b, 0.5, slerp_mid, err));
  const auto* mid = static_cast<const StationAttitude*>(slerp_mid.get());
  CHECK_THAT(std::abs(mid->q_xyzw[2]), WithinAbs(s45, 1e-12));
  CHECK_THAT(std::abs(mid->q_xyzw[3]), WithinAbs(s45, 1e-12));
}

TEST_CASE("PlanarEffectiveGeometry, PlanarGasGain, and PlanarAcceptanceModel derivations",
          "[v3][gain][acceptance]") {
  RegisterBuiltinConditionTypes();
  RegisterBuiltinAcceptanceModels();
  auto& reg = ConditionTypeRegistry::Instance();

  auto geom = std::make_shared<PlanarGeometry>();
  PlanarChamberGeom c0{};
  c0.chamber_id = 0;
  c0.z_center_mm = 100.0;
  c0.views = {
      PlanarViewGeom{"X", "strip_1d", 0.0, 0.0, 4U, 1.0, -2.0},
      PlanarViewGeom{"Y", "strip_1d", 1.0, 90.0, 4U, 1.0, -2.0},
  };
  geom->chambers.push_back(c0);

  auto align = std::make_shared<PlanarAlignment>();
  align->chambers.push_back(PlanarChamberAlignment{0, 0.5, -0.25, 2.0, 0.0, 0.0, 0.01});

  auto resp = std::make_shared<PlanarChamberResponse>();
  resp->gas_gain_model = GasGainModel{25.0, 101.325, "Ar:CO2(93:7)", 0.022, 6.5};
  PlanarChamberResponseEntry cr0{};
  cr0.chamber_id = 0;
  cr0.enabled = true;
  cr0.ref_mesh_hv_v = 530.0;
  cr0.views = {PlanarViewResponse{"X", 0.95, 0.01}, PlanarViewResponse{"Y", 0.90, 0.01}};
  resp->chambers.push_back(cr0);

  const auto eff_geom_deriv = reg.FindDerivation(PlanarEffectiveGeometry::kDerivationId);
  const auto gain_deriv = reg.FindDerivation(PlanarGasGainTable::kDerivationId);
  REQUIRE(eff_geom_deriv != nullptr);
  REQUIRE(gain_deriv != nullptr);

  std::string err;
  CompiledPayloadPtr eff_geom_ptr;
  REQUIRE(eff_geom_deriv->Derive({geom.get(), align.get(), resp.get()}, eff_geom_ptr, err));
  const auto* eff_geom = static_cast<const PlanarEffectiveGeometry*>(eff_geom_ptr.get());
  REQUIRE(eff_geom->chambers.size() == 1U);
  CHECK_THAT(eff_geom->chambers[0].views[0].z_mm, WithinAbs(102.0, 1e-12));
  CHECK_THAT(eff_geom->chambers[0].views[1].z_mm, WithinAbs(103.0, 1e-12));
  CHECK_THAT(eff_geom->chambers[0].views[0].eff, WithinAbs(0.95, 1e-12));

  // Nominal gas state -> gain == 1.0
  auto gas = std::make_shared<GasOperatingState>();
  gas->box_temp_c = 25.0;
  gas->ambient_baro_kpa = 101.325;
  gas->box_gauge_kpa = 0.0;
  gas->chamber_mesh_hv_v = {530.0};
  gas->hv_state = "on";

  CompiledPayloadPtr gain_nom_ptr;
  REQUIRE(gain_deriv->Derive({gas.get(), resp.get()}, gain_nom_ptr, err));
  const auto* gain_nom = static_cast<const PlanarGasGainTable*>(gain_nom_ptr.get());
  CHECK_THAT(gain_nom->GainScaleForChamber(0), WithinAbs(1.0, 1e-12));

  // Higher HV -> higher gain
  gas->chamber_mesh_hv_v = {550.0};
  CompiledPayloadPtr gain_hi_ptr;
  REQUIRE(gain_deriv->Derive({gas.get(), resp.get()}, gain_hi_ptr, err));
  const auto* gain_hi = static_cast<const PlanarGasGainTable*>(gain_hi_ptr.get());
  CHECK(gain_hi->GainScaleForChamber(0) > 1.2);

  // Zero div-by-zero guards on pathological extreme inputs & tripped HV
  gas->box_temp_c = -273.15;
  gas->ambient_baro_kpa = 0.0;
  gas->box_gauge_kpa = -10.0;
  gas->hv_state = "tripped";
  CompiledPayloadPtr gain_trip_ptr;
  REQUIRE(gain_deriv->Derive({gas.get(), resp.get()}, gain_trip_ptr, err));
  const auto* gain_trip = static_cast<const PlanarGasGainTable*>(gain_trip_ptr.get());
  CHECK(std::isfinite(gain_trip->GainScaleForChamber(0)));
  CHECK(gain_trip->GainScaleForChamber(0) == 0.0);

  // AcceptanceModel test with channel map, pedestal dead strip, and threshold mask
  auto cmap = std::make_shared<PlanarChannelMap>();
  for (std::uint8_t ch = 0; ch < 4U; ++ch) {
    cmap->entries.push_back(PlanarChannelMapEntry{0, 0, ch, 0, true, 0, "X", ch});
    cmap->entries.push_back(PlanarChannelMapEntry{0, 1, ch, 0, true, 0, "Y", ch});
  }
  auto ped = std::make_shared<PlanarPedestal>();
  ped->entries.push_back(PlanarPedestalEntry{0, 0, 0, 500.0, 3.0, "dead"});
  auto thr = std::make_shared<PlanarTriggerThreshold>();
  thr->entries.push_back(PlanarTriggerThresholdEntry{0, 1, 3, 500.0, 100.0, true, "hot"});

  ConditionsSlice slice;
  slice.SetSlotPayload(reg.SlotForType(PlanarGeometry::kTypeId), geom);
  slice.SetSlotPayload(reg.SlotForType(PlanarChannelMap::kTypeId), cmap);
  slice.SetSlotPayload(reg.SlotForType(PlanarPedestal::kTypeId), ped);
  slice.SetSlotPayload(reg.SlotForType(PlanarTriggerThreshold::kTypeId), thr);
  slice.SetDerivedPayload(PlanarEffectiveGeometry::kDerivationId, eff_geom_ptr);
  slice.SetDerivedPayload(PlanarGasGainTable::kDerivationId, gain_hi_ptr);

  auto acc_model = AcceptanceModelRegistry::Instance().Create("planar.acceptance");
  REQUIRE(acc_model != nullptr);
  AcceptanceSnapshot snap{};
  REQUIRE(acc_model->ComputeAcceptance(slice, snap, err));
  CHECK(snap.view_states.size() == 2U);
  CHECK_THAT(snap.ActiveFraction(0, "X"), WithinAbs(0.75, 1e-12));
  CHECK_THAT(snap.ActiveFraction(0, "Y"), WithinAbs(0.75, 1e-12));
  CHECK_THAT(acc_model->EvaluateRayAcceptance(snap, {0.0, 0.0, 0.0}, {0.0, 0.0, 1.0}),
             WithinAbs(0.95 * 0.90, 1e-12));
  CHECK(acc_model->EvaluateRayAcceptance(snap, {-1.5, 0.0, 0.0}, {0.0, 0.0, 1.0}) == 0.0);
  CHECK(acc_model->EvaluateRayAcceptance(snap, {0.0, 1.5, 0.0}, {0.0, 0.0, 1.0}) == 0.0);
  CHECK(acc_model->EvaluateRayAcceptance(snap, {0.0, 0.0, 0.0}, {1.0, 0.0, 0.0}) == 0.0);
}

TEST_CASE("CS-04: Nominal commissioned_default station.extrinsics preserves live station.attitude tilt",
          "[v3][frames][cs_audit]") {
  RegisterBuiltinConditionTypes();
  auto& reg = ConditionTypeRegistry::Instance();
  const auto chain_deriv = reg.FindDerivation(StationFrameChain::kDerivationId);
  REQUIRE(chain_deriv != nullptr);

  StationImuMount imu{};
  imu.q_xyzw = {{0.0, 0.0, 0.0, 1.0}};

  // 30 deg tilt in station.attitude
  const double th_rad = 30.0 * 3.14159265358979323846 / 180.0;
  StationAttitude att{};
  att.q_xyzw = {{std::sin(0.5 * th_rad), 0.0, 0.0, std::cos(0.5 * th_rad)}};
  att.cov_rp_rad2 = {1e-6};

  // Nominal commissioned_default extrinsics placeholder (as seeded by InitStore)
  StationExtrinsics nom_ext{};
  nom_ext.position_source = "commissioned_default";
  nom_ext.t_m = {{0.0, 0.0, 0.0}};
  nom_ext.q_xyzw = {{0.0, 0.0, 0.0, 1.0}};
  nom_ext.site_origin_wgs84 = std::nullopt;

  std::string err;
  CompiledPayloadPtr chain_ptr;
  REQUIRE(chain_deriv->Derive({&imu, &att, &nom_ext}, chain_ptr, err));
  const auto* chain = static_cast<const StationFrameChain*>(chain_ptr.get());
  REQUIRE(chain != nullptr);
  REQUIRE_FALSE(chain->has_extrinsics);
  const auto p_lvl = chain->T_level_from_det.TransformPoint({{0.0, 0.0, 1.0}});
  const auto p_site = chain->T_site_from_det.TransformPoint({{0.0, 0.0, 1.0}});
  CHECK_THAT(p_site[0], WithinAbs(p_lvl[0], 1e-12));
  CHECK_THAT(p_site[1], WithinAbs(p_lvl[1], 1e-12));
  CHECK_THAT(p_site[2], WithinAbs(p_lvl[2], 1e-12));
  CHECK(std::abs(p_site[1]) > 0.4);  // tilted, NOT zeroed to identity!
}

TEST_CASE("CS-06: PlanarAcceptanceModel ray intersection checks aperture bounds and strip mask",
          "[v3][acceptance][cs_audit]") {
  RegisterBuiltinConditionTypes();
  RegisterBuiltinAcceptanceModels();
  auto& reg = ConditionTypeRegistry::Instance();

  auto geom = std::make_shared<PlanarGeometry>();
  PlanarChamberGeom c0{};
  c0.chamber_id = 0;
  c0.z_center_mm = 100.0;
  c0.apertures.readout = Box2dMm{-2.0, 2.0, -2.0, 2.0};
  c0.views = {
      PlanarViewGeom{"X", "strip_1d", 0.0, 0.0, 4U, 1.0, -2.0},
      PlanarViewGeom{"Y", "strip_1d", 0.0, 90.0, 4U, 1.0, -2.0},
  };
  geom->chambers.push_back(c0);

  auto align = std::make_shared<PlanarAlignment>();
  align->chambers.push_back(PlanarChamberAlignment{0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0});

  auto resp = std::make_shared<PlanarChamberResponse>();
  PlanarChamberResponseEntry cr0{};
  cr0.chamber_id = 0;
  cr0.enabled = true;
  cr0.ref_mesh_hv_v = 530.0;
  cr0.views = {PlanarViewResponse{"X", 0.95, 0.01}, PlanarViewResponse{"Y", 0.90, 0.01}};
  resp->chambers.push_back(std::move(cr0));

  const auto eff_geom_deriv = reg.FindDerivation(PlanarEffectiveGeometry::kDerivationId);
  CompiledPayloadPtr eff_geom_ptr;
  std::string err;
  REQUIRE(eff_geom_deriv->Derive({geom.get(), align.get(), resp.get()}, eff_geom_ptr, err));

  // Mask ONLY strip 0 in X ([-2.0, -1.0) mm).
  auto cmap = std::make_shared<PlanarChannelMap>();
  for (std::uint8_t ch = 0; ch < 4U; ++ch) {
    cmap->entries.push_back(PlanarChannelMapEntry{0, 0, ch, 0, true, 0, "X", ch});
    cmap->entries.push_back(PlanarChannelMapEntry{0, 1, ch, 0, true, 0, "Y", ch});
  }
  auto thr = std::make_shared<PlanarTriggerThreshold>();
  thr->entries.push_back(PlanarTriggerThresholdEntry{0, 0, 0, 500.0, 100.0, true, "masked_strip_0"});

  ConditionsSlice slice;
  slice.SetSlotPayload(reg.SlotForType(PlanarGeometry::kTypeId), geom);
  slice.SetSlotPayload(reg.SlotForType(PlanarChannelMap::kTypeId), cmap);
  slice.SetSlotPayload(reg.SlotForType(PlanarTriggerThreshold::kTypeId), thr);
  slice.SetDerivedPayload(PlanarEffectiveGeometry::kDerivationId, eff_geom_ptr);

  auto acc_model = AcceptanceModelRegistry::Instance().Create("planar.acceptance");
  REQUIRE(acc_model != nullptr);
  AcceptanceSnapshot snap{};
  REQUIRE(acc_model->ComputeAcceptance(slice, snap, err));

  // Ray through active strip 2 (x=+0.5, y=+0.5) returns exact view efficiency product 0.95 * 0.90.
  CHECK_THAT(acc_model->EvaluateRayAcceptance(snap, {0.5, 0.5, 0.0}, {0.0, 0.0, 1.0}),
             WithinAbs(0.95 * 0.90, 1e-12));
  // Ray through masked strip 0 (x=-1.5, y=+0.5) MUST return 0.0!
  CHECK(acc_model->EvaluateRayAcceptance(snap, {-1.5, 0.5, 0.0}, {0.0, 0.0, 1.0}) == 0.0);
  // Ray missing readout aperture (x=+5.0, y=0.0) MUST return 0.0!
  CHECK(acc_model->EvaluateRayAcceptance(snap, {5.0, 0.0, 0.0}, {0.0, 0.0, 1.0}) == 0.0);
}

TEST_CASE("P1-5: PlanarAcceptanceModel::ComputeAcceptance scales O(N) (<15 ms for 9216 channels)",
          "[v3][acceptance][perf][s4_round3]") {
  RegisterBuiltinConditionTypes();
  RegisterBuiltinAcceptanceModels();
  auto& reg = ConditionTypeRegistry::Instance();

  constexpr std::uint32_t kStrips = 768U;  // 6 chambers * 2 views * 768 = 9,216 channels
  auto geom = std::make_shared<PlanarGeometry>();
  auto cmap = std::make_shared<PlanarChannelMap>();
  auto ped = std::make_shared<PlanarPedestal>();
  auto thr = std::make_shared<PlanarTriggerThreshold>();

  std::uint8_t adm = 0U;
  for (std::int32_t ch_id = 0; ch_id < 6; ++ch_id) {
    PlanarChamberGeom c{};
    c.chamber_id = ch_id;
    c.z_center_mm = static_cast<double>(ch_id) * 100.0;
    c.apertures.readout = Box2dMm{-153.6, 153.6, -153.6, 153.6};
    c.views = {
        PlanarViewGeom{"X", "strip_1d", 0.0, 0.0, kStrips, 0.4, -153.6},
        PlanarViewGeom{"Y", "strip_1d", 1.0, 90.0, kStrips, 0.4, -153.6},
    };
    geom->chambers.push_back(std::move(c));

    for (std::uint32_t v = 0U; v < 2U; ++v) {
      const char* vname = (v == 0U) ? "X" : "Y";
      for (std::uint32_t s = 0U; s < kStrips; ++s) {
        const std::uint8_t chip = static_cast<std::uint8_t>(v * 6U + (s / 128U));
        const std::uint8_t ch = static_cast<std::uint8_t>(s % 128U);
        cmap->entries.push_back(
            PlanarChannelMapEntry{adm, chip, ch, 0, true, static_cast<std::int16_t>(ch_id), vname,
                                  static_cast<std::int16_t>(s)});
        ped->entries.push_back(PlanarPedestalEntry{adm, chip, ch, 16384.0, 3.0, "ok"});
        thr->entries.push_back(PlanarTriggerThresholdEntry{adm, chip, ch, 16384.0, 128.0, false, ""});
      }
    }
    ++adm;
  }

  ConditionsSlice slice;
  slice.SetSlotPayload(reg.SlotForType(PlanarGeometry::kTypeId), geom);
  slice.SetSlotPayload(reg.SlotForType(PlanarChannelMap::kTypeId), cmap);
  slice.SetSlotPayload(reg.SlotForType(PlanarPedestal::kTypeId), ped);
  slice.SetSlotPayload(reg.SlotForType(PlanarTriggerThreshold::kTypeId), thr);

  auto acc_model = AcceptanceModelRegistry::Instance().Create("planar.acceptance");
  REQUIRE(acc_model != nullptr);
  AcceptanceSnapshot snap{};
  std::string err;
  const auto t0 = std::chrono::steady_clock::now();
  REQUIRE(acc_model->ComputeAcceptance(slice, snap, err));
  const double ms =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  INFO("ComputeAcceptance(9216 channels) elapsed_ms=" << ms);
  REQUIRE(snap.view_states.size() == 12U);
  REQUIRE(snap.view_states[0].active_channels == kStrips);
#if defined(__has_feature)
#define MUON_FC_HAS_FEATURE(x) __has_feature(x)
#else
#define MUON_FC_HAS_FEATURE(x) 0
#endif
#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__) && \
    !MUON_FC_HAS_FEATURE(address_sanitizer) && !MUON_FC_HAS_FEATURE(thread_sanitizer)
  REQUIRE(ms < 15.0);
#elif defined(__SANITIZE_THREAD__) || MUON_FC_HAS_FEATURE(thread_sanitizer)
  REQUIRE(ms < 120.0);
#else
  REQUIRE(ms < 60.0);
#endif
#undef MUON_FC_HAS_FEATURE
}

TEST_CASE("S4 Round 5 P1-2: PlanarAcceptanceModel::EvaluateRayAcceptance applies chamber alignment dx/dy/dphi_z",
          "[v3][acceptance][alignment][s4_round5]") {
  RegisterBuiltinConditionTypes();
  const auto& reg = ConditionTypeRegistry::Instance();
  std::string err;

  const auto eff_geom_deriv = reg.FindDerivation(PlanarEffectiveGeometry::kDerivationId);
  REQUIRE(eff_geom_deriv != nullptr);
  auto derive_eff = [&](const PlanarGeometry& g, const PlanarAlignment& a) {
    CompiledPayloadPtr ptr;
    std::string derr;
    REQUIRE(eff_geom_deriv->Derive({&g, &a, nullptr}, ptr, derr));
    return ptr;
  };

  // Case 1: Translation dx=+10, dy=-5 with masked strip 0 on [-10, +10] x [-10, +10].
  {
    auto geom = std::make_shared<PlanarGeometry>();
    PlanarChamberGeom c0{};
    c0.chamber_id = 0;
    c0.z_center_mm = 0.0;
    c0.apertures.readout = Box2dMm{-10.0, 10.0, -10.0, 10.0};
    c0.views.push_back(PlanarViewGeom{"X", "strip_1d", 0.0, 0.0, 10U, 2.0, -10.0});
    geom->chambers.push_back(c0);

    auto align = std::make_shared<PlanarAlignment>();
    align->chambers.push_back(PlanarChamberAlignment{0, 10.0, -5.0, 0.0, 0.0, 0.0, 0.0});

    auto thr = std::make_shared<PlanarTriggerThreshold>();
    thr->entries.push_back(PlanarTriggerThresholdEntry{0U, 0U, 0U, 16384.0, 128.0, true, "masked"});

    auto cmap = std::make_shared<PlanarChannelMap>();
    for (std::uint8_t s = 0U; s < 10U; ++s) {
      cmap->entries.push_back(PlanarChannelMapEntry{0U, 0U, s, 0, true, 0, "X", s});
    }

    auto eff_geom = derive_eff(*geom, *align);
    REQUIRE(eff_geom != nullptr);

    ConditionsSlice slice;
    slice.SetSlotPayload(reg.SlotForType(PlanarGeometry::kTypeId), geom);
    slice.SetSlotPayload(reg.SlotForType(PlanarAlignment::kTypeId), align);
    slice.SetSlotPayload(reg.SlotForType(PlanarChannelMap::kTypeId), cmap);
    slice.SetSlotPayload(reg.SlotForType(PlanarTriggerThreshold::kTypeId), thr);
    slice.SetDerivedPayload(PlanarEffectiveGeometry::kDerivationId, eff_geom);

    auto acc_model = AcceptanceModelRegistry::Instance().Create("planar.acceptance");
    REQUIRE(acc_model != nullptr);
    AcceptanceSnapshot snap{};
    REQUIRE(acc_model->ComputeAcceptance(slice, snap, err));

    // Shifted aperture in detector coords is [0, 20] x [-15, 5]; strip 0 covers x in [0, 2).
    // Ray at x=-5, y=-5 is inside unshifted [-10, 10], outside shifted [0, 20] -> 0.0.
    CHECK(acc_model->EvaluateRayAcceptance(snap, {-5.0, -5.0, -100.0}, {0.0, 0.0, 1.0}) == 0.0);
    // Ray at x=+15, y=-5 is outside unshifted [-10, 10], inside shifted [0, 20] -> 1.0.
    CHECK(acc_model->EvaluateRayAcceptance(snap, {15.0, -5.0, -100.0}, {0.0, 0.0, 1.0}) > 0.99);
    // Ray at x=+1.0, y=-5 hits masked strip 0 of shifted chamber -> 0.0.
    CHECK(acc_model->EvaluateRayAcceptance(snap, {1.0, -5.0, -100.0}, {0.0, 0.0, 1.0}) == 0.0);
  }

  // Case 2: Rotation dphi_z = pi/2 turns [-20, 20] x [-5, 5] into [-5, 5] x [-20, 20].
  {
    constexpr double kHalfPi = 1.57079632679489661923;
    auto geom = std::make_shared<PlanarGeometry>();
    PlanarChamberGeom c0{};
    c0.chamber_id = 0;
    c0.z_center_mm = 0.0;
    c0.apertures.readout = Box2dMm{-20.0, 20.0, -5.0, 5.0};
    c0.views.push_back(PlanarViewGeom{"X", "strip_1d", 0.0, 0.0, 20U, 2.0, -20.0});
    geom->chambers.push_back(c0);

    auto align = std::make_shared<PlanarAlignment>();
    align->chambers.push_back(PlanarChamberAlignment{0, 0.0, 0.0, 0.0, 0.0, 0.0, kHalfPi});

    auto eff_geom = derive_eff(*geom, *align);
    REQUIRE(eff_geom != nullptr);

    ConditionsSlice slice;
    slice.SetSlotPayload(reg.SlotForType(PlanarGeometry::kTypeId), geom);
    slice.SetSlotPayload(reg.SlotForType(PlanarAlignment::kTypeId), align);
    slice.SetDerivedPayload(PlanarEffectiveGeometry::kDerivationId, eff_geom);

    auto acc_model = AcceptanceModelRegistry::Instance().Create("planar.acceptance");
    REQUIRE(acc_model != nullptr);
    AcceptanceSnapshot snap{};
    REQUIRE(acc_model->ComputeAcceptance(slice, snap, err));

    // Ray at (0, +15) is inside rotated [-5, 5] x [-20, 20], outside unrotated -> > 0.99.
    CHECK(acc_model->EvaluateRayAcceptance(snap, {0.0, 15.0, -100.0}, {0.0, 0.0, 1.0}) > 0.99);
    // Ray at (+15, 0) is outside rotated [-5, 5] x [-20, 20], inside unrotated -> 0.0.
    CHECK(acc_model->EvaluateRayAcceptance(snap, {15.0, 0.0, -100.0}, {0.0, 0.0, 1.0}) == 0.0);
  }
}
