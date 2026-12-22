#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include <unistd.h>

#if __has_include("muon/conditions/channel_map.hh") && \
    __has_include("muon/conditions/detector_geometry.hh")
#define MUON_HAS_LEGACY_LOADERS 1
#include "muon/conditions/channel_map.hh"
#include "muon/conditions/detector_geometry.hh"
#else
#define MUON_HAS_LEGACY_LOADERS 0
#endif

#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/document.hh"
#include "muon/conditions/v3/inspector_editor.hh"
#include "muon/conditions/v3/provider.hh"
#include "muon/conditions/v3/registry.hh"
#include "muon/conditions/v3/store.hh"

using Catch::Approx;
using namespace muon::conditions::v3;

namespace {

constexpr double kPi = 3.14159265358979323846;

struct TempDirGuard {
  std::filesystem::path path;
  explicit TempDirGuard(std::string prefix) {
    path = std::filesystem::temp_directory_path() /
           (prefix + "_" + std::to_string(static_cast<long>(::getpid())));
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
    std::filesystem::create_directories(path, ec);
  }
  ~TempDirGuard() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

void VerifyPackageAgainstLegacyDir(const std::string& pkg_dir,
                                   const std::string& legacy_dir,
                                   const std::string& station_id,
                                   const std::filesystem::path& scratch_db) {
  RegisterBuiltinConditionTypes();

  std::vector<ConditionDocument> docs;
  std::string err;
  REQUIRE(BaselineGenerator::ExpandPlanarPackage(pkg_dir, docs, err));
  REQUIRE(docs.size() == 8U);

  REQUIRE(ConditionsEditor::InitStore(scratch_db.string(), pkg_dir, station_id, "parity-test",
                                      err));

  ConditionsBindingConfig bcfg{};
  bcfg.db_path = scratch_db.string();
  bcfg.spec.defaults.condition_set = kConditionSetLiveOnline;
  std::unique_ptr<ConditionsProvider> provider;
  REQUIRE(ConditionsProvider::Open(bcfg, provider, err));

  std::shared_ptr<const ConditionsSlice> slice;
  REQUIRE(provider->AcquireSlice(1'000'000'000LL, slice, err));

  const auto geom_v3 =
      slice->Get<PlanarGeometry>(provider->ResolveSlot(PlanarGeometry::kTypeId));
  const auto cmap_v3 =
      slice->Get<PlanarChannelMap>(provider->ResolveSlot(PlanarChannelMap::kTypeId));
  const auto ped_v3 =
      slice->Get<PlanarPedestal>(provider->ResolveSlot(PlanarPedestal::kTypeId));
  const auto thr_v3 = slice->Get<PlanarTriggerThreshold>(
      provider->ResolveSlot(PlanarTriggerThreshold::kTypeId));
  const auto align_v3 =
      slice->Get<PlanarAlignment>(provider->ResolveSlot(PlanarAlignment::kTypeId));
  const auto resp_v3 =
      slice->Get<PlanarChamberResponse>(provider->ResolveSlot(PlanarChamberResponse::kTypeId));
  const auto trig_v3 =
      slice->Get<PlanarTriggerLogic>(provider->ResolveSlot(PlanarTriggerLogic::kTypeId));
  const auto imu_v3 =
      slice->Get<StationImuMount>(provider->ResolveSlot(StationImuMount::kTypeId));

  REQUIRE(geom_v3 != nullptr);
  REQUIRE(cmap_v3 != nullptr);
  REQUIRE(ped_v3 != nullptr);
  REQUIRE(thr_v3 != nullptr);
  REQUIRE(align_v3 != nullptr);
  REQUIRE(resp_v3 != nullptr);
  REQUIRE(trig_v3 != nullptr);
  REQUIRE(imu_v3 != nullptr);

  // Alignment is nominal zero (< 1e-12)
  REQUIRE(align_v3->chambers.size() == geom_v3->chambers.size());
  for (const auto& ca : align_v3->chambers) {
    REQUIRE(std::abs(ca.dx_mm) < 1e-12);
    REQUIRE(std::abs(ca.dy_mm) < 1e-12);
    REQUIRE(std::abs(ca.dz_mm) < 1e-12);
    REQUIRE(std::abs(ca.dtheta_x_rad) < 1e-12);
    REQUIRE(std::abs(ca.dtheta_y_rad) < 1e-12);
    REQUIRE(std::abs(ca.dphi_z_rad) < 1e-12);
  }

  // Pedestal & threshold parity (< 1e-12)
  REQUIRE(ped_v3->entries.size() == cmap_v3->entries.size());
  REQUIRE(thr_v3->entries.size() == cmap_v3->entries.size());
  for (const auto& ce : cmap_v3->entries) {
    const auto* pe = ped_v3->Lookup(ce.adm, ce.chip, ce.ch);
    const auto* te = thr_v3->Lookup(ce.adm, ce.chip, ce.ch);
    REQUIRE(pe != nullptr);
    REQUIRE(te != nullptr);
    REQUIRE(std::abs(pe->mean_adc - 16384.0) < 1e-12);
    REQUIRE(std::abs(pe->sigma_adc - 250.0) < 1e-12);
    REQUIRE(std::abs(te->pedestal_mean_adc - 16384.0) < 1e-12);
    REQUIRE(std::abs(te->threshold_delta_adc - 128.0) < 1e-12);
    REQUIRE(te->masked == !ce.connected);
  }

#if MUON_HAS_LEGACY_LOADERS
  muon::conditions::DetectorGeometry leg_geom;
  REQUIRE(muon::conditions::DetectorGeometry::LoadFromLegacySiteDir(legacy_dir, leg_geom, err));
  muon::conditions::ChannelMap leg_cmap;
  REQUIRE(leg_geom.LoadChannelMapFromLegacySiteDir(legacy_dir, leg_cmap, err));

  // 1. Geometry parity (< 1e-12)
  REQUIRE(geom_v3->chambers.size() == leg_geom.layer_count());
  for (std::size_t i = 0; i < leg_geom.layer_count(); ++i) {
    const auto* lg = leg_geom.Layer(static_cast<std::int8_t>(i));
    const auto* ch = geom_v3->FindChamber(static_cast<std::int32_t>(i));
    REQUIRE(lg != nullptr);
    REQUIRE(ch != nullptr);
    REQUIRE(std::abs(ch->z_center_mm - lg->z_mm) < 1e-12);
    REQUIRE(std::abs(ch->drift_gap_mm - lg->drift_gap_mm) < 1e-12);
    REQUIRE(std::abs(ch->apertures.readout.min_x_mm - lg->readout_box_mm.min_x_mm) < 1e-12);
    REQUIRE(std::abs(ch->apertures.readout.max_x_mm - lg->readout_box_mm.max_x_mm) < 1e-12);
    REQUIRE(std::abs(ch->apertures.fiducial.min_x_mm - lg->fiducial_box_mm.min_x_mm) < 1e-12);
    REQUIRE(std::abs(ch->apertures.fiducial.max_x_mm - lg->fiducial_box_mm.max_x_mm) < 1e-12);
    REQUIRE(std::abs(ch->apertures.calib_core.min_x_mm - lg->calib_core_box_mm.min_x_mm) < 1e-12);
    REQUIRE(std::abs(ch->apertures.calib_core.max_x_mm - lg->calib_core_box_mm.max_x_mm) < 1e-12);

    const auto* vx = ch->FindView("X");
    const auto* vy = ch->FindView("Y");
    REQUIRE(vx != nullptr);
    REQUIRE(vy != nullptr);
    REQUIRE(vx->n_channels == lg->n_strips_x);
    REQUIRE(vy->n_channels == lg->n_strips_y);
    REQUIRE(std::abs(vx->pitch_mm - lg->x_plane.width_mm) < 1e-12);
    REQUIRE(std::abs(vy->pitch_mm - lg->y_plane.width_mm) < 1e-12);

    // Strip-to-local coordinate parity across edge & interior strips (incl. is_pos = 0).
    const auto eff_geom = slice->GetDerived<PlanarEffectiveGeometry>();
    REQUIRE(eff_geom != nullptr);
    const auto* eff_ch = eff_geom->FindChamber(ch->chamber_id);
    REQUIRE(eff_ch != nullptr);
    const auto* eff_vx = eff_ch->FindView("X");
    const auto* eff_vy = eff_ch->FindView("Y");
    REQUIRE(eff_vx != nullptr);
    REQUIRE(eff_vy != nullptr);

    for (double s : {0.0, 17.25, static_cast<double>(lg->n_strips_x - 1U)}) {
      const double u_x =
          (vx->offset_mm + (s + 0.5) * vx->pitch_mm) * std::cos(vx->angle_deg * kPi / 180.0);
      const double eff_u_x = eff_vx->StripToLocalCoordMm(s) * eff_vx->cos_alpha;
      const double leg_x = leg_geom.StripToLocalMm(lg->layer, 'X', s);
      REQUIRE(std::abs(u_x - leg_x) < 1e-12);
      REQUIRE(std::abs(eff_u_x - leg_x) < 1e-12);
    }
    for (double s : {0.0, 17.25, static_cast<double>(lg->n_strips_y - 1U)}) {
      const double u_y =
          (vy->offset_mm + (s + 0.5) * vy->pitch_mm) * std::sin(vy->angle_deg * kPi / 180.0);
      const double eff_u_y = eff_vy->StripToLocalCoordMm(s) * eff_vy->sin_alpha;
      const double leg_y = leg_geom.StripToLocalMm(lg->layer, 'Y', s);
      REQUIRE(std::abs(u_y - leg_y) < 1e-12);
      REQUIRE(std::abs(eff_u_y - leg_y) < 1e-12);
    }
  }

  // 2. Channel map parity (0 diffs)
  REQUIRE(cmap_v3->adm_count == leg_cmap.adm_count());
  for (std::uint32_t adm = 0U; adm < leg_cmap.adm_count(); ++adm) {
    const std::uint32_t chips_leg = leg_cmap.ChipsOnAdm(static_cast<std::uint8_t>(adm));
    const std::uint32_t chips_v3 = cmap_v3->ChipsOnAdm(static_cast<std::uint8_t>(adm));
    REQUIRE(chips_v3 == chips_leg);
    for (std::uint32_t chip = 0U; chip < chips_leg; ++chip) {
      for (std::uint32_t ch = 0U; ch < leg_cmap.channels_per_chip(); ++ch) {
        const auto* le = leg_cmap.Lookup(static_cast<std::uint8_t>(adm),
                                         static_cast<std::uint8_t>(chip),
                                         static_cast<std::uint8_t>(ch));
        const auto* ve = cmap_v3->Lookup(static_cast<std::uint8_t>(adm),
                                         static_cast<std::uint8_t>(chip),
                                         static_cast<std::uint8_t>(ch), 0U);
        REQUIRE(le != nullptr);
        REQUIRE(ve != nullptr);
        REQUIRE(ve->connected == le->connected);
        if (le->connected) {
          REQUIRE(ve->chamber == le->layer);
          REQUIRE(ve->view == std::string(1, le->axis));
          REQUIRE(ve->channel_idx == le->strip);
        } else {
          REQUIRE(ve->chamber == -1);
          REQUIRE(ve->channel_idx == -1);
        }
      }
    }
  }
#else
  (void)legacy_dir;
#endif
}

}  // namespace

TEST_CASE("Committed canonical reference packages match legacy loaders bit-for-bit",
          "[v3][legacy_convert][parity]") {
  TempDirGuard tmp("v3_legacy_parity");
  const std::filesystem::path ws(MUON_WORKSPACE_ROOT);
  const std::filesystem::path cfg_root(MUON_CORE_CONFIGS_DIR);

  struct SiteSpec {
    const char* name;
    const char* legacy_rel;
  };
  const SiteSpec sites[4] = {
      {"shentie", "legacy/config/shentie"},
      {"nankeda", "legacy/config/nankeda"},
      {"150only", "legacy/config/150test/150only"},
      {"150fullsys", "legacy/config/150test/fullsys"},
  };

  for (const auto& s : sites) {
    INFO("Checking site package: " << s.name);
    const std::string pkg_dir = (cfg_root / "conditions" / s.name).string();
    const std::string leg_dir = (ws / s.legacy_rel).string();
    VerifyPackageAgainstLegacyDir(pkg_dir, leg_dir, s.name,
                                  tmp.path / (std::string(s.name) + ".cond.db"));
  }
}

TEST_CASE("muon-legacy-convert CLI handles mixed 6/8-chip ADMs and dead-link-0",
          "[v3][legacy_convert][mixed_adm][dead_link_0]") {
  TempDirGuard tmp("v3_legacy_mixed_dl0");
  const std::filesystem::path leg_dir = tmp.path / "legacy_mixed";
  const std::filesystem::path cm_dir = leg_dir / "channel_mapping";
  const std::filesystem::path out_pkg = tmp.path / "out_pkg";
  std::filesystem::create_directories(cm_dir);

  {
    std::ofstream zfs(leg_dir / "z_position.csv");
    zfs << "-70,140\n";
  }
  {
    std::ofstream sfs(leg_dir / "system.json");
    sfs << R"({
      "category": "micromegas",
      "geometry": {
        "layer_nr": 2,
        "layer_position": [[0,0,-70],[0,0,140]],
        "layer_size": [[153.6,153.6],[409.6,409.6]],
        "layer_cells": [[384,384],[512,512]]
      }
    })";
  }
  {
    // link 0: dead link 0 (-1); link 1: 6-chip ADM (384 ch, 0.4 mm); link 2: 8-chip ADM (512 ch, 0.8 mm)
    std::ofstream lfs(leg_dir / "link_mapping.csv");
    lfs << "link,idx,layer,is_x,is_pos,lsb,width,offset\n"
        << "0,0,-1,-1,-1,-1,-1,-1\n"
        << "0,1,-1,-1,-1,-1,-1,-1\n"
        << "1,0,0,1,1,15,0.4,-76.6\n"
        << "1,1,0,0,1,15,0.4,-76.6\n"
        << "2,0,1,1,1,15,0.8,-204.4\n"
        << "2,1,1,0,0,15,0.8,-204.4\n";
  }
  {
    std::ofstream c1(cm_dir / "1.csv");
    for (int ch = 0; ch < 384; ++ch) {
      c1 << ch << "," << ch << "\n";
    }
    std::ofstream c2(cm_dir / "2.csv");
    for (int ch = 0; ch < 512; ++ch) {
      c2 << ch << "," << ch << "\n";
    }
  }

  const std::string cmd = std::string("\"") + MUON_LEGACY_CONVERT_BIN + "\" --from \"" +
                          leg_dir.string() + "\" --out \"" + out_pkg.string() +
                          "\" --package-id mixed_dl0";
  REQUIRE(std::system(cmd.c_str()) == 0);

  VerifyPackageAgainstLegacyDir(out_pkg.string(), leg_dir.string(), "mixed-dl0",
                                tmp.path / "mixed_dl0.cond.db");

  std::vector<ConditionDocument> docs;
  std::string err;
  REQUIRE(BaselineGenerator::ExpandPlanarPackage(out_pkg.string(), docs, err));
  const auto cmap_codec = ConditionTypeRegistry::Instance().FindCodec(PlanarChannelMap::kTypeId);
  REQUIRE(cmap_codec != nullptr);
  for (const auto& d : docs) {
    if (d.condition_type() == PlanarChannelMap::kTypeId) {
      CompiledPayloadPtr cp;
      REQUIRE(cmap_codec->Compile(d, cp, err));
      const auto* cmap = static_cast<const PlanarChannelMap*>(cp.get());
      REQUIRE(cmap->adm_count == 3U);
      REQUIRE(cmap->ChipsOnAdm(0U) == 6U);
      REQUIRE(cmap->ChipsOnAdm(1U) == 6U);
      REQUIRE(cmap->ChipsOnAdm(2U) == 8U);
      REQUIRE_FALSE(cmap->Lookup(0U, 0U, 0U)->connected);
      REQUIRE(cmap->Lookup(2U, 7U, 127U)->connected);
      REQUIRE(cmap->Lookup(2U, 7U, 127U)->channel_idx == 511);
    }
  }
}
