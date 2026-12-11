#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <filesystem>
#include <random>
#include <string>
#include <vector>

#include "muon/calibration/auto_recalibrator.hh"
#include "muon/conditions/channel_map.hh"
#include "muon/conditions/conditions_store.hh"
#include "muon/conditions/detector_geometry.hh"
#include "muon/conditions/layer_tuning_profile.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/pipeline/stage_registry.hh"
#include "muon/recon/cosmic_track_aligner.hh"
#include "muon/recon/track_fit_math.hh"
#include "muon/recon/track_quality_scorer.hh"

using Catch::Approx;
using namespace muon::conditions;
using namespace muon::edm;
using namespace muon::recon;

TEST_CASE("Mixed detector variants (0.4x384, 0.8x512 8-chip, 1.0x384, 1.6x256, TPC)", "[variants]") {
  const std::string geom_json = R"({
    "schema_version": 1,
    "detector_model": "mixed_bench_5layer",
    "layers": [
      {"layer": 0, "variant_id": "mm_0p4_384", "subdet_kind": "planar_strip", "z_mm": -70.0,  "size_x_mm": 153.6, "size_y_mm": 153.6, "pitch_x_mm": 0.4, "pitch_y_mm": 0.4, "n_strips_x": 384, "n_strips_y": 384, "ref_mesh_hv_v": 820.0, "mpv_charge_fc": 32.0},
      {"layer": 1, "variant_id": "mm_0p8_512", "subdet_kind": "planar_strip", "z_mm": 0.0,    "size_x_mm": 409.6, "size_y_mm": 409.6, "pitch_x_mm": 0.8, "pitch_y_mm": 0.8, "n_strips_x": 512, "n_strips_y": 512, "ref_mesh_hv_v": 850.0, "mpv_charge_fc": 40.0},
      {"layer": 2, "variant_id": "mm_1p0_384", "subdet_kind": "planar_strip", "z_mm": 70.0,   "size_x_mm": 384.0, "size_y_mm": 384.0, "pitch_x_mm": 1.0, "pitch_y_mm": 1.0, "n_strips_x": 384, "n_strips_y": 384, "ref_mesh_hv_v": 860.0, "mpv_charge_fc": 42.0},
      {"layer": 3, "variant_id": "mm_1p6_256", "subdet_kind": "planar_strip", "z_mm": -174.3, "size_x_mm": 409.6, "size_y_mm": 409.6, "pitch_x_mm": 1.6, "pitch_y_mm": 1.6, "n_strips_x": 256, "n_strips_y": 256, "ref_mesh_hv_v": 880.0, "mpv_charge_fc": 45.0},
      {"layer": 4, "variant_id": "tpc_minimal","subdet_kind": "tpc_pad",      "z_mm": 210.0,  "size_x_mm": 300.0, "size_y_mm": 300.0, "pitch_x_mm": 2.0, "pitch_y_mm": 2.0, "n_strips_x": 150, "n_strips_y": 150, "drift_gap_mm": 100.0}
    ]
  })";
  DetectorGeometry geom;
  std::string err;
  REQUIRE(DetectorGeometry::LoadFromJson(geom_json, geom, err));
  REQUIRE(geom.layer_count() == 5U);
  REQUIRE(geom.layers()[0].has_zones);
  REQUIRE(geom.layers()[1].n_strips_x == 512U);
  REQUIRE(geom.layers()[3].z_mm == Approx(-174.3));
  REQUIRE(geom.layers()[4].subdet_kind == 1U);

  // 3-zone nesting: calib_core_box_mm <= fiducial_box_mm <= readout_box_mm
  for (const auto& lg : geom.layers()) {
    REQUIRE(lg.calib_core_box_mm.min_x_mm >= lg.fiducial_box_mm.min_x_mm);
    REQUIRE(lg.calib_core_box_mm.max_x_mm <= lg.fiducial_box_mm.max_x_mm);
    REQUIRE(lg.fiducial_box_mm.min_x_mm >= lg.readout_box_mm.min_x_mm);
    REQUIRE(lg.fiducial_box_mm.max_x_mm <= lg.readout_box_mm.max_x_mm);
  }

  // Hybrid planar + TPC track fitting: planar layer 0 and TPC layer 0 must not collide.
  std::vector<SpacePoint> hybrid_pts(3);
  hybrid_pts[0].layer = 0;
  hybrid_pts[0].subdet_kind = static_cast<std::uint8_t>(SubdetKind::kPlanarStrip);
  hybrid_pts[0].x_mm = 10.0;
  hybrid_pts[0].y_mm = 20.0;
  hybrid_pts[0].z_mm = 0.0;
  hybrid_pts[0].cov_xx = 0.25f;
  hybrid_pts[0].cov_yy = 0.25f;

  hybrid_pts[1].layer = 1;
  hybrid_pts[1].subdet_kind = static_cast<std::uint8_t>(SubdetKind::kPlanarStrip);
  hybrid_pts[1].x_mm = 25.0;
  hybrid_pts[1].y_mm = 10.0;
  hybrid_pts[1].z_mm = 150.0;
  hybrid_pts[1].cov_xx = 0.25f;
  hybrid_pts[1].cov_yy = 0.25f;

  hybrid_pts[2].layer = 0;
  hybrid_pts[2].subdet_kind = static_cast<std::uint8_t>(SubdetKind::kTpcPad);
  hybrid_pts[2].x_mm = 40.0;
  hybrid_pts[2].y_mm = 0.0;
  hybrid_pts[2].z_mm = 300.0;
  hybrid_pts[2].cov_xx = 0.25f;
  hybrid_pts[2].cov_yy = 0.25f;

  const std::vector<const SpacePoint*> ptrs = {&hybrid_pts[0], &hybrid_pts[1], &hybrid_pts[2]};
  TrackFitOptions fopts{};
  fopts.min_layers_x = 3U;
  fopts.min_layers_y = 3U;
  fopts.max_rmse_mm = 5.0;
  Track tr{};
  REQUIRE(FitCoupled3dTrackFromPoints(ptrs, fopts, tr));
  REQUIRE(tr.n_layers_x == 3U);
  REQUIRE(tr.n_layers_y == 3U);
}

TEST_CASE("Mixed 6-chip and 8-chip ADM ChannelMap IsPhysicalChannel", "[variants][channel_map]") {
  ChannelMapMeta meta{};
  meta.detector_model = "mixed_6_8_adm";
  meta.adm_count = 3U;
  meta.chips_per_adm = 8U;
  meta.chips_per_adm_list = {6U, 8U, 6U};
  meta.channels_per_chip = 128U;
  ChannelMap cmap;
  std::string err;
  std::vector<ChannelMappingEntry> entries;
  for (std::uint8_t adm = 0U; adm < 3U; ++adm) {
    for (std::uint8_t chip = 0U; chip < 8U; ++chip) {
      for (std::uint8_t ch = 0U; ch < 128U; ++ch) {
        ChannelMappingEntry e{};
        e.adm = adm;
        e.chip = chip;
        e.ch = ch;
        if (adm == 1U && chip == 7U && ch == 10U) {
          e.connected = true;
          e.layer = 0;
          e.axis = 'X';
          e.strip = 500;
        } else {
          e.connected = false;
          e.layer = -1;
          e.axis = '-';
          e.strip = -1;
        }
        entries.push_back(e);
      }
    }
  }
  REQUIRE(ChannelMap::Build(meta, std::move(entries), cmap, err));
  REQUIRE(cmap.ChipsOnAdm(0U) == 6U);
  REQUIRE(cmap.ChipsOnAdm(1U) == 8U);
  REQUIRE(cmap.ChipsOnAdm(2U) == 6U);
  REQUIRE(cmap.IsPhysicalChannel(0U, 5U, 127U));
  REQUIRE_FALSE(cmap.IsPhysicalChannel(0U, 6U, 0U));
  REQUIRE(cmap.IsPhysicalChannel(1U, 7U, 127U));
  REQUIRE_FALSE(cmap.IsPhysicalChannel(1U, 8U, 0U));
}

TEST_CASE("CosmicTrackAligner pins physical Z-extremum on non-monotonic Z stack", "[aligner][variants]") {
  const std::string geom_json = R"({
    "schema_version": 1,
    "detector_model": "non_monotonic_z_150",
    "layers": [
      {"layer": 0, "variant_id": "mm_0p4_384", "z_mm": -70.0,  "size_x_mm": 153.6, "size_y_mm": 153.6, "pitch_x_mm": 0.4, "pitch_y_mm": 0.4, "n_strips_x": 384, "n_strips_y": 384},
      {"layer": 1, "variant_id": "mm_0p4_384", "z_mm": 0.0,    "size_x_mm": 153.6, "size_y_mm": 153.6, "pitch_x_mm": 0.4, "pitch_y_mm": 0.4, "n_strips_x": 384, "n_strips_y": 384},
      {"layer": 2, "variant_id": "mm_0p4_384", "z_mm": 70.0,   "size_x_mm": 153.6, "size_y_mm": 153.6, "pitch_x_mm": 0.4, "pitch_y_mm": 0.4, "n_strips_x": 384, "n_strips_y": 384},
      {"layer": 3, "variant_id": "mm_1p6_256", "z_mm": -174.3, "size_x_mm": 409.6, "size_y_mm": 409.6, "pitch_x_mm": 1.6, "pitch_y_mm": 1.6, "n_strips_x": 256, "n_strips_y": 256}
    ]
  })";
  DetectorGeometry geom;
  std::string err;
  REQUIRE(DetectorGeometry::LoadFromJson(geom_json, geom, err));

  // True shift on interior layer 1: dx = +1.2 mm, dy = -0.8 mm; physical Z-extrema are L2 (+70) and L3 (-174.3).
  std::vector<AlignmentTrackSample> samples;
  std::mt19937_64 rng(77ULL);
  std::uniform_real_distribution<double> u_pos(-30.0, 30.0);
  std::uniform_real_distribution<double> u_slope(-0.15, 0.15);
  std::normal_distribution<double> noise(0.0, 0.15);

  for (int i = 0; i < 400; ++i) {
    const double x0 = u_pos(rng);
    const double y0 = u_pos(rng);
    const double kx = u_slope(rng);
    const double ky = u_slope(rng);
    AlignmentTrackSample s{};
    for (std::size_t l = 0U; l < 4U; ++l) {
      const double z = geom.layers()[l].z_mm;
      double mx = x0 + kx * z + noise(rng);
      double my = y0 + ky * z + noise(rng);
      if (l == 1U) {
        mx += 1.2;
        my -= 0.8;
      }
      s.layers.push_back(static_cast<std::int32_t>(l));
      s.x_mm.push_back(mx);
      s.y_mm.push_back(my);
      s.z_mm.push_back(z);
      s.sigma_x_mm.push_back(0.2);
      s.sigma_y_mm.push_back(0.2);
    }
    samples.push_back(std::move(s));
  }

  CosmicAlignmentOptions opts{};
  opts.layer_count = 4U;
  opts.max_iterations = 8U;
  opts.geometry = &geom;
  const auto res = SolveCosmicLayerAlignment(samples, opts);
  REQUIRE(res.ok);
  REQUIRE(res.payload.layers.size() == 4U);
  // Physical Z-extrema L2 (+70) and L3 (-174.3) remain pinned at ~0.
  REQUIRE(std::fabs(res.payload.layers[2].dx_mm) < 1e-6);
  REQUIRE(std::fabs(res.payload.layers[3].dx_mm) < 1e-6);
  // Interior layer 1 shift is recovered cleanly.
  REQUIRE(res.payload.layers[1].dx_mm == Approx(-1.2).margin(0.15));
  REQUIRE(res.payload.layers[1].dy_mm == Approx(0.8).margin(0.15));
}

TEST_CASE("Two-Tier Track Quality Scorers: Tier-1 analytic_baseline + Tier-2 MVA plugin", "[scorer][mva]") {
  auto t1 = TrackQualityScorerRegistry::Instance().Create("analytic_baseline");
  REQUIRE(t1 != nullptr);
  REQUIRE(t1->Tier() == "baseline");

  // Load Tier-2 MVA plugin dynamically and verify gbdt_phys, mlp_phys, svd_qda.
  std::string err;
  REQUIRE(muon::pipeline::StageRegistry::Instance().LoadPlugin(MUON_MVA_RECON_PLUGIN_PATH, err));
  auto gbdt = TrackQualityScorerRegistry::Instance().Create("gbdt_phys");
  auto mlp = TrackQualityScorerRegistry::Instance().Create("mlp_phys");
  auto qda = TrackQualityScorerRegistry::Instance().Create("svd_qda");
  REQUIRE(gbdt != nullptr);
  REQUIRE(mlp != nullptr);
  REQUIRE(qda != nullptr);
  REQUIRE(gbdt->Tier() == "advanced_mva");

  TrackQualityFeatures clean{};
  clean.is_full_plane = true;
  clean.has_planar_charge_info = true;
  clean.chi2 = 1.8;
  clean.ndf = 2U;
  clean.q1_mpv_norm = 1.2;
  clean.sn1 = 18.0;
  clean.qa_min_mpv_norm = 1.0;
  clean.qa_sum_min_mpv_norm = 2.2;
  clean.max_asym = 0.10;
  clean.min_inward_margin_mm = 60.0;
  clean.mva_features = {0.1f, 2.9f, 0.2f, 0.0f, 0.0f, 0.0f, 0.1f, 0.1f, 0.6f, 0.0f};

  TrackQualityFeatures fake{};
  fake.is_full_plane = false;
  fake.has_planar_charge_info = true;
  fake.has_1d_rescue = true;
  fake.chi2 = 4.2;
  fake.ndf = 1U;
  fake.q1_mpv_norm = 0.15;
  fake.sn1 = 3.2;
  fake.plane_mult_1d = 5U;
  fake.qa_min_mpv_norm = 0.10;
  fake.qa_sum_min_mpv_norm = 0.25;
  fake.max_asym = 0.85;
  fake.min_inward_margin_mm = 40.0;
  fake.mva_features = {-2.0f, 1.1f, -1.5f, 1.6f, -2.3f, -1.5f, 0.85f, -1.2f, 1.4f, 0.0f};

  REQUIRE(t1->Evaluate(clean, t1->DefaultThreshold()).accepted);
  REQUIRE_FALSE(t1->Evaluate(fake, t1->DefaultThreshold()).accepted);
  REQUIRE(gbdt->Evaluate(clean, gbdt->DefaultThreshold()).score >
          gbdt->Evaluate(fake, gbdt->DefaultThreshold()).score);
  REQUIRE(mlp->Evaluate(clean, mlp->DefaultThreshold()).score >
          mlp->Evaluate(fake, mlp->DefaultThreshold()).score);
}

TEST_CASE("LayerTuningProfile JSON + IOV publish + ApplyLayerTuningToGeometry", "[tuning]") {
  LayerTuningProfilePayload prof{};
  prof.profile_id = "test_mixed_tuning";
  prof.scorer_mode = "gbdt_phys";
  LayerTuningEntry e0{};
  e0.layer = 0;
  e0.variant_id = "mm_0p4_384";
  e0.seed_sn = 4.5;
  e0.neighbor_sn = 2.5;
  e0.pos_sigma_scale = 1.08;
  e0.mpv_charge_fc = 34.0;
  e0.ref_mesh_hv_v = 830.0;
  prof.layers.push_back(e0);

  std::string json;
  std::string err;
  REQUIRE(SerializeLayerTuningProfileJson(prof, json, err));
  LayerTuningProfilePayload parsed{};
  REQUIRE(ParseLayerTuningProfileJson(json, parsed, err));
  REQUIRE(parsed.profile_id == "test_mixed_tuning");
  REQUIRE(parsed.scorer_mode == "gbdt_phys");
  REQUIRE(parsed.layers.size() == 1U);
  REQUIRE(parsed.layers[0].pos_sigma_scale == Approx(1.08));

  const auto tmp_dir = std::filesystem::temp_directory_path() / "muon_tuning_iov_test";
  std::filesystem::remove_all(tmp_dir);
  SqliteConditionsStore store;
  REQUIRE(store.Open((tmp_dir / "conditions.db").string(), err));
  std::int64_t iov_id = 0;
  std::uint64_t epoch_id = 0;
  std::string sha;
  REQUIRE(PublishLayerTuningProfileIov(store, prof, 1000, sha, iov_id, epoch_id, err));
  REQUIRE(iov_id > 0);
  REQUIRE(epoch_id >= 1U);
  std::filesystem::remove_all(tmp_dir);
}

TEST_CASE("Reference-telescope + DUT 4-DOF pose alignment (pins trackers, solves DUT dx/dy/dz/dphi)",
          "[dut][align]") {
  const std::string fullsys_json = R"json({
    "schema_version": 1,
    "detector_model": "mixed",
    "layers": [
      {"layer": 0, "role": "tracker", "variant_id": "0.4x384", "z_mm": -70.0, "n_strips_x": 384, "n_strips_y": 384, "pitch_x_mm": 0.4, "pitch_y_mm": 0.4},
      {"layer": 1, "role": "tracker", "variant_id": "0.4x384", "z_mm":   0.0, "n_strips_x": 384, "n_strips_y": 384, "pitch_x_mm": 0.4, "pitch_y_mm": 0.4},
      {"layer": 2, "role": "tracker", "variant_id": "0.4x384", "z_mm":  70.0, "n_strips_x": 384, "n_strips_y": 384, "pitch_x_mm": 0.4, "pitch_y_mm": 0.4},
      {"layer": 3, "role": "dut",     "variant_id": "1.6x256", "z_mm": -174.3, "n_strips_x": 256, "n_strips_y": 256, "pitch_x_mm": 1.6, "pitch_y_mm": 1.6}
    ]
  })json";
  DetectorGeometry geom;
  std::string err;
  REQUIRE(DetectorGeometry::LoadFromJson(fullsys_json, geom, err));
  REQUIRE(geom.HasDutLayers());
  REQUIRE(geom.IsDutLayer(3));
  REQUIRE(geom.TrackerLayerCount() == 3U);

  Box2dMm illum{};
  REQUIRE(geom.ComputeTrackerIlluminatedBox(3, illum));
  REQUIRE(illum.min_x_mm >= geom.Layer(3)->fiducial_box_mm.min_x_mm);
  REQUIRE(illum.max_x_mm <= geom.Layer(3)->fiducial_box_mm.max_x_mm);

  // Inject known DUT pose shift: dx=+3.2 mm, dy=-4.1 mm, dz=+14.0 mm, dphi=+0.009 rad.
  const double true_dx = 3.2;
  const double true_dy = -4.1;
  const double true_dz = 14.0;
  const double true_dphi = 0.009;
  const double c = std::cos(-true_dphi);
  const double s = std::sin(-true_dphi);

  std::vector<muon::recon::AlignmentTrackSample> samples;
  samples.reserve(400U);
  for (int i = 0; i < 400; ++i) {
    const double x0 = -35.0 + 70.0 * static_cast<double>(i % 20) / 19.0;
    const double y0 = -35.0 + 70.0 * static_cast<double>((i / 20) % 20) / 19.0;
    const double kx = -0.30 + 0.60 * static_cast<double>((i * 7) % 23) / 22.0;
    const double ky = -0.30 + 0.60 * static_cast<double>((i * 11) % 29) / 28.0;

    muon::recon::AlignmentTrackSample smp{};
    smp.layers = {0, 1, 2, 3};
    smp.z_mm = {-70.0, 0.0, 70.0, -174.3};
    smp.sigma_x_mm = {0.12, 0.12, 0.12, 0.55};
    smp.sigma_y_mm = {0.12, 0.12, 0.12, 0.55};
    for (int l = 0; l < 3; ++l) {
      const double z = smp.z_mm[static_cast<std::size_t>(l)];
      smp.x_mm.push_back(x0 + kx * z);
      smp.y_mm.push_back(y0 + ky * z);
    }
    const double z_true = -174.3 + true_dz;
    const double xt = x0 + kx * z_true;
    const double yt = y0 + ky * z_true;
    // Invert aligner forward transform: x_corr = R(dphi)*x_raw + [dx, dy] = [xt, yt]
    const double x_raw = c * (xt - true_dx) - s * (yt - true_dy);
    const double y_raw = s * (xt - true_dx) + c * (yt - true_dy);
    smp.x_mm.push_back(x_raw);
    smp.y_mm.push_back(y_raw);
    samples.push_back(std::move(smp));
  }

  muon::recon::CosmicAlignmentOptions aopts{};
  aopts.layer_count = 4U;
  aopts.max_iterations = 15U;
  aopts.detector_model = "mixed";
  aopts.geometry = &geom;
  const auto sol = muon::recon::SolveCosmicLayerAlignment(samples, aopts);
  REQUIRE(sol.ok);
  REQUIRE(sol.payload.converged);
  REQUIRE(sol.payload.shadow_canary_passed);
  REQUIRE(sol.payload.pinned_translation_layers.size() == 3U);
  REQUIRE(sol.payload.pinned_rotation_layers.size() == 3U);
  for (int l = 0; l < 3; ++l) {
    REQUIRE(sol.payload.layers[static_cast<std::size_t>(l)].dx_mm == Approx(0.0).margin(1e-9));
    REQUIRE(sol.payload.layers[static_cast<std::size_t>(l)].dy_mm == Approx(0.0).margin(1e-9));
    REQUIRE(sol.payload.layers[static_cast<std::size_t>(l)].dphi_rad == Approx(0.0).margin(1e-9));
  }
  const auto& dut_sol = sol.payload.layers[3];
  REQUIRE(dut_sol.dx_mm == Approx(true_dx).margin(0.05));
  REQUIRE(dut_sol.dy_mm == Approx(true_dy).margin(0.05));
  REQUIRE(dut_sol.dz_mm == Approx(true_dz).margin(0.20));
  REQUIRE(dut_sol.dphi_rad == Approx(true_dphi).margin(0.0005));
}

TEST_CASE("CosmicTrackAligner core-median polish rejects asymmetric delta-ray tail bias",
          "[align][polish]") {
  const double true_dx1 = 0.0;
  const double true_dy1 = -3.20;
  std::mt19937 rng(42U);
  std::normal_distribution<double> core_noise(0.0, 0.14);

  std::vector<muon::recon::AlignmentTrackSample> samples;
  samples.reserve(500U);
  for (int i = 0; i < 500; ++i) {
    // Off-center beam illumination (<y0> = -45 mm) tests weak-mode twist decoupling as well.
    const double x0 = -60.0 + 120.0 * static_cast<double>(i % 25) / 24.0;
    const double y0 = -105.0 + 120.0 * static_cast<double>((i / 25) % 20) / 19.0;
    const double kx = -0.18 + 0.36 * static_cast<double>((i * 5) % 19) / 18.0;
    const double ky = -0.18 + 0.36 * static_cast<double>((i * 9) % 23) / 22.0;

    muon::recon::AlignmentTrackSample s{};
    s.layers = {0, 1, 2};
    s.z_mm = {0.0, 150.0, 300.0};
    s.sigma_x_mm = {0.25, 0.25, 0.25};
    s.sigma_y_mm = {0.25, 0.25, 0.25};

    for (int l = 0; l < 3; ++l) {
      const double z = s.z_mm[static_cast<std::size_t>(l)];
      double xr = x0 + kx * z + core_noise(rng);
      double yr = y0 + ky * z + core_noise(rng);
      if (l == 1) {
        xr -= true_dx1;
        yr -= true_dy1;
        // Inject 22% one-sided +1.6 mm asymmetric delta-ray / crosstalk tail on Layer 1 X.
        if ((i % 9) < 2) {
          xr += 1.60;
        }
      }
      s.x_mm.push_back(xr);
      s.y_mm.push_back(yr);
    }
    samples.push_back(std::move(s));
  }

  muon::recon::CosmicAlignmentOptions aopts{};
  aopts.layer_count = 3U;
  aopts.max_iterations = 15U;
  const auto sol = muon::recon::SolveCosmicLayerAlignment(samples, aopts);
  REQUIRE(sol.ok);
  REQUIRE(sol.payload.converged);
  REQUIRE(sol.payload.shadow_canary_passed);
  // Despite 22% +1.6 mm asymmetric tail (which shifts arithmetic mean by ~+0.35 mm),
  // core-median polish suppresses >80% of the tail shift (analytic contaminated-normal median ~0.06 mm).
  REQUIRE(sol.payload.layers[1].dx_mm == Approx(true_dx1).margin(0.09));
  REQUIRE(sol.payload.layers[1].dy_mm == Approx(true_dy1).margin(0.09));
}

TEST_CASE("AutoRecalibrator input validation & JSON report contract", "[autorecal]") {
  muon::calib::AutoRecalibrationOptions opts{};
  auto rep_missing = muon::calib::RunAutoRecalibration(opts);
  REQUIRE_FALSE(rep_missing.ok);
  REQUIRE_FALSE(rep_missing.error.empty());

  muon::calib::AutoRecalibrationReport rep{};
  rep.ok = true;
  rep.recalibration_needed = true;
  rep.recalibration_attempted = true;
  rep.promoted = true;
  rep.improved = true;
  rep.need_alignment = true;
  rep.need_tuning = true;
  rep.trigger_checks = {"pull_mean"};
  rep.initial_qc.usability_status = muon::qc::UsabilityStatus::kRecalibrationNeeded;
  rep.final_qc.usability_status = muon::qc::UsabilityStatus::kScienceReady;
  const std::string json = muon::calib::AutoRecalibrationReportToJsonString(rep, false);
  REQUIRE(json.find("\"initial_usability_status\": \"RECALIBRATION_NEEDED\"") != std::string::npos);
  REQUIRE(json.find("\"final_usability_status\": \"SCIENCE_READY\"") != std::string::npos);
  REQUIRE(json.find("\"promoted\": true") != std::string::npos);
}

TEST_CASE("Three-policy Tier-2 working-point selector, bitmasks, and occupancy/regime stability guard",
          "[working_points][mva]") {
  using namespace muon::edm;
  using namespace muon::recon;

  std::string err;
  REQUIRE(muon::pipeline::StageRegistry::Instance().LoadPlugin(MUON_MVA_RECON_PLUGIN_PATH, err));

  DetectorGeometry geom = DetectorGeometry::MakeDefaultShentie();

  // Helper building a 5-of-6 single-missing-plane candidate (2 full 2D anchors + 1 1D X rescue).
  auto make_rescue_candidate = [](float q1_fc, float sn1, std::uint16_t ns1,
                                  std::uint16_t plane_mult_1d,
                                  std::array<SpacePoint, 3>& sps_out) -> Track {
    for (int l = 0; l < 2; ++l) {
      SpacePoint sp{};
      sp.event_key = 100U;
      sp.layer = static_cast<std::int8_t>(l);
      sp.subdet_kind = static_cast<std::uint8_t>(SubdetKind::kPlanarStrip);
      sp.x_mm = 10.0;
      sp.y_mm = -12.0;
      sp.z_mm = (l == 0) ? 0.0 : 150.0;
      sp.cov_xx = 0.20f;
      sp.cov_yy = 0.20f;
      sp.cov_zz = 0.25f;
      sp.x_charge_fc = 55.0f;
      sp.y_charge_fc = 52.0f;
      sp.charge_fc = 107.0f;
      sp.x_max_sn = 16.0f;
      sp.y_max_sn = 15.5f;
      sp.x_cluster_size = 2U;
      sp.y_cluster_size = 2U;
      sp.plane_cluster_mult = 1U;
      sps_out[static_cast<std::size_t>(l)] = sp;
    }
    SpacePoint sp1d{};
    sp1d.event_key = 100U;
    sp1d.layer = 2;
    sp1d.subdet_kind = static_cast<std::uint8_t>(SubdetKind::kPlanarStrip);
    sp1d.x_mm = 10.0;
    sp1d.y_mm = 0.0;
    sp1d.z_mm = 300.0;
    sp1d.cov_xx = 0.20f;
    sp1d.cov_yy = 1.0e6f;
    sp1d.cov_zz = 0.25f;
    sp1d.meas_sigma_mm = 0.45f;
    sp1d.meas_angle_rad = 0.0f;
    sp1d.x_charge_fc = q1_fc;
    sp1d.charge_fc = q1_fc;
    sp1d.x_max_sn = sn1;
    sp1d.x_cluster_size = ns1;
    sp1d.plane_cluster_mult = plane_mult_1d;
    sp1d.quality_flags =
        static_cast<std::uint16_t>(kSpacePointSingleAxisX | kSpacePoint1DProjected);
    sps_out[2] = sp1d;

    Track tr{};
    tr.event_key = 100U;
    tr.x0_mm = 10.0;
    tr.y0_mm = -12.0;
    tr.kx = 0.0;
    tr.ky = 0.0;
    tr.chi2 = 0.35;
    tr.ndf = 1U;
    tr.n_layers_x = 3U;
    tr.n_layers_y = 2U;
    tr.n_spacepoints = 3U;
    tr.quality_flags = kTrackMissingPlane;
    return tr;
  };

  // Moderate single-strip avalanche hit: q1 = 23 fC (q1/Q_mpv ~ 0.51 < 0.70 single-strip Tier-1 cut,
  // S/N = 6.2 < 6.8), so Tier-1 `analytic_baseline` rejects it while Tier-2 `gbdt_phys` rescues it!
  std::array<SpacePoint, 3> sps_mod{};
  const Track tr_mod = make_rescue_candidate(23.0f, 6.2f, 1U, 1U, sps_mod);
  const std::array<const SpacePoint*, 3> pts_mod{&sps_mod[0], &sps_mod[1], &sps_mod[2]};

  EventOccupancyContext clean_occ{3U, 1U, 2U};

  // 1. Policy 2 (`analytic_baseline`): rejects moderate single-strip 5-of-6 rescue.
  TrackWorkingPointEvaluator eval_p2;
  TrackWorkingPointConfig cfg_p2{};
  cfg_p2.policy_or_scorer = "analytic_baseline";
  REQUIRE(eval_p2.Configure(cfg_p2, err));
  const auto d_p2 = eval_p2.EvaluateCandidate(tr_mod, pts_mod.data(), 3U, &geom, clean_occ);
  REQUIRE_FALSE(d_p2.passes_tier1);
  REQUIRE_FALSE(d_p2.candidate_accepted);

  // 2. Policy 1 (`dual_working_points`): accepts MVA rescue and stamps kTrackPassTier2Mva |
  //    kTrackPassStabilityGuard (without kTrackPassTier1Tight), while preserving exact Tier-1
  //    filter parity via TrackPassesTier1Tight().
  TrackWorkingPointEvaluator eval_p1;
  TrackWorkingPointConfig cfg_p1{};
  cfg_p1.policy_or_scorer = "dual_working_points";
  REQUIRE(eval_p1.Configure(cfg_p1, err));
  const auto d_p1 = eval_p1.EvaluateCandidate(tr_mod, pts_mod.data(), 3U, &geom, clean_occ);
  REQUIRE_FALSE(d_p1.passes_tier1);
  REQUIRE(d_p1.passes_tier2);
  REQUIRE(d_p1.candidate_accepted);
  Track fin_p1 = tr_mod;
  REQUIRE(eval_p1.FinalizeTrack(fin_p1, d_p1, eval_p1.UpdateAndCheckRegimeGuard(90U, 100U)));
  REQUIRE_FALSE(IsTrackFullPlane(fin_p1.quality_flags));
  REQUIRE_FALSE(TrackPassesTier1Tight(fin_p1.quality_flags));
  REQUIRE(TrackPassesTier2Mva(fin_p1.quality_flags));
  REQUIRE(TrackPassesGuardedMva(fin_p1.quality_flags));

  // Strong 2-strip 1D rescue passes BOTH Tier-1 and Tier-2 in dual mode.
  std::array<SpacePoint, 3> sps_strong{};
  const Track tr_strong = make_rescue_candidate(48.0f, 14.0f, 2U, 1U, sps_strong);
  const std::array<const SpacePoint*, 3> pts_strong{&sps_strong[0], &sps_strong[1], &sps_strong[2]};
  const auto d_strong = eval_p1.EvaluateCandidate(tr_strong, pts_strong.data(), 3U, &geom, clean_occ);
  REQUIRE(d_strong.passes_tier1);
  REQUIRE(d_strong.passes_tier2);
  Track fin_strong = tr_strong;
  REQUIRE(eval_p1.FinalizeTrack(fin_strong, d_strong, true));
  REQUIRE(TrackPassesTier1Tight(fin_strong.quality_flags));
  REQUIRE(TrackPassesTier2Mva(fin_strong.quality_flags));

  // 3. Policy 3 (`gbdt_phys_guarded`):
  //    (a) Accepts clean cosmic MVA rescue when occupancy is clean and sliding 6p fraction >= 0.75.
  //    (b) Vetoes MVA rescue immediately on high-occupancy burst event (max_plane_mult = 6).
  //    (c) Trips regime guard when open-loop sliding 6p fraction drops to 0.40 (shaker storm)
  //        while STILL passing Tier-1 `analytic_baseline` tracks, then recovers once 6p >= 0.78!
  TrackWorkingPointEvaluator eval_p3;
  TrackWorkingPointConfig cfg_p3{};
  cfg_p3.policy_or_scorer = "gbdt_phys_guarded";
  cfg_p3.guard_window_tracks = 50U;
  cfg_p3.guard_min_window_tracks = 20U;
  REQUIRE(eval_p3.Configure(cfg_p3, err));

  const auto d_p3_clean = eval_p3.EvaluateCandidate(tr_mod, pts_mod.data(), 3U, &geom, clean_occ);
  REQUIRE(d_p3_clean.candidate_accepted);
  Track fin_p3_clean = tr_mod;
  REQUIRE(eval_p3.FinalizeTrack(fin_p3_clean, d_p3_clean, eval_p3.UpdateAndCheckRegimeGuard(27U, 30U)));
  REQUIRE_FALSE(eval_p3.IsGuardTripped());

  // (b) High-occupancy coherent chip-burst event vetoed by Gate A even while regime guard is healthy:
  EventOccupancyContext burst_occ{3U, 24U, 54U};
  const auto d_p3_burst = eval_p3.EvaluateCandidate(tr_mod, pts_mod.data(), 3U, &geom, burst_occ);
  REQUIRE_FALSE(d_p3_burst.passes_event_occupancy);
  REQUIRE_FALSE(d_p3_burst.candidate_accepted);

  // (c) Sustained shaker/fault regime (open-loop 6p drops to 12/45 = 0.27 < 0.75) trips Gate B:
  const bool regime_after_storm = eval_p3.UpdateAndCheckRegimeGuard(4U, 35U);
  REQUIRE_FALSE(regime_after_storm);
  REQUIRE(eval_p3.IsGuardTripped());
  Track fin_p3_storm = tr_mod;
  REQUIRE_FALSE(eval_p3.FinalizeTrack(fin_p3_storm, d_p3_clean, regime_after_storm));
  // Tier-1-passing track still passes during tripped regime guard (fallback to analytic_baseline):
  const auto d_p3_t1 = eval_p3.EvaluateCandidate(tr_strong, pts_strong.data(), 3U, &geom, clean_occ);
  Track fin_p3_t1 = tr_strong;
  REQUIRE(eval_p3.FinalizeTrack(fin_p3_t1, d_p3_t1, regime_after_storm));

  // Recovery hysteresis: healthy batches restore open-loop 6p >= 0.78 -> guard untrips!
  const bool regime_recovered = eval_p3.UpdateAndCheckRegimeGuard(55U, 60U);
  REQUIRE(regime_recovered);
  REQUIRE_FALSE(eval_p3.IsGuardTripped());
}
