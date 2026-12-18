#include <cmath>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "muon/conditions/detector_geometry.hh"
#include "muon/edm/batch_frame.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/qc/qc_engine.hh"

namespace {

using namespace muon::edm;
using namespace muon::qc;

int g_failures = 0;

void Expect(bool cond, const std::string& msg) {
  if (!cond) {
    std::cerr << "FAIL: " << msg << "\n";
    ++g_failures;
  }
}

BatchSchema MakeTestSchema() {
  RegisterBuiltinEdmColumns();
  BatchSchema schema;
  (void)schema.DeclareColumn("events", EventHeader::kTypeName);
  (void)schema.DeclareColumn("clusters", Cluster1D::kTypeName);
  (void)schema.DeclareColumn("spacepoints", SpacePoint::kTypeName);
  (void)schema.DeclareColumn("tracks", Track::kTypeName);
  return schema;
}

std::shared_ptr<muon::conditions::DetectorGeometry> MakeUniform3LayerGeom() {
  auto geom = std::make_shared<muon::conditions::DetectorGeometry>();
  const std::string json = R"({
    "schema_version": 1,
    "detector_model": "test_3x400",
    "layers": [
      {"layer": 0, "variant_id": "mm_1p6_256", "z_mm": 0.0, "size_x_mm": 409.6, "size_y_mm": 409.6, "pitch_x_mm": 1.6, "pitch_y_mm": 1.6, "n_strips_x": 256, "n_strips_y": 256},
      {"layer": 1, "variant_id": "mm_1p6_256", "z_mm": 150.0, "size_x_mm": 409.6, "size_y_mm": 409.6, "pitch_x_mm": 1.6, "pitch_y_mm": 1.6, "n_strips_x": 256, "n_strips_y": 256},
      {"layer": 2, "variant_id": "mm_1p6_256", "z_mm": 300.0, "size_x_mm": 409.6, "size_y_mm": 409.6, "pitch_x_mm": 1.6, "pitch_y_mm": 1.6, "n_strips_x": 256, "n_strips_y": 256}
    ]
  })";
  std::string err;
  Expect(muon::conditions::DetectorGeometry::LoadFromJson(json, *geom, err),
         "load 3-layer geom: " + err);
  return geom;
}

std::shared_ptr<muon::conditions::DetectorGeometry> MakeMixed4LayerGeom() {
  auto geom = std::make_shared<muon::conditions::DetectorGeometry>();
  const std::string json = R"({
    "schema_version": 1,
    "detector_model": "mixed_150_400",
    "layers": [
      {"layer": 0, "variant_id": "mm_0p4_384", "z_mm": -70.0, "size_x_mm": 153.6, "size_y_mm": 153.6, "pitch_x_mm": 0.4, "pitch_y_mm": 0.4, "n_strips_x": 384, "n_strips_y": 384},
      {"layer": 1, "variant_id": "mm_0p4_384", "z_mm": 0.0,   "size_x_mm": 153.6, "size_y_mm": 153.6, "pitch_x_mm": 0.4, "pitch_y_mm": 0.4, "n_strips_x": 384, "n_strips_y": 384},
      {"layer": 2, "variant_id": "mm_0p4_384", "z_mm": 70.0,  "size_x_mm": 153.6, "size_y_mm": 153.6, "pitch_x_mm": 0.4, "pitch_y_mm": 0.4, "n_strips_x": 384, "n_strips_y": 384},
      {"layer": 3, "variant_id": "mm_1p6_256", "z_mm": -174.3,"size_x_mm": 409.6, "size_y_mm": 409.6, "pitch_x_mm": 1.6, "pitch_y_mm": 1.6, "n_strips_x": 256, "n_strips_y": 256}
    ]
  })";
  std::string err;
  Expect(muon::conditions::DetectorGeometry::LoadFromJson(json, *geom, err),
         "load mixed 4-layer geom: " + err);
  return geom;
}

std::unique_ptr<BatchFrame> MakeSyntheticFrame(const BatchSchema& schema,
                                               const muon::conditions::DetectorGeometry& geom,
                                               std::size_t n_events,
                                               int hv_off_layer,
                                               int shifted_layer,
                                               double shift_x_mm) {
  auto frame = std::make_unique<BatchFrame>(schema);
  auto& evs = frame->MutableColumn<EventHeader>(schema.FindSlot("events"));
  auto& cls = frame->MutableColumn<Cluster1D>(schema.FindSlot("clusters"));
  auto& sps = frame->MutableColumn<SpacePoint>(schema.FindSlot("spacepoints"));
  auto& trs = frame->MutableColumn<Track>(schema.FindSlot("tracks"));

  std::mt19937_64 rng(42ULL);
  std::normal_distribution<double> g_noise(0.0, 0.50);
  std::uniform_real_distribution<double> u_pos(-50.0, 50.0);
  std::uniform_real_distribution<double> u_slope(-0.25, 0.25);

  const std::size_t nl = geom.layer_count();
  for (std::size_t i = 0U; i < n_events; ++i) {
    const std::uint64_t ev_key = 1000ULL + i;
    EventHeader eh{};
    eh.event_key = ev_key;
    eh.t0_ns = 1000000ULL * (i + 1U);
    evs.push_back(eh);

    const double x0 = u_pos(rng);
    const double y0 = u_pos(rng);
    const double kx = u_slope(rng);
    const double ky = u_slope(rng);

    std::size_t fired_layers = 0U;
    for (std::size_t l = 0U; l < nl; ++l) {
      if (static_cast<int>(l) == hv_off_layer) continue;
      const auto& lg = geom.layers()[l];
      const double tx = x0 + kx * lg.z_mm + g_noise(rng) +
                        (static_cast<int>(l) == shifted_layer ? shift_x_mm : 0.0);
      const double ty = y0 + ky * lg.z_mm + g_noise(rng);

      Cluster1D cx{};
      cx.event_key = ev_key;
      cx.layer = static_cast<std::int8_t>(l);
      cx.axis = 'X';
      cx.pos_local_mm = static_cast<float>(tx);
      cx.centroid_strip = static_cast<float>(128.0 + tx / std::max(0.1, lg.x_plane.width_mm));
      cx.hit_count = 3U;
      cx.total_charge_fc = 120.0f;
      cls.push_back(cx);

      Cluster1D cy{};
      cy.event_key = ev_key;
      cy.layer = static_cast<std::int8_t>(l);
      cy.axis = 'Y';
      cy.pos_local_mm = static_cast<float>(ty);
      cy.centroid_strip = static_cast<float>(128.0 + ty / std::max(0.1, lg.y_plane.width_mm));
      cy.hit_count = 3U;
      cy.total_charge_fc = 115.0f;
      cls.push_back(cy);

      SpacePoint sp{};
      sp.event_key = ev_key;
      sp.layer = static_cast<std::int8_t>(l);
      sp.subdet_kind = static_cast<std::uint8_t>(SubdetKind::kPlanarStrip);
      sp.x_mm = tx;
      sp.y_mm = ty;
      sp.z_mm = lg.z_mm;
      sp.cov_xx = 0.25f;
      sp.cov_yy = 0.25f;
      sp.charge_fc = 235.0f;
      sps.push_back(sp);
      ++fired_layers;
    }

    if (fired_layers >= nl) {
      Track tr{};
      tr.event_key = ev_key;
      tr.t0_ns = eh.t0_ns;
      tr.ref_z_mm = 0.0;
      tr.x0_mm = x0;
      tr.y0_mm = y0;
      tr.kx = kx;
      tr.ky = ky;
      tr.cov_x0_x0 = 0.0;
      tr.cov_y0_y0 = 0.0;
      tr.cov_kx_kx = 0.0;
      tr.cov_ky_ky = 0.0;
      tr.rmse_x_mm = 0.45;
      tr.rmse_y_mm = 0.45;
      tr.chi2 = 1.4;
      tr.ndf = 2U;
      tr.n_layers_x = static_cast<std::uint16_t>(nl);
      tr.n_layers_y = static_cast<std::uint16_t>(nl);
      tr.theta_deg = std::atan(std::hypot(kx, ky)) * 180.0 / 3.14159265358979323846;
      tr.phi_deg = std::atan2(ky, kx) * 180.0 / 3.14159265358979323846;
      trs.push_back(tr);
    }
  }
  frame->MarkSlotWritten(schema.FindSlot("events"));
  frame->MarkSlotWritten(schema.FindSlot("clusters"));
  frame->MarkSlotWritten(schema.FindSlot("spacepoints"));
  frame->MarkSlotWritten(schema.FindSlot("tracks"));
  return frame;
}

}  // namespace

int main() {
  RegisterBuiltinQcComponents();
  const auto ids = QcComponentRegistry::Instance().ListIds();
  Expect(ids.size() == 9U, "expected 9 built-in QC components, got " + std::to_string(ids.size()));

  // Verify all 7 TOML profiles load cleanly.
  for (const char* name :
       {"field_target", "open_sky_bench", "tunnel_quiet", "tunnel_excavating", "canary_fast",
        "mixed_testbench", "dut_calibration_bench"}) {
    QcProfile p{};
    std::string err;
    Expect(LoadQcProfile(name, p, err, MUON_QC_CONFIGS_DIR),
           std::string("LoadQcProfile(") + name + "): " + err);
    Expect(p.profile_id == name, std::string("profile_id mismatch for ") + name);
  }

  const auto schema = MakeTestSchema();
  const auto geom3 = MakeUniform3LayerGeom();
  muon::pipeline::ConditionsBundle conds{};
  conds.geometry = geom3;

  // Case 1: Healthy run -> SCIENCE_READY + 21 legacy JSON keys + histograms.
  {
    QcProfile prof{};
    std::string err;
    Expect(LoadQcProfile("tunnel_quiet", prof, err, MUON_QC_CONFIGS_DIR), err);
    QcEngine eng;
    Expect(eng.Configure(prof, conds, schema, err), err);
    eng.SetRunMetadata("run_healthy", "/tmp/run_healthy", 2U, 7U);
    auto fr = MakeSyntheticFrame(schema, *geom3, 300U, -1, -1, 0.0);
    eng.Observe(*fr);
    const auto rep = eng.BuildReport();
    Expect(rep.usability_status == UsabilityStatus::kScienceReady,
           std::string("healthy run expected SCIENCE_READY, got ") +
               UsabilityStatusName(rep.usability_status));
    Expect(rep.overall_pass, "healthy run overall_pass must be true");
    Expect(rep.histograms_1d.size() >= 6U, "expected >=6 exported 1D histograms");
    Expect(rep.histograms_2d.size() >= 2U, "expected >=2 exported 2D histograms");
    Expect(rep.plane_efficiencies.size() == 6U, "expected 6 plane efficiency entries");
    for (const auto& pe : rep.plane_efficiencies) {
      Expect(pe.net_eff_2d > 0.90, "healthy layer net_eff_2d > 0.90");
    }

    const auto j = nlohmann::json::parse(QcReportToJsonString(rep, true));
    for (const char* key : {"ok", "overall_pass", "usability_status", "run_dir", "manifest_run_id",
                            "segments_checked", "events", "clusters", "tracks_total", "tracks_6p",
                            "tracks_5p", "six_plane_fraction", "plane_clusters",
                            "plane_min_max_ratio", "top_strip_occupancy", "rmse_p50_mm",
                            "rmse_p90_mm", "rmse_p99_mm", "theta_p50_deg", "angular_tvd_vs_cos2",
                            "checks", "findings", "tag_and_probe_efficiency", "pull_statistics",
                            "histograms_1d", "histograms_2d"}) {
      Expect(j.contains(key), std::string("JSON missing key: ") + key);
    }
  }

  // Case 2: HV-off layer L0 -> REJECT_UNUSABLE.
  {
    QcProfile prof{};
    std::string err;
    Expect(LoadQcProfile("tunnel_quiet", prof, err, MUON_QC_CONFIGS_DIR), err);
    QcEngine eng;
    Expect(eng.Configure(prof, conds, schema, err), err);
    auto fr = MakeSyntheticFrame(schema, *geom3, 300U, 0, -1, 0.0);
    eng.Observe(*fr);
    const auto rep = eng.BuildReport();
    Expect(rep.usability_status == UsabilityStatus::kRejectUnusable,
           std::string("HV-off expected REJECT_UNUSABLE, got ") +
               UsabilityStatusName(rep.usability_status));
    Expect(!rep.overall_pass, "HV-off overall_pass must be false");
    Expect(!rep.plane_efficiencies.empty() && rep.plane_efficiencies[0].net_eff_2d < 0.05,
           "HV-off L0 net_eff_2d must be near 0");
  }

  // Case 3: Mechanical shift (+0.8 mm on L1) -> RECALIBRATION_NEEDED.
  {
    QcProfile prof{};
    std::string err;
    Expect(LoadQcProfile("tunnel_quiet", prof, err, MUON_QC_CONFIGS_DIR), err);
    QcEngine eng;
    Expect(eng.Configure(prof, conds, schema, err), err);
    auto fr = MakeSyntheticFrame(schema, *geom3, 300U, -1, 1, 0.80);
    eng.Observe(*fr);
    const auto rep = eng.BuildReport();
    Expect(rep.usability_status == UsabilityStatus::kRecalibrationNeeded,
           std::string("shifted L1 expected RECALIBRATION_NEEDED, got ") +
               UsabilityStatusName(rep.usability_status));
  }

  // Case 4: Micro-run -> INCONCLUSIVE_LOW_STATS.
  {
    QcProfile prof{};
    std::string err;
    Expect(LoadQcProfile("open_sky_bench", prof, err, MUON_QC_CONFIGS_DIR), err);
    QcEngine eng;
    Expect(eng.Configure(prof, conds, schema, err), err);
    auto fr = MakeSyntheticFrame(schema, *geom3, 15U, -1, -1, 0.0);
    eng.Observe(*fr);
    const auto rep = eng.BuildReport();
    Expect(rep.usability_status == UsabilityStatus::kInconclusiveLowStats,
           std::string("micro-run expected INCONCLUSIVE_LOW_STATS, got ") +
               UsabilityStatusName(rep.usability_status));
  }

  // Case 5: Mixed-variant 4-layer stack (non-monotonic Z).
  {
    const auto geom4 = MakeMixed4LayerGeom();
    muon::pipeline::ConditionsBundle conds4{};
    conds4.geometry = geom4;
    QcProfile prof{};
    std::string err;
    Expect(LoadQcProfile("mixed_testbench", prof, err, MUON_QC_CONFIGS_DIR), err);
    QcEngine eng;
    Expect(eng.Configure(prof, conds4, schema, err), err);
    auto fr = MakeSyntheticFrame(schema, *geom4, 250U, -1, -1, 0.0);
    eng.Observe(*fr);
    const auto rep = eng.BuildReport();
    Expect(rep.plane_efficiencies.size() == 8U, "4-layer stack expected 8 plane efficiency entries");
    Expect(rep.layer_pulls.size() == 4U, "4-layer stack expected 4 layer pull summaries");
    Expect(rep.plane_efficiencies[6].net_eff_2d > 0.90, "4-layer L3 Tag-and-Probe > 0.90");
  }

  // Case 6: 7x24 sliding pull ring buffer (>10,000 tracks wrap-around + sequence cache parity).
  {
    QcProfile prof{};
    std::string err;
    Expect(LoadQcProfile("tunnel_quiet", prof, err, MUON_QC_CONFIGS_DIR), err);
    // Test tracking_statistical_qc in isolation so cumulative alignment_residual_qc cannot mask
    // whether pull_mean itself slid past the initial 10,000-track startup window.
    prof.enabled_components = {"readout_integrity_qc", "tracking_statistical_qc"};
    QcEngine eng;
    Expect(eng.Configure(prof, conds, schema, err), err);

    auto healthy_batch = MakeSyntheticFrame(schema, *geom3, 1050U, -1, -1, 0.0);
    for (int b = 0; b < 10; ++b) {
      eng.Observe(*healthy_batch);  // 10,500 healthy full-plane tracks (> 10,000 cap)
    }
    const auto rep1 = eng.BuildReport();
    Expect(rep1.layer_pulls.size() == 3U && rep1.layer_pulls[1].entries_x == 10000U,
           "ring buffer should cap L1X pull entries at 10000");
    Expect(std::fabs(rep1.layer_pulls[1].pull_mean_x) <= prof.max_abs_pull_mean,
           "initial 10.5k healthy window should have unbiased L1X pull_mean");
    Expect(rep1.usability_status == UsabilityStatus::kScienceReady,
           "initial 10.5k healthy window expected SCIENCE_READY");

    // Repeated BuildReport() with no new frames hits evaluated_seq cache with bit-exact parity.
    const auto rep1_cached = eng.BuildReport();
    Expect(rep1_cached.layer_pulls[1].pull_mean_x == rep1.layer_pulls[1].pull_mean_x &&
               rep1_cached.layer_pulls[1].pull_mad_sigma_x ==
                   rep1.layer_pulls[1].pull_mad_sigma_x,
           "cached BuildReport() must match bit-exactly when no new tracks arrive");

    // Inject 10,500 post-shock shifted tracks (+0.80 mm on L1X) without reconfiguring QcEngine.
    auto shifted_batch = MakeSyntheticFrame(schema, *geom3, 1050U, -1, 1, 0.80);
    for (int b = 0; b < 10; ++b) {
      eng.Observe(*shifted_batch);
    }
    const auto rep2 = eng.BuildReport();
    Expect(rep2.layer_pulls[1].entries_x == 10000U && rep2.layer_pulls[1].entries_y == 10000U,
           "post-wrap L1 pull entries must remain bounded at 10000");
    Expect(rep2.layer_pulls[1].pull_mean_x > 0.80,
           "sliding pull ring buffer must detect post-10k L1X shift instead of freezing, got " +
               std::to_string(rep2.layer_pulls[1].pull_mean_x));
    Expect(rep2.usability_status == UsabilityStatus::kRecalibrationNeeded,
           std::string("post-10k L1X pull shift expected RECALIBRATION_NEEDED, got ") +
               UsabilityStatusName(rep2.usability_status));
  }

  // Case 7: Asymmetric degenerate L0X covariance (v_res_x <= 0 on L0X) still bounds all other axes
  // at 10,000, and trackless burst-vetoed frames safely take early-outs.
  {
    QcProfile prof{};
    std::string err;
    Expect(LoadQcProfile("tunnel_quiet", prof, err, MUON_QC_CONFIGS_DIR), err);
    QcEngine eng;
    Expect(eng.Configure(prof, conds, schema, err), err);

    auto degen_batch = MakeSyntheticFrame(schema, *geom3, 1200U, -1, -1, 0.0);
    // Force var_fit_x > eff_var_x at z = 0 (L0X only: var_fit_x(z=0) = cov_x0_x0 = 2.0, while at
    // z >= 150 mm, 2*dz*cov_x0_kx = -2.0 restores var_fit_x <= 0 < eff_var_x on L1X and L2X).
    auto& trs = degen_batch->MutableColumn<Track>(schema.FindSlot("tracks"));
    for (auto& tr : trs.rows()) {
      tr.cov_x0_x0 = 2.0;
      tr.cov_x0_kx = -2.0 / 150.0;
      tr.cov_kx_kx = 0.0;
    }
    for (int b = 0; b < 10; ++b) {
      eng.Observe(*degen_batch);  // 12,000 tracks (> 10,000 cap)
    }

    // Also feed a trackless burst-vetoed frame (many clusters, 0 spacepoints, 0 tracks).
    BatchFrame burst_frame(schema);
    auto& b_evs = burst_frame.MutableColumn<EventHeader>(schema.FindSlot("events"));
    auto& b_cls = burst_frame.MutableColumn<Cluster1D>(schema.FindSlot("clusters"));
    EventHeader beh{};
    beh.event_key = 999999ULL;
    beh.t0_ns = 999999000000ULL;
    b_evs.push_back(beh);
    for (int c = 0; c < 64; ++c) {
      Cluster1D cl{};
      cl.event_key = beh.event_key;
      cl.layer = static_cast<std::int8_t>(c % 3);
      cl.axis = (c & 1) ? 'Y' : 'X';
      cl.centroid_strip = static_cast<float>(c);
      cl.hit_count = 4U;
      cl.total_charge_fc = 80.0f;
      b_cls.push_back(cl);
    }
    burst_frame.MarkSlotWritten(schema.FindSlot("events"));
    burst_frame.MarkSlotWritten(schema.FindSlot("clusters"));
    burst_frame.MarkSlotWritten(schema.FindSlot("spacepoints"));
    burst_frame.MarkSlotWritten(schema.FindSlot("tracks"));
    eng.Observe(burst_frame);

    const auto rep = eng.BuildReport();
    Expect(rep.layer_pulls.size() == 3U, "expected 3 layer pull summaries");
    Expect(rep.layer_pulls[0].entries_x == 0U,
           "degenerate L0X should record 0 pulls, got " +
               std::to_string(rep.layer_pulls[0].entries_x));
    Expect(rep.layer_pulls[0].entries_y == 10000U &&
               rep.layer_pulls[1].entries_x == 10000U &&
               rep.layer_pulls[1].entries_y == 10000U &&
               rep.layer_pulls[2].entries_x == 10000U &&
               rep.layer_pulls[2].entries_y == 10000U,
           "all non-degenerate (layer, axis) rings must independently cap at 10000");
  }

  // Case 8: Reference-Telescope + DUT Calibration (150fullsys: 3x 0.4x384 tracker + 1x 1.6x256 DUT)
  // Verifies: (a) DutCalibrationQc sideband-subtracted 2D/1D efficiency, deconvolved intrinsic
  // spatial resolution sigma_dut = sqrt(max(0, sigma_res^2 - H C_tele H^T)), Landau MPV;
  // (b) DUT HV-off negative control (0.000 DUT eff, tracker plane balance still PASS);
  // (c) 90-deg vertical pose zenith folding in AngularExposureQc.
  {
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
    auto fullsys_geom = std::make_shared<muon::conditions::DetectorGeometry>();
    std::string err;
    Expect(muon::conditions::DetectorGeometry::LoadFromJson(fullsys_json, *fullsys_geom, err),
           "fullsys JSON load failed: " + err);
    Expect(fullsys_geom->HasDutLayers() && fullsys_geom->IsDutLayer(3) &&
               fullsys_geom->TrackerLayerCount() == 3U,
           "fullsys geometry role helpers mismatch");

    muon::pipeline::ConditionsBundle fullsys_conds{};
    fullsys_conds.geometry = fullsys_geom;
    QcProfile dut_prof{};
    Expect(LoadQcProfile("dut_calibration_bench", dut_prof, err, MUON_QC_CONFIGS_DIR), err);

    auto make_dut_frame = [&](bool dut_hv_on) {
      auto frame = std::make_unique<BatchFrame>(schema);
      auto& evs = frame->MutableColumn<EventHeader>(schema.FindSlot("events"));
      auto& cls = frame->MutableColumn<Cluster1D>(schema.FindSlot("clusters"));
      auto& sps = frame->MutableColumn<SpacePoint>(schema.FindSlot("spacepoints"));
      auto& trs = frame->MutableColumn<Track>(schema.FindSlot("tracks"));

      std::mt19937_64 rng(20261210ULL + (dut_hv_on ? 1ULL : 2ULL));
      std::uniform_real_distribution<double> u_pos(-40.0, 40.0);
      std::uniform_real_distribution<double> u_k(-0.20, 0.20);
      std::normal_distribution<double> g_tele(0.0, 0.12);
      std::normal_distribution<double> g_dut(0.0, 0.60);

      for (std::size_t i = 0U; i < 400U; ++i) {
        EventHeader eh{};
        eh.event_key = i + 1U;
        eh.t0_ns = (i + 1U) * 1000000ULL;
        evs.push_back(eh);

        const double x0 = u_pos(rng);
        const double y0 = u_pos(rng);
        const double kx = u_k(rng);
        const double ky = u_k(rng);
        // Tracker layers 0..2
        for (int l = 0; l < 3; ++l) {
          const double z = fullsys_geom->layers()[static_cast<std::size_t>(l)].z_mm;
          const double mx = x0 + kx * z + g_tele(rng);
          const double my = y0 + ky * z + g_tele(rng);
          Cluster1D cx{};
          cx.event_key = eh.event_key;
          cx.layer = static_cast<std::int8_t>(l);
          cx.axis = 'X';
          cx.pos_local_mm = static_cast<float>(mx);
          cx.strip_count = 3U;
          cx.hit_count = 3U;
          cx.total_charge_fc = 55.0f;
          cls.push_back(cx);
          Cluster1D cy = cx;
          cy.axis = 'Y';
          cy.pos_local_mm = static_cast<float>(my);
          cls.push_back(cy);

          SpacePoint sp{};
          sp.event_key = eh.event_key;
          sp.layer = static_cast<std::int8_t>(l);
          sp.subdet_kind = static_cast<std::uint8_t>(SubdetKind::kPlanarStrip);
          sp.x_mm = mx;
          sp.y_mm = my;
          sp.z_mm = z;
          sp.cov_xx = 0.02f;
          sp.cov_yy = 0.02f;
          sp.x_charge_fc = 55.0f;
          sp.y_charge_fc = 55.0f;
          sps.push_back(sp);
        }

        // Reference track fitted strictly on tracker layers (n_layers_x = 3, n_layers_y = 3)
        Track tr{};
        tr.event_key = eh.event_key;
        tr.frame_id = kTrackFrameDetector;
        tr.x0_mm = x0;
        tr.y0_mm = y0;
        tr.kx = kx;
        tr.ky = ky;
        tr.ref_z_mm = 0.0;
        // Realistic telescope extrapolation covariance: sigma_tele(z=-174.3) ~ 0.30 mm
        tr.cov_x0_x0 = 0.01;
        tr.cov_kx_kx = 2.6e-6;
        tr.cov_x0_kx = 0.0;
        tr.cov_y0_y0 = 0.01;
        tr.cov_ky_ky = 2.6e-6;
        tr.cov_y0_ky = 0.0;
        tr.n_layers_x = 3U;
        tr.n_layers_y = 3U;
        tr.ndf = 2U;
        tr.chi2 = 1.4;
        tr.rmse_x_mm = 0.12;
        tr.rmse_y_mm = 0.12;
        tr.quality_flags = 0U;
        tr.theta_deg = (i & 1U) ? 95.0 : 85.0;  // also tests 90-deg vertical folding
        trs.push_back(tr);

        if (dut_hv_on) {
          const double z_dut = -174.3;
          // True extrapolated residual = DUT intrinsic (0.60 mm) + telescope error (0.30 mm)
          std::normal_distribution<double> g_ext(0.0, 0.30);
          const double dx = x0 + kx * z_dut + g_dut(rng) + g_ext(rng);
          const double dy = y0 + ky * z_dut + g_dut(rng) + g_ext(rng);
          Cluster1D cx{};
          cx.event_key = eh.event_key;
          cx.layer = 3;
          cx.axis = 'X';
          cx.pos_local_mm = static_cast<float>(dx);
          cx.strip_count = 2U;
          cx.hit_count = 2U;
          cx.total_charge_fc = 52.0f;
          cls.push_back(cx);
          Cluster1D cy = cx;
          cy.axis = 'Y';
          cy.pos_local_mm = static_cast<float>(dy);
          cls.push_back(cy);

          SpacePoint sp{};
          sp.event_key = eh.event_key;
          sp.layer = 3;
          sp.subdet_kind = static_cast<std::uint8_t>(SubdetKind::kPlanarStrip);
          sp.x_mm = dx;
          sp.y_mm = dy;
          sp.z_mm = z_dut;
          sp.cov_xx = 0.36f;
          sp.cov_yy = 0.36f;
          sp.x_charge_fc = 52.0f;
          sp.y_charge_fc = 52.0f;
          sps.push_back(sp);
        }
      }
      frame->MarkSlotWritten(schema.FindSlot("events"));
      frame->MarkSlotWritten(schema.FindSlot("clusters"));
      frame->MarkSlotWritten(schema.FindSlot("spacepoints"));
      frame->MarkSlotWritten(schema.FindSlot("tracks"));
      return frame;
    };

    // (a) DUT HV-ON: high eff, deconvolved sigma_dut ~ 0.60 mm < sigma_res, JSON has dut_calibrations
    QcEngine eng_on;
    Expect(eng_on.Configure(dut_prof, fullsys_conds, schema, err), err);
    auto f_on = make_dut_frame(true);
    eng_on.Observe(*f_on);
    const auto rep_on = eng_on.BuildReport();
    Expect(rep_on.plane_balance_ok && rep_on.plane_min_max_ratio > 0.90,
           "fullsys tracker plane balance must not divide DUT by 7.11x");
    Expect(rep_on.dut_calibrations.size() == 1U, "expected 1 DutCalibrationSummary");
    if (!rep_on.dut_calibrations.empty()) {
      const auto& dc = rep_on.dut_calibrations[0];
      Expect(dc.layer == 3 && dc.fiducial_tracks >= 300U, "DUT L3 fiducial_tracks expected >= 300");
      Expect(dc.eff_2d > 0.95 && dc.eff_x > 0.95 && dc.eff_y > 0.95,
             "DUT HV-on efficiency expected > 0.95");
      Expect(dc.sigma_tele_x_mm > 0.25 && dc.sigma_tele_x_mm < 0.35,
             "DUT telescope extrapolation sigma expected ~0.30 mm");
      Expect(dc.sigma_dut_x_mm < dc.sigma_res_x_mm && dc.sigma_dut_x_mm > 0.45 &&
                 dc.sigma_dut_x_mm < 0.78,
             "DUT deconvolved sigma_dut_x expected ~0.60 mm, got " +
                 std::to_string(dc.sigma_dut_x_mm));
      Expect(dc.mpv_charge_x_fc > 35.0 && dc.mpv_charge_x_fc < 55.0,
             "DUT Landau MPV expected ~44 fC");
    }
    // Check 90-deg zenith folding in AngularExposureQc: all 400 tracks (85 & 95 deg) fold to 85 deg!
    Expect(rep_on.theta_p50_deg >= 82.0 && rep_on.theta_p50_deg <= 88.0,
           "90-deg vertical zenith folding expected theta_p50 ~85 deg, got " +
               std::to_string(rep_on.theta_p50_deg));
    const std::string json_on = QcReportToJsonString(rep_on);
    Expect(json_on.find("\"dut_calibrations\"") != std::string::npos,
           "QcReport JSON must include dut_calibrations array");

    // (b) DUT HV-OFF negative control: eff_2d == 0.000, tracker plane balance still PASS, DUT FAIL
    QcEngine eng_off;
    Expect(eng_off.Configure(dut_prof, fullsys_conds, schema, err), err);
    auto f_off = make_dut_frame(false);
    eng_off.Observe(*f_off);
    const auto rep_off = eng_off.BuildReport();
    Expect(rep_off.plane_balance_ok && rep_off.plane_min_max_ratio > 0.90,
           "DUT HV-off must not fail tracker plane_balance_ratio");
    Expect(rep_off.dut_calibrations.size() == 1U && rep_off.dut_calibrations[0].eff_2d == 0.0,
           "DUT HV-off eff_2d must be exactly 0.000");
    Expect(rep_off.usability_status == UsabilityStatus::kRejectUnusable,
           "DUT HV-off must produce REJECT_UNUSABLE via dut_L3_eff_2d FAIL");
  }

  // 7. Physics audit regressions:
  //    (a) StripHealthQc excludes DUT layers (hot strip on DUT L3 must not fail tracker QC);
  //    (b) CalibrationHealthQc observes EventDepot clusters (kCalibFlagPedFallback -> INFO when
  //        unconfigured, FAIL -> RECALIBRATION_NEEDED on partial fallback);
  //    (c) AngularExposureQc integrates tilted site_rotation_deg (90-deg vertical pose);
  //    (d) TagAndProbeEfficiencyQc dead L1 is NOT masked by low tags on L0/L2, and
  //        ClassifyUsability never promotes INCONCLUSIVE_LOW_STATS to SCIENCE_READY.
  {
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
    auto g = std::make_shared<muon::conditions::DetectorGeometry>();
    std::string err;
    Expect(muon::conditions::DetectorGeometry::LoadFromJson(fullsys_json, *g, err), err);
    muon::pipeline::ConditionsBundle cb{};
    cb.geometry = g;

    QcProfile p{};
    p.enabled_components = {"strip_health_qc", "calibration_health_qc"};
    p.min_events_qc = 50;
    p.min_tracks_qc = 10;
    QcEngine eng;
    Expect(eng.Configure(p, cb, schema, err), err);

    BatchFrame bf(schema);
    auto& evs = bf.MutableColumn<EventHeader>(schema.FindSlot("events"));
    auto& cls = bf.MutableColumn<Cluster1D>(schema.FindSlot("clusters"));
    auto& trs = bf.MutableColumn<Track>(schema.FindSlot("tracks"));
    for (std::size_t i = 0; i < 200; ++i) {
      EventHeader eh{};
      eh.event_key = i + 1U;
      eh.t0_ns = (i + 1U) * 1000000ULL;
      evs.push_back(eh);
      // DUT L3 strip 10 fires in 50% of events (would fail if DUT not excluded).
      if (i % 2U == 0U) {
        Cluster1D cd{};
        cd.event_key = eh.event_key;
        cd.layer = 3;
        cd.axis = 'X';
        cd.centroid_strip = 10.0f;
        cd.calib_flags = kCalibFlagPedFallback;
        cls.push_back(cd);
      }
      // Tracker L0 strips spread uniformly (low occupancy) with 50% partial fallback.
      Cluster1D ct{};
      ct.event_key = eh.event_key;
      ct.layer = 0;
      ct.axis = 'X';
      ct.centroid_strip = static_cast<float>(i % 100U);
      ct.calib_flags = (i % 2U == 0U) ? kCalibFlagPedFallback : kCalibFlagNone;
      cls.push_back(ct);
      Track t{};
      t.event_key = eh.event_key;
      t.n_layers_x = 3;
      t.n_layers_y = 3;
      trs.push_back(t);
    }
    bf.MarkSlotWritten(schema.FindSlot("events"));
    bf.MarkSlotWritten(schema.FindSlot("clusters"));
    bf.MarkSlotWritten(schema.FindSlot("tracks"));
    eng.Observe(bf);
    const auto rep = eng.BuildReport();
    Expect(rep.hot_strip_ok && rep.top_strip_occupancy < 0.05,
           "StripHealthQc must exclude DUT layer 3 hot strips");
    bool saw_cal_fail = false;
    for (const auto& f : rep.findings) {
      if (f.check_id == "pedestal_fallback_fraction" && f.severity == QcSeverity::kFail) {
        saw_cal_fail = true;
      }
    }
    Expect(saw_cal_fail, "CalibrationHealthQc must observe EventDepot clusters and flag partial fallback");
    Expect(rep.usability_status == UsabilityStatus::kRecalibrationNeeded,
           "Partial pedestal fallback must produce RECALIBRATION_NEEDED");

    // (c) AngularExposureQc with 90-deg vertical rotation matches vertical tracks around 75..88 deg.
    auto g_vert = std::make_shared<muon::conditions::DetectorGeometry>(
        muon::conditions::DetectorGeometry::MakeDefaultShentie());
    g_vert->set_site_rotation_deg({0.0, 90.0, 0.0});
    muon::pipeline::ConditionsBundle cb_v{};
    cb_v.geometry = g_vert;
    QcProfile pv{};
    pv.enabled_components = {"angular_exposure_qc"};
    pv.min_events_qc = 50;
    pv.min_tracks_qc = 50;
    QcEngine eng_v;
    Expect(eng_v.Configure(pv, cb_v, schema, err), err);
    BatchFrame bfv(schema);
    auto& ev_v = bfv.MutableColumn<EventHeader>(schema.FindSlot("events"));
    auto& tr_v = bfv.MutableColumn<Track>(schema.FindSlot("tracks"));
    // Sample vertical-mount tracks in [55..85 deg] zenith where cos^2(theta)*overlap peaks.
    for (int i = 0; i < 300; ++i) {
      EventHeader eh{};
      eh.event_key = static_cast<std::uint64_t>(i + 1);
      eh.t0_ns = eh.event_key * 1000000ULL;
      ev_v.push_back(eh);
      Track t{};
      t.event_key = eh.event_key;
      t.theta_deg = 55.0 + 30.0 * (static_cast<double>(i % 30) / 29.0);
      t.phi_deg = 0.0;
      t.n_layers_x = 3;
      t.n_layers_y = 3;
      tr_v.push_back(t);
    }
    bfv.MarkSlotWritten(schema.FindSlot("events"));
    bfv.MarkSlotWritten(schema.FindSlot("tracks"));
    eng_v.Observe(bfv);
    const auto rep_v = eng_v.BuildReport();
    Expect(rep_v.angular_tvd_vs_cos2 < 0.35,
           "90-deg vertical AngularExposureQc must use tilted acceptance, got TVD=" +
               std::to_string(rep_v.angular_tvd_vs_cos2));

    // (d) Dead L1 (eff=0.10, tags=60) with low tags on L0/L2 (< min_tags_efficiency=30) MUST FAIL
    //     and never be masked as INCONCLUSIVE_LOW_STATS or SCIENCE_READY.
    QcProfile pt{};
    pt.enabled_components = {"tag_and_probe_efficiency_qc"};
    pt.min_events_qc = 50;
    pt.min_tracks_qc = 10;
    pt.min_tags_efficiency = 30;
    muon::pipeline::ConditionsBundle cb_s{};
    cb_s.geometry = std::make_shared<muon::conditions::DetectorGeometry>(
        muon::conditions::DetectorGeometry::MakeDefaultShentie());
    QcEngine eng_t;
    Expect(eng_t.Configure(pt, cb_s, schema, err), err);
    BatchFrame bft(schema);
    auto& ev_t = bft.MutableColumn<EventHeader>(schema.FindSlot("events"));
    auto& sp_t = bft.MutableColumn<SpacePoint>(schema.FindSlot("spacepoints"));
    auto& tr_t = bft.MutableColumn<Track>(schema.FindSlot("tracks"));
    for (int i = 0; i < 80; ++i) {
      EventHeader eh{};
      eh.event_key = static_cast<std::uint64_t>(i + 1);
      eh.t0_ns = eh.event_key * 1000000ULL;
      ev_t.push_back(eh);
      // L0 and L2 always hit; L1 only hits in 10% of events -> L1 has 80 tags (eff=0.10),
      // while L0 and L2 only have 8 tags (< 30)!
      for (int l : {0, 2}) {
        SpacePoint sp{};
        sp.event_key = eh.event_key;
        sp.layer = static_cast<std::int8_t>(l);
        sp.x_mm = 0.0;
        sp.y_mm = 0.0;
        sp.z_mm = cb_s.geometry->layers()[static_cast<std::size_t>(l)].z_mm;
        sp.x_charge_fc = 45.0f;
        sp.y_charge_fc = 45.0f;
        sp_t.push_back(sp);
      }
      if (i < 8) {
        SpacePoint sp{};
        sp.event_key = eh.event_key;
        sp.layer = 1;
        sp.x_mm = 0.0;
        sp.y_mm = 0.0;
        sp.z_mm = cb_s.geometry->layers()[1].z_mm;
        sp.x_charge_fc = 45.0f;
        sp.y_charge_fc = 45.0f;
        sp_t.push_back(sp);
      }
      Track t{};
      t.event_key = eh.event_key;
      t.n_layers_x = 3;
      t.n_layers_y = 3;
      tr_t.push_back(t);
    }
    bft.MarkSlotWritten(schema.FindSlot("events"));
    bft.MarkSlotWritten(schema.FindSlot("spacepoints"));
    bft.MarkSlotWritten(schema.FindSlot("tracks"));
    eng_t.Observe(bft);
    const auto rep_t = eng_t.BuildReport();
    Expect(rep_t.usability_status == UsabilityStatus::kRejectUnusable,
           "Dead L1 (eff=0.10) with low L0/L2 tags must produce REJECT_UNUSABLE");

    // (e) Exact analytical horizontal cos^2(theta)*overlap*cos(theta)*sin(theta) distribution
    //     must yield angular_tvd_vs_cos2 < 0.03 (regression for 3-deg-into-5-deg rebinning aliasing).
    {
      QcProfile pa{};
      pa.enabled_components = {"angular_exposure_qc"};
      pa.min_tracks_qc = 50;
      QcEngine eng_a;
      Expect(eng_a.Configure(pa, cb_s, schema, err), err);
      BatchFrame bfa(schema);
      auto& ev_a = bfa.MutableColumn<EventHeader>(schema.FindSlot("events"));
      auto& tr_a = bfa.MutableColumn<Track>(schema.FindSlot("tracks"));
      const double wx = cb_s.geometry->layers()[0].size_x_mm;
      const double wy = cb_s.geometry->layers()[0].size_y_mm;
      const double h =
          std::fabs(cb_s.geometry->layers().back().z_mm - cb_s.geometry->layers().front().z_mm);
      constexpr double kPiL = 3.14159265358979323846;
      std::uint64_t ek = 1;
      for (int t = 0; t < 30; ++t) {
        const double th_deg = (static_cast<double>(t) + 0.5) * 3.0;
        const double th = th_deg * kPiL / 180.0;
        const double tan_t = std::tan(th);
        double area_sum = 0.0;
        for (int p = 0; p < 36; ++p) {
          const double ph = (static_cast<double>(p) + 0.5) * (2.0 * kPiL / 36.0);
          const double ox = std::max(0.0, wx - h * std::fabs(tan_t * std::cos(ph)));
          const double oy = std::max(0.0, wy - h * std::fabs(tan_t * std::sin(ph)));
          area_sum += ox * oy;
        }
        const double w =
            std::pow(std::cos(th), 3.0) * std::sin(th) * (area_sum / 36.0) / (wx * wy);
        const int n_emit = static_cast<int>(std::llround(w * 20000.0));
        for (int k = 0; k < n_emit; ++k) {
          EventHeader eh{};
          eh.event_key = ek;
          eh.t0_ns = ek * 1000000ULL;
          ev_a.push_back(eh);
          Track tr{};
          tr.event_key = ek;
          tr.theta_deg = th_deg;
          tr.phi_deg = 0.0;
          tr.n_layers_x = 3;
          tr.n_layers_y = 3;
          tr_a.push_back(tr);
          ++ek;
        }
      }
      bfa.MarkSlotWritten(schema.FindSlot("events"));
      bfa.MarkSlotWritten(schema.FindSlot("tracks"));
      eng_a.Observe(bfa);
      const auto rep_a = eng_a.BuildReport();
      Expect(rep_a.angular_tvd_vs_cos2 < 0.03,
             "Exact cos^2(theta) horizontal acceptance must yield TVD < 0.03, got " +
                 std::to_string(rep_a.angular_tvd_vs_cos2));
    }

    // (f) CalibrationHealthQc with an open SqliteConditionsStore that has NO pedestal IOV
    //     (alignment-only DB) must emit kInfo, not kFail, on 100% fallback clusters.
    {
      const auto tmp_db =
          std::filesystem::temp_directory_path() / "muon_qc_align_only_db_test";
      std::error_code ec;
      std::filesystem::remove_all(tmp_db, ec);
      auto store = std::make_shared<muon::conditions::SqliteConditionsStore>();
      Expect(store->Open(tmp_db.string(), err), "open align-only store: " + err);
      muon::pipeline::ConditionsBundle cb_ao{};
      cb_ao.geometry = cb_s.geometry;
      cb_ao.conditions_store = store;
      QcProfile pc{};
      pc.enabled_components = {"calibration_health_qc"};
      QcEngine eng_c;
      Expect(eng_c.Configure(pc, cb_ao, schema, err), err);
      BatchFrame bfc(schema);
      auto& cl_c = bfc.MutableColumn<Cluster1D>(schema.FindSlot("clusters"));
      for (int i = 0; i < 40; ++i) {
        Cluster1D c{};
        c.event_key = static_cast<std::uint64_t>(i + 1);
        c.layer = 0;
        c.axis = 'X';
        c.calib_flags = kCalibFlagPedFallback;
        cl_c.push_back(c);
      }
      bfc.MarkSlotWritten(schema.FindSlot("clusters"));
      eng_c.Observe(bfc);
      const auto rep_c = eng_c.BuildReport();
      bool saw_info = false;
      for (const auto& f : rep_c.findings) {
        if (f.check_id == "pedestal_fallback_fraction" && f.severity == QcSeverity::kInfo) {
          saw_info = true;
        }
      }
      Expect(saw_info,
             "Alignment-only conditions_store (no pedestal IOV) must report kInfo, not kFail");
      store->Close();
      std::filesystem::remove_all(tmp_db, ec);
    }

    // (g) Tilt-aware AngularExposureQc exact cos^2(theta_world) acceptance at 0, 35, and 90 deg
    //     must yield TVD < 0.05 on synthetic rotated rays (folding theta_world > 90 deg).
    {
      constexpr double kPiL = 3.14159265358979323846;
      const double wx = cb_s.geometry->layers()[0].size_x_mm;
      const double wy = cb_s.geometry->layers()[0].size_y_mm;
      const double h =
          std::fabs(cb_s.geometry->layers().back().z_mm - cb_s.geometry->layers().front().z_mm);

      auto run_tilted_tvd = [&](double pitch_deg,
                                const std::shared_ptr<muon::conditions::SqliteConditionsStore>& st,
                                const std::array<double, 3>& geom_rot_deg) -> double {
        auto g_t = std::make_shared<muon::conditions::DetectorGeometry>(
            muon::conditions::DetectorGeometry::MakeDefaultShentie());
        g_t->set_site_rotation_deg(geom_rot_deg);
        muon::pipeline::ConditionsBundle cb_t{};
        cb_t.geometry = g_t;
        cb_t.conditions_store = st;
        QcProfile pt_a{};
        pt_a.enabled_components = {"angular_exposure_qc"};
        pt_a.min_tracks_qc = 50;
        QcEngine eng_ta;
        Expect(eng_ta.Configure(pt_a, cb_t, schema, err), err);
        BatchFrame bfta(schema);
        auto& ev_ta = bfta.MutableColumn<EventHeader>(schema.FindSlot("events"));
        auto& tr_ta = bfta.MutableColumn<Track>(schema.FindSlot("tracks"));

        const double a = pitch_deg * kPiL / 180.0;
        const double ca = std::cos(a);
        const double sa = std::sin(a);
        std::array<double, 30> bin_w{};
        double w_tot = 0.0;
        constexpr int kTh = 60;
        constexpr int kPh = 48;
        const double dth = (0.5 * kPiL) / static_cast<double>(kTh);
        const double dph = (2.0 * kPiL) / static_cast<double>(kPh);
        for (int t = 0; t < kTh; ++t) {
          const double th = (static_cast<double>(t) + 0.5) * dth;
          const double st_v = std::sin(th);
          const double ct_v = std::cos(th);
          const double tan_t = st_v / std::max(1e-9, ct_v);
          for (int p = 0; p < kPh; ++p) {
            const double ph = (static_cast<double>(p) + 0.5) * dph;
            const double ox = std::max(0.0, wx - h * std::fabs(tan_t * std::cos(ph)));
            const double oy = std::max(0.0, wy - h * std::fabs(tan_t * std::sin(ph)));
            const double area = ox * oy;
            if (area <= 0.0) continue;
            const double ux_loc = st_v * std::cos(ph);
            const double uz_loc = ct_v;
            // Pitch rotation around Y: uz_world = -sin(a)*ux_loc + cos(a)*uz_loc
            const double uz_w = -sa * ux_loc + ca * uz_loc;
            const double th_w_deg = std::acos(std::clamp(uz_w, -1.0, 1.0)) * (180.0 / kPiL);
            const double th_fold = (th_w_deg > 90.0) ? (180.0 - th_w_deg) : th_w_deg;
            const double cos_w = std::clamp(std::fabs(uz_w), 0.0, 1.0);
            const double w = (cos_w * cos_w) * (area * ct_v) * st_v * dth * dph;
            const int b = std::clamp(static_cast<int>(th_fold / 3.0), 0, 29);
            bin_w[static_cast<std::size_t>(b)] += w;
            w_tot += w;
          }
        }
        std::uint64_t ek = 1;
        for (int b = 0; b < 30; ++b) {
          const int n_emit = static_cast<int>(std::llround((bin_w[static_cast<std::size_t>(b)] / w_tot) * 6000.0));
          const double th_deg = (static_cast<double>(b) + 0.5) * 3.0;
          for (int k = 0; k < n_emit; ++k) {
            EventHeader eh{};
            eh.event_key = ek;
            eh.t0_ns = 1000000000ULL + ek * 1000000ULL;
            ev_ta.push_back(eh);
            Track tr{};
            tr.event_key = ek;
            tr.t0_ns = eh.t0_ns;
            // Test both unfolded (>90 deg) and folded zenith angles on 90-deg vertical mount.
            tr.theta_deg = (pitch_deg >= 89.0 && (k & 1) != 0) ? (180.0 - th_deg) : th_deg;
            tr.phi_deg = 0.0;
            tr.n_layers_x = 3;
            tr.n_layers_y = 3;
            tr_ta.push_back(tr);
            ++ek;
          }
        }
        bfta.MarkSlotWritten(schema.FindSlot("events"));
        bfta.MarkSlotWritten(schema.FindSlot("tracks"));
        eng_ta.Observe(bfta);
        return eng_ta.BuildReport().angular_tvd_vs_cos2;
      };

      for (double tilt : {0.0, 35.0, 90.0}) {
        const double tvd = run_tilted_tvd(tilt, nullptr, {0.0, tilt, 0.0});
        Expect(tvd < 0.05, "Tilted AngularExposureQc at " + std::to_string(tilt) +
                               " deg must yield TVD < 0.05, got " + std::to_string(tvd));
      }

      // (h) station_extrinsics IOV in conditions.db MUST override geom site_rotation_deg=[0,0,0].
      const auto tmp_pose_db =
          std::filesystem::temp_directory_path() / "muon_qc_pose_iov_precedence_test";
      std::error_code ec;
      std::filesystem::remove_all(tmp_pose_db, ec);
      auto pstore = std::make_shared<muon::conditions::SqliteConditionsStore>();
      Expect(pstore->Open(tmp_pose_db.string(), err), "open pose store: " + err);
      std::string sha;
      const std::string pose_json =
          R"json({"schema_version":1,"source":"test_imu","site_pose_6dof":{"x_m":0,"y_m":0,"z_m":0,"roll_deg":0.0,"pitch_deg":35.0,"yaw_deg":0.0}})json";
      Expect(pstore->PutBlob("station_extrinsics", pose_json, "{}", sha, err, "json", 0), err);
      muon::conditions::IovRecord piov{};
      piov.subsystem = "station_extrinsics";
      piov.tag = "default";
      piov.valid_from_ns = 0;
      piov.blob_sha256 = sha;
      std::int64_t piov_id = 0;
      Expect(pstore->PublishIov(piov, piov_id, err), err);
      const double tvd_iov = run_tilted_tvd(35.0, pstore, {0.0, 0.0, 0.0});
      Expect(tvd_iov < 0.05,
             "station_extrinsics IOV (35 deg) must override system.json [0,0,0], got TVD=" +
                 std::to_string(tvd_iov));
      pstore->Close();
      std::filesystem::remove_all(tmp_pose_db, ec);

      // (i) ClassifyUsability monotonicity: INCONCLUSIVE_LOW_STATS + WARN must stay
      // INCONCLUSIVE_LOW_STATS (overall_pass == false), never promote to DEGRADED_USABLE.
      {
        QcProfile prof_mono{};
        Expect(LoadQcProfile("open_sky_bench", prof_mono, err, MUON_QC_CONFIGS_DIR), err);
        prof_mono.enabled_components = {
            "readout_integrity_qc", "tag_and_probe_efficiency_qc", "angular_exposure_qc"};
        prof_mono.min_events_qc = 100U;
        prof_mono.min_tracks_qc = 40U;
        prof_mono.min_tags_efficiency = 5000U;   // forces Tag-and-Probe kInconclusiveLowStats
        prof_mono.max_angular_tvd_vs_cos2 = 0.001;  // forces AngularExposureQc kWarn
        prof_mono.reject_angular_tvd_vs_cos2 = 1.0;
        QcEngine eng_mono;
        Expect(eng_mono.Configure(prof_mono, conds, schema, err), err);
        auto fr_mono = MakeSyntheticFrame(schema, *geom3, 250U, -1, -1, 0.0);
        eng_mono.Observe(*fr_mono);
        const auto rep_mono = eng_mono.BuildReport();
        Expect(rep_mono.usability_status == UsabilityStatus::kInconclusiveLowStats,
               std::string("INCONCLUSIVE_LOW_STATS + WARN must not promote to DEGRADED_USABLE, got ") +
                   UsabilityStatusName(rep_mono.usability_status));
        Expect(!rep_mono.overall_pass,
               "INCONCLUSIVE_LOW_STATS + WARN must have overall_pass == false");
      }

      // (j) On-track cluster_charge_ontrack, cluster_charge_raw_300, geometry summary, and safe Reset().
      {
        QcProfile prof_rst{};
        Expect(LoadQcProfile("tunnel_quiet", prof_rst, err, MUON_QC_CONFIGS_DIR), err);
        QcEngine eng_rst;
        Expect(eng_rst.Configure(prof_rst, conds, schema, err), err);
        eng_rst.SetRunMetadata("run_reset_test", "/tmp/run_reset_test", 1U, 3U);
        auto fr1 = MakeSyntheticFrame(schema, *geom3, 300U, -1, -1, 0.0);
        eng_rst.Observe(*fr1);
        const auto rep1 = eng_rst.BuildReport();
        Expect(rep1.events_evaluated == 300U, "pre-reset events == 300");
        Expect(std::fabs(rep1.detector_aperture_x_mm - 409.6) < 1e-3,
               "detector_aperture_x_mm == 409.6");
        Expect(std::fabs(rep1.detector_lever_arm_z_mm - 300.0) < 1e-3,
               "detector_lever_arm_z_mm == 300.0");
        bool has_ontrack_q = false;
        bool has_ontrack_1d_q = false;
        bool has_raw_300 = false;
        bool has_track_pull = false;
        for (const auto& h : rep1.histograms_1d) {
          if (h.id == "cluster_charge_ontrack") {
            has_ontrack_q = true;
            Expect(h.axis.n_bins == 60U && std::fabs(h.axis.max_val - 300.0) < 1e-6,
                   "cluster_charge_ontrack must be 60 bins over [0, 300] fC");
            Expect(h.entries > 0U, "cluster_charge_ontrack entries > 0");
          }
          if (h.id == "cluster_charge_1d_ontrack") {
            has_ontrack_1d_q = true;
            Expect(h.axis.n_bins == 60U && std::fabs(h.axis.max_val - 300.0) < 1e-6,
                   "cluster_charge_1d_ontrack must be 60 bins over [0, 300] fC");
            Expect(h.entries > 0U, "cluster_charge_1d_ontrack entries > 0");
          }
          if (h.id == "cluster_charge_raw_300") {
            has_raw_300 = true;
            Expect(h.axis.n_bins == 60U && std::fabs(h.axis.max_val - 300.0) < 1e-6,
                   "cluster_charge_raw_300 must be 60 bins over [0, 300] fC");
            Expect(h.entries > 0U, "cluster_charge_raw_300 entries > 0");
          }
          if (h.id == "track_pull") {
            has_track_pull = true;
            Expect(h.axis.n_bins == 60U && std::fabs(h.axis.min_val + 6.0) < 1e-6 &&
                       std::fabs(h.axis.max_val - 6.0) < 1e-6,
                   "track_pull must be 60 bins over [-6, +6] sigma");
            Expect(h.entries > 0U, "track_pull entries > 0");
          }
        }
        Expect(has_ontrack_q, "expected cluster_charge_ontrack histogram");
        Expect(has_ontrack_1d_q, "expected cluster_charge_1d_ontrack histogram");
        Expect(has_raw_300, "expected cluster_charge_raw_300 histogram");
        Expect(has_track_pull, "expected track_pull histogram");

        // Verify runtime SetProfile() hot-swap between open_sky_bench (rejecting target shadow)
        // and universal field_target (preserving accumulated tracks & recovering SCIENCE_READY).
        QcProfile prof_os{};
        Expect(LoadQcProfile("open_sky_bench", prof_os, err, MUON_QC_CONFIGS_DIR), err);
        prof_os.max_angular_tvd_vs_cos2 = 0.001;
        prof_os.reject_angular_tvd_vs_cos2 = 0.002;
        eng_rst.SetProfile(prof_os);
        const auto rep_os = eng_rst.BuildReport();
        Expect(rep_os.events_evaluated == 300U &&
                   rep_os.usability_status == UsabilityStatus::kRejectUnusable,
               "open_sky_bench must flag severe target angular shadow when forced");

        QcProfile prof_ft{};
        Expect(LoadQcProfile("field_target", prof_ft, err, MUON_QC_CONFIGS_DIR), err);
        eng_rst.SetProfile(prof_ft);
        const auto rep_ft = eng_rst.BuildReport();
        Expect(rep_ft.profile_id == "field_target" && rep_ft.events_evaluated == 300U &&
                   rep_ft.usability_status == UsabilityStatus::kScienceReady,
               "field_target hot-swap must preserve 300 events and recover SCIENCE_READY");

        eng_rst.Reset();
        const auto rep_zero = eng_rst.BuildReport();
        Expect(rep_zero.events_evaluated == 0U && rep_zero.tracks_total == 0U,
               "post-reset counts must be zero");
        Expect(rep_zero.run_id == "run_reset_test" && rep_zero.geometry_epoch_id == 3U,
               "post-reset must preserve run metadata");
        Expect(!rep_zero.findings.empty(),
               "post-reset QcEngine must keep components active (not cleared)");

        eng_rst.Observe(*fr1);
        const auto rep2 = eng_rst.BuildReport();
        Expect(rep2.events_evaluated == 300U && rep2.usability_status == UsabilityStatus::kScienceReady,
               "re-observed post-reset QcEngine must recover SCIENCE_READY");
      }
    }
  }

  // 8. F1/F3 regression: StripHealthQc forensic hot_strips list & LayerRole::kDisabled exclusion.
  {
    std::string err;
    auto base_geom = std::make_shared<muon::conditions::DetectorGeometry>(
        muon::conditions::DetectorGeometry::MakeDefaultShentie());
    auto dis_geom = std::make_shared<muon::conditions::DetectorGeometry>(
        base_geom->WithLayerRoles({}, {0}));
    Expect(dis_geom->HasDisabledLayers() && dis_geom->IsDisabledLayer(0) &&
               !dis_geom->IsDutLayer(0) && !dis_geom->IsTrackerLayer(0) &&
               dis_geom->TrackerLayerCount() == 2U,
           "WithLayerRoles({}, {0}) must mark layer 0 disabled and leave 2 tracker layers");

    BatchSchema s;
    const auto ev_slot = s.DeclareColumn("events", EventHeader::kTypeName);
    const auto hit_slot = s.DeclareColumn("hits", StripHit::kTypeName);
    BatchFrame bf(s);
    auto& evs = bf.MutableColumn<EventHeader>(ev_slot);
    auto& hits = bf.MutableColumn<StripHit>(hit_slot);
    for (std::uint64_t i = 1; i <= 250; ++i) {
      EventHeader eh{};
      eh.event_key = i;
      eh.t0_ns = i * 1000000ULL;
      evs.push_back(eh);
      if (i <= 125) {
        StripHit h{};
        h.event_key = i;
        h.layer = 0;
        h.axis = 'X';
        h.strip = 0;
        hits.push_back(h);
      }
    }
    bf.MarkSlotWritten(ev_slot);
    bf.MarkSlotWritten(hit_slot);

    QcProfile p{};
    p.enabled_components = {"strip_health_qc"};
    p.max_top_strip_occupancy = 0.15;
    p.min_events_qc = 100;

    // With Layer 0 active: hot_strips must report (0, 'X', 0) at 50% occupancy.
    muon::pipeline::ConditionsBundle cb_all{};
    cb_all.geometry = base_geom;
    QcEngine eng_all;
    Expect(eng_all.Configure(p, cb_all, s, err), err);
    eng_all.Observe(bf);
    const auto rep_all = eng_all.BuildReport();
    Expect(!rep_all.hot_strip_ok && rep_all.hot_strips.size() == 1U &&
               rep_all.hot_strips[0].layer == 0 && rep_all.hot_strips[0].axis == 'X' &&
               rep_all.hot_strips[0].strip == 0 && rep_all.hot_strips[0].occupancy >= 0.49,
           "StripHealthQc must list offending hot strip (0, X, 0) in report.hot_strips");
    const std::string j_all = QcReportToJsonString(rep_all, false);
    Expect(j_all.find("\"hot_strips\"") != std::string::npos,
           "QcReport JSON must serialize hot_strips array");

    // With Layer 0 disabled: StripHealthQc must ignore Layer 0 hot strips.
    muon::pipeline::ConditionsBundle cb_dis{};
    cb_dis.geometry = dis_geom;
    QcEngine eng_dis;
    Expect(eng_dis.Configure(p, cb_dis, s, err), err);
    eng_dis.Observe(bf);
    const auto rep_dis = eng_dis.BuildReport();
    Expect(rep_dis.hot_strip_ok && rep_dis.hot_strips.empty() &&
               rep_dis.top_strip_occupancy == 0.0,
           "Disabled Layer 0 must be ignored by StripHealthQc");
  }

  if (g_failures > 0) {
    std::cerr << g_failures << " test failure(s)\n";
    return EXIT_FAILURE;
  }
  std::cout << "qc_engine_test PASSED\n";
  return EXIT_SUCCESS;
}
