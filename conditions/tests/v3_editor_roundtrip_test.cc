#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include <unistd.h>

#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/document.hh"
#include "muon/conditions/v3/inspector_editor.hh"
#include "muon/conditions/v3/provider.hh"
#include "muon/conditions/v3/registry.hh"
#include "muon/conditions/v3/store.hh"

using namespace muon::conditions::v3;

namespace {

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

void WriteFile(const std::filesystem::path& p, const std::string& content) {
  std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
  REQUIRE(ofs.is_open());
  ofs << content;
  REQUIRE(ofs.good());
}

}  // namespace

TEST_CASE("Full ConditionsEditor roundtrip: InitStore -> Checkout -> Branch -> Revert+Put -> Plan -> ApplyOverlay -> Diff -> Promote -> RevertPromotion",
          "[v3][editor][roundtrip]") {
  RegisterBuiltinConditionTypes();
  TempDirGuard tmp("v3_editor_roundtrip");

  const std::string pkg_dir =
      (std::filesystem::path(MUON_CORE_CONFIGS_DIR) / "conditions" / "shentie").string();
  const std::string db_path = (tmp.path / "conditions.db").string();
  const std::string checkout_dir = (tmp.path / "checkout").string();
  const std::string overlay_path = (tmp.path / "trial.cond.db").string();
  std::string err;

  // 1. InitStore (t = 0 nominal station.* & gas.operating_state seeding)
  REQUIRE(ConditionsEditor::InitStore(db_path, pkg_dir, "shentie-test-1", "J. Zhang", err));

  {
    std::unique_ptr<SqliteConditionsStoreV3> ro_store;
    REQUIRE(SqliteConditionsStoreV3::OpenReadOnly(db_path, ro_store, err));
    std::optional<EffectiveWindow> att_w;
    REQUIRE(ro_store->Resolve(StationAttitude::kTypeId, kConditionSetLiveOnline, true, 1000LL,
                              att_w, err));
    REQUIRE(att_w.has_value());
    REQUIRE(att_w->raw_valid_from_ns == 0);
    std::optional<EffectiveWindow> gas_w;
    REQUIRE(ro_store->Resolve(GasOperatingState::kTypeId, kConditionSetLiveOnline, true, 1000LL,
                              gas_w, err));
    REQUIRE(gas_w.has_value());

    // 2. Checkout to human-editable .cond.toml + .cond.ecsv + starter patch.toml
    REQUIRE(ConditionsEditor::Checkout(*ro_store, kConditionSetLiveOnline, 1000LL, checkout_dir,
                                       err));
    REQUIRE(std::filesystem::is_regular_file(std::filesystem::path(checkout_dir) /
                                             "payloads/planar.alignment.cond.toml"));
    REQUIRE(std::filesystem::is_regular_file(std::filesystem::path(checkout_dir) /
                                             "payloads/planar.channel_map.cond.ecsv"));
    REQUIRE(std::filesystem::is_regular_file(std::filesystem::path(checkout_dir) / "patch.toml"));
  }

  // 3. Direct BranchTimeline + PutWindow + RevertRange roundtrip (Backfill o Revert == Identity)
  {
    std::unique_ptr<SqliteConditionsStoreV3> rw_store;
    REQUIRE(SqliteConditionsStoreV3::OpenWriter(db_path, rw_store, err));
    REQUIRE(ConditionsEditor::BranchTimeline(*rw_store, StationExtrinsics::kTypeId,
                                             "survey_scratch", kTimelineReconciled, 1000LL, err));

    ConditionDocument ext_doc;
    ConditionMeta meta{};
    meta.author = "J. Zhang";
    meta.created_utc = "2026-12-22T00:00:00Z";
    meta.detector_model = "shentie";
    meta.pedigree = "SURVEY";
    const std::string ext_params = R"({
      "parent_frame_id": "site_metric",
      "child_frame_id": "detector_local",
      "site_origin_id": "shentie_ring100",
      "position_source": "static_survey",
      "t_m": [1.0, 2.0, -35.0],
      "q_xyzw": [0.0, 0.0, 0.0, 1.0],
      "cov_6x6": [0,0,0,0,0,0, 0,0,0,0,0,0, 0,0,0,0,0,0, 0,0,0,0,0,0, 0,0,0,0,0,0, 0,0,0,0,0,0]
    })";
    REQUIRE(ConditionDocument::FromJsonTreeString(
        StationExtrinsics::kTypeId, "station.extrinsics.v1", meta, std::nullopt, ext_params,
        ext_doc, err));

    const std::int64_t t_a = 1777593600000000000LL;  // 2026-05-01T00:00:00Z
    const std::int64_t t_b = 1777680000000000000LL;  // 2026-05-02T00:00:00Z
    REQUIRE(ConditionsEditor::PutWindow(*rw_store, StationExtrinsics::kTypeId, "survey_scratch",
                                        t_a, t_b, ext_doc, 2U, "J. Zhang", "test put", err));
    REQUIRE(ConditionsEditor::RevertRange(*rw_store, StationExtrinsics::kTypeId, "survey_scratch",
                                          t_a, t_b, "J. Zhang", "test revert", err));

    std::optional<EffectiveWindow> res_after;
    REQUIRE(rw_store->Resolve(StationExtrinsics::kTypeId, "survey_scratch", false, t_a + 1000LL,
                              res_after, err));
    REQUIRE(res_after.has_value());
    REQUIRE(res_after->timeline == kTimelineOnline);
  }

  // 4. Write edited alignment payload + patch.toml -> Parse -> PlanPatch -> ApplyOverlay -> DiffConditionSets -> Promote -> RevertPromotion
  const std::filesystem::path edited_align = std::filesystem::path(checkout_dir) / "align_v2.cond.toml";
  WriteFile(edited_align, R"toml(
format = "muon.condition.v1"
condition_type = "planar.alignment"
schema_id = "planar.alignment.v1"

[meta]
author = "J. Zhang"
created_utc = "2026-12-22T01:00:00Z"
detector_model = "shentie"
pedigree = "CALIBRATED"
label = "align-v2"

[calibration]
[calibration.inputs]
source_runs = []
[calibration.inputs.upstream_conditions]

[calibration.method]
solver = "MillepedeAligner"
core_git_sha = "dev0000"
[calibration.method.solver_params]
iterations = 4

[calibration.diagnostics]
quality_grade = "PASS"
residual_warnings = []
rms_residual_after_mm = 0.085

[params]
[[params.chambers]]
chamber_id = 0
dx_mm = 0.0
dy_mm = 0.0
dz_mm = 0.0
dtheta_x_rad = 0.0
dtheta_y_rad = 0.0
dphi_z_rad = 0.0

[[params.chambers]]
chamber_id = 1
dx_mm = 0.25
dy_mm = -0.15
dz_mm = 0.0
dtheta_x_rad = 0.0
dtheta_y_rad = 0.0
dphi_z_rad = 0.0005

[[params.chambers]]
chamber_id = 2
dx_mm = 0.0
dy_mm = 0.0
dz_mm = 0.0
dtheta_x_rad = 0.0
dtheta_y_rad = 0.0
dphi_z_rad = 0.0
)toml");

  const std::string patch_toml = R"toml(
[patch]
station_id = "shentie-test-1"
author = "J. Zhang"
reason = "Promote calibrated chamber 1 alignment"

[[timelines]]
name = "calib_study_2026"
condition_type = "planar.alignment"
parent_timeline = "online"
copy_from = "reconciled"

[[edits]]
op = "put_window"
condition_type = "planar.alignment"
timeline = "calib_study_2026"
valid_from = "2026-05-01T00:00:00Z"
valid_to = "2026-05-08T00:00:00Z"
payload_path = "./align_v2.cond.toml"
epoch_id = 2

[condition_set]
name = "SHENTIE_V2"
base_set = "LIVE_ONLINE"
lock_on_promote = true
description = "Curated May alignment set"

[condition_set.members]
"planar.alignment" = "calib_study_2026"
)toml";

  ConditionsPatchSpec patch;
  REQUIRE(ParseConditionsPatchToml(patch_toml, patch, err));

  {
    std::unique_ptr<SqliteConditionsStoreV3> ro_base;
    REQUIRE(SqliteConditionsStoreV3::OpenReadOnly(db_path, ro_base, err));
    std::shared_ptr<const IConditionsStore> base_shared(std::move(ro_base));

    PatchPlanReport plan_report;
    REQUIRE(ConditionsEditor::PlanPatch(*base_shared, patch, checkout_dir, plan_report, err));
    REQUIRE(plan_report.valid);
    REQUIRE(plan_report.planned_diffs.size() == 1U);

    // ApplyOverlay creates isolated single-file trial.cond.db (unlocked Condition Set)
    REQUIRE(ConditionsEditor::ApplyOverlay(*base_shared, patch, checkout_dir, overlay_path, err));

    std::unique_ptr<SqliteConditionsStoreV3> ro_ovl;
    REQUIRE(SqliteConditionsStoreV3::OpenReadOnly(overlay_path, ro_ovl, err));
    ConditionSetRecord ovl_cs;
    REQUIRE(ro_ovl->GetConditionSet("SHENTIE_V2", ovl_cs, err));
    REQUIRE_FALSE(ovl_cs.locked);
    std::shared_ptr<const IConditionsStore> ovl_shared(std::move(ro_ovl));

    // QuerySwimlanes with overlay_store sees the candidate window
    ConditionsInspector inspector(base_shared);
    const std::int64_t t_start = 1777593600000000000LL;
    const std::int64_t t_end = 1778198400000000000LL;
    std::vector<SwimlaneSeries> lanes;
    REQUIRE(inspector.QuerySwimlanes({PlanarAlignment::kTypeId}, "SHENTIE_V2", t_start, t_end,
                                     100U, lanes, err, ovl_shared));
    REQUIRE(lanes.size() == 1U);
    REQUIRE(lanes[0].spans.size() == 1U);
    REQUIRE(lanes[0].spans[0].epoch_id == 2U);
  }

  // 5. Promote (Gate 4 check + locked Condition Set) -> DiffConditionSets -> RevertPromotion
  const std::string qc_sha(64U, 'a');
  std::string promo_id;
  {
    std::unique_ptr<SqliteConditionsStoreV3> rw_store;
    REQUIRE(SqliteConditionsStoreV3::OpenWriter(db_path, rw_store, err));

    // Gate 4 must reject empty qc_evidence_sha256 when forced_manual == false
    std::string bad_promo_id;
    REQUIRE_FALSE(ConditionsEditor::Promote(*rw_store, patch, checkout_dir, "", false, bad_promo_id,
                                            err));

    // Valid promotion succeeds and locks SHENTIE_V2
    REQUIRE(ConditionsEditor::Promote(*rw_store, patch, checkout_dir, qc_sha, false, promo_id,
                                      err));
    REQUIRE(promo_id.size() >= 16U);

    ConditionSetRecord cs_locked;
    REQUIRE(rw_store->GetConditionSet("SHENTIE_V2", cs_locked, err));
    REQUIRE(cs_locked.locked);
    REQUIRE_FALSE(cs_locked.cuts.empty());
  }

  {
    std::unique_ptr<SqliteConditionsStoreV3> ro_store;
    REQUIRE(SqliteConditionsStoreV3::OpenReadOnly(db_path, ro_store, err));
    std::shared_ptr<const IConditionsStore> shared_ro(std::move(ro_store));
    ConditionsInspector inspector(shared_ro);

    const std::int64_t t_start = 1777593600000000000LL;
    const std::int64_t t_end = 1778198400000000000LL;
    std::vector<SetDiffSpanEntry> set_diffs;
    DiffQueryOpts dopts{};
    REQUIRE(inspector.DiffConditionSets("LIVE_ONLINE", "SHENTIE_V2", t_start, t_end, dopts,
                                          set_diffs, err));
    REQUIRE(set_diffs.size() == 1U);
    REQUIRE(set_diffs[0].condition_type == PlanarAlignment::kTypeId);
    REQUIRE(set_diffs[0].semantic_diff.has_value());
    REQUIRE(set_diffs[0].semantic_diff->total_changes >= 1U);
  }

  // RevertPromotion appends tombstones and restores online baseline on calib_study_2026
  std::string revert_id;
  {
    std::unique_ptr<SqliteConditionsStoreV3> rw_store;
    REQUIRE(SqliteConditionsStoreV3::OpenWriter(db_path, rw_store, err));
    REQUIRE(ConditionsEditor::RevertPromotion(*rw_store, promo_id, "J. Zhang",
                                              "Revert test promotion", revert_id, err));
    REQUIRE(revert_id.size() >= 16U);

    std::optional<EffectiveWindow> after_rev;
    REQUIRE(rw_store->Resolve(PlanarAlignment::kTypeId, "calib_study_2026", false,
                              1777600000000000000LL, after_rev, err));
    REQUIRE(after_rev.has_value());
    REQUIRE(after_rev->timeline == kTimelineOnline);
    REQUIRE(after_rev->epoch_id == 1U);
  }
}

TEST_CASE("InitStore rejects channel_map referencing non-existent chamber or channel",
          "[v3][editor][genesis_validation]") {
  RegisterBuiltinConditionTypes();
  TempDirGuard tmp("v3_init_bad_pkg");
  const std::filesystem::path bad_pkg = tmp.path / "bad_pkg";
  std::filesystem::create_directories(bad_pkg);

  WriteFile(bad_pkg / "condition_package.toml", R"toml(
[package]
package_id = "bad_pkg"
detector_model = "test"

[generator.planar]
z_chambers_mm = [0.0]
variants = ["1.6x256"]
wiring = [
  { adm = 0, chips = [0, 1], chamber = 0, view = "X", polarity = "direct" },
  { adm = 0, chips = [2, 3], chamber = 0, view = "Y", polarity = "direct" },
]

[[payloads]]
condition_type = "planar.channel_map"
file = "bad_cmap.cond.ecsv"
)toml");

  WriteFile(bad_pkg / "bad_cmap.cond.ecsv", R"csv(# %ECSV 1.0
# ---
# {
#   "datatype": [
#     {"name": "adm", "datatype": "uint8"},
#     {"name": "chip", "datatype": "uint8"},
#     {"name": "ch", "datatype": "uint8"},
#     {"name": "mux_idx", "datatype": "uint8"},
#     {"name": "connected", "datatype": "bool"},
#     {"name": "chamber", "datatype": "int8"},
#     {"name": "view", "datatype": "string"},
#     {"name": "channel_idx", "datatype": "int16"}
#   ],
#   "meta": {
#     "format": "muon.condition.v1",
#     "condition_type": "planar.channel_map",
#     "schema_id": "planar.channel_map.v1",
#     "meta": {
#       "author": "test",
#       "created_utc": "2026-12-22T00:00:00Z",
#       "detector_model": "test",
#       "pedigree": "COMMISSIONED"
#     },
#     "params": {
#       "adm_count": 1,
#       "chips_per_adm_list": [6],
#       "channels_per_chip": 128,
#       "adc_fc_per_lsb": [0.004758]
#     }
#   }
# }
adm,chip,ch,mux_idx,connected,chamber,view,channel_idx
0,0,0,0,true,9,X,0
)csv");

  std::string err;
  REQUIRE_FALSE(ConditionsEditor::InitStore((tmp.path / "bad.cond.db").string(), bad_pkg.string(),
                                            "bad-station", "test", err));
}

TEST_CASE("P2-2: PlanPatch and ApplyOverlay confine payload_path to patch_base_dir when requested",
          "[v3][editor][security][p2_2]") {
  TempDirGuard tmp("v3_editor_p2_2");
  const std::string pkg_dir =
      (std::filesystem::path(MUON_CORE_CONFIGS_DIR) / "conditions" / "shentie").string();
  const std::string db_path = (tmp.path / "base.cond.db").string();
  std::string err;
  REQUIRE(ConditionsEditor::InitStore(db_path, pkg_dir, "shentie-sec", "tester", err));

  std::unique_ptr<SqliteConditionsStoreV3> base_ro;
  REQUIRE(SqliteConditionsStoreV3::OpenReadOnly(db_path, base_ro, err));

  const std::filesystem::path base_dir = tmp.path / "patch_ws";
  std::filesystem::create_directories(base_dir);
  const std::filesystem::path outside = tmp.path / "outside.cond.toml";
  WriteFile(outside, R"(format = "muon.condition.v1"
condition_type = "gas.operating_state"
schema_id = "gas.operating_state.v1"
[meta]
author = "tester"
created_utc = "2026-12-22T08:00:00Z"
detector_model = "shentie"
pedigree = "CALIBRATED"
[params]
box_temp_c = 25.0
box_humidity_rh = 30.0
ambient_baro_kpa = 101.325
box_gauge_kpa = 0.0
gas_mode = "continuous"
effective_flow_in_sccm = 50.0
effective_flow_out_sccm = 50.0
gas_protection_state = "normal"
chamber_mesh_hv_v = [880.0, 880.0, 880.0]
chamber_mesh_current_na = [10.0, 10.0, 10.0]
drift_hv_v = 1200.0
hv_state = "on"
)");

  ConditionsPatchSpec patch_rel_escape{};
  patch_rel_escape.station_id = "shentie-sec";
  patch_rel_escape.author = "rpc";
  patch_rel_escape.reason = "traversal test";
  patch_rel_escape.edits.push_back(
      {"put_window", "gas.operating_state", "reconciled", "2026-12-22T09:00:00Z", "inf",
       "../outside.cond.toml", 1U, "escape"});

  PatchPlanReport rep{};
  // Default (confine=false) allows CLI relative paths cleanly.
  REQUIRE(ConditionsEditor::PlanPatch(*base_ro, patch_rel_escape, base_dir.string(), rep, err,
                                      /*confine_payload_paths_to_base_dir=*/false));
  REQUIRE(rep.valid);

  // Confined (confine=true) MUST reject ../ traversal AND absolute paths!
  REQUIRE_FALSE(ConditionsEditor::PlanPatch(*base_ro, patch_rel_escape, base_dir.string(), rep, err,
                                            /*confine_payload_paths_to_base_dir=*/true));
  REQUIRE_FALSE(rep.valid);
  REQUIRE_FALSE(ConditionsEditor::ApplyOverlay(
      *base_ro, patch_rel_escape, base_dir.string(), (tmp.path / "ovl_bad1.db").string(), err,
      /*confine_payload_paths_to_base_dir=*/true));

  ConditionsPatchSpec patch_abs = patch_rel_escape;
  patch_abs.edits[0].payload_path = outside.string();
  REQUIRE_FALSE(ConditionsEditor::ApplyOverlay(
      *base_ro, patch_abs, base_dir.string(), (tmp.path / "ovl_bad2.db").string(), err,
      /*confine_payload_paths_to_base_dir=*/true));

  // Valid in-dir relative path passes even when confined!
  WriteFile(base_dir / "inside.cond.toml", [&]() {
    std::ifstream ifs(outside);
    return std::string(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
  }());
  ConditionsPatchSpec patch_ok = patch_rel_escape;
  patch_ok.edits[0].payload_path = "inside.cond.toml";
  REQUIRE(ConditionsEditor::ApplyOverlay(
      *base_ro, patch_ok, base_dir.string(), (tmp.path / "ovl_ok.db").string(), err,
      /*confine_payload_paths_to_base_dir=*/true));
}

TEST_CASE("P1-1: EnsureOverlayTimelineCoW preserves Lamport logical_seq precedence over valid_from_ns",
          "[v3][editor][cow][p1_1]") {
  TempDirGuard tmp("v3_editor_cow_lamport");
  const std::string pkg_dir =
      (std::filesystem::path(MUON_CORE_CONFIGS_DIR) / "conditions" / "shentie").string();
  const std::string db_path = (tmp.path / "cow_lamport.cond.db").string();
  std::string err;
  REQUIRE(ConditionsEditor::InitStore(db_path, pkg_dir, "shentie-cow", "tester", err));

  std::unique_ptr<SqliteConditionsStoreV3> writer;
  REQUIRE(SqliteConditionsStoreV3::OpenWriter(db_path, writer, err));

  const auto gas_codec = ConditionTypeRegistry::Instance().FindCodec(GasOperatingState::kTypeId);
  REQUIRE(gas_codec != nullptr);
  ConditionMeta meta{};
  meta.author = "tester";
  meta.created_utc = "2026-12-22T08:00:00Z";
  meta.detector_model = "shentie";
  meta.pedigree = "CALIBRATED";

  GasOperatingState g_on{};
  g_on.box_temp_c = 20.0;
  g_on.chamber_mesh_hv_v = {880.0, 880.0, 880.0};
  g_on.chamber_mesh_current_na = {10.0, 10.0, 10.0};
  g_on.hv_state = "on";
  ConditionDocument doc_on;
  REQUIRE(gas_codec->Decompile(&g_on, meta, doc_on, err));

  GasOperatingState g_rec = g_on;
  g_rec.box_temp_c = 99.0;
  ConditionDocument doc_rec;
  REQUIRE(gas_codec->Decompile(&g_rec, meta, doc_rec, err));

  const std::int64_t kT50 = 50LL * 1'000'000'000LL;
  const std::int64_t kT100 = 100LL * 1'000'000'000LL;
  const std::int64_t kT125 = 125LL * 1'000'000'000LL;
  const std::int64_t kT150 = 150LL * 1'000'000'000LL;
  const std::int64_t kT200 = 200LL * 1'000'000'000LL;

  std::string sha_on;
  std::uint64_t oseq_on = 0U;
  REQUIRE(writer->AppendStreamWindow(
      GasOperatingState::kTypeId, doc_on, 0, 0, 0, ClockQuality::kOfflineAuthored, 1U, sha_on,
      oseq_on, err));

  // Older PutWindow starting LATER ([100s, 200s)), followed by newer RevertRange starting EARLIER ([50s, 150s)).
  REQUIRE(ConditionsEditor::PutWindow(
      *writer, GasOperatingState::kTypeId, kTimelineReconciled, kT100, kT200, doc_rec, 1U,
      "tester", "bad window", err));
  REQUIRE(ConditionsEditor::RevertRange(
      *writer, GasOperatingState::kTypeId, kTimelineReconciled, kT50, kT150, "tester",
      "revert overlapping start", err));

  std::optional<EffectiveWindow> ew_src;
  REQUIRE(writer->Resolve(GasOperatingState::kTypeId, kTimelineReconciled, false, kT125, ew_src, err));
  REQUIRE(ew_src.has_value());
  REQUIRE(ew_src->payload_sha256 == sha_on);

  // Branch study_cow from reconciled -> must preserve logical_seq precedence (revert > put)!
  REQUIRE(ConditionsEditor::BranchTimeline(
      *writer, GasOperatingState::kTypeId, "study_cow", kTimelineReconciled, 1000LL, err));

  std::optional<EffectiveWindow> ew_cow;
  REQUIRE(writer->Resolve(GasOperatingState::kTypeId, "study_cow", false, kT125, ew_cow, err));
  REQUIRE(ew_cow.has_value());
  REQUIRE(ew_cow->payload_sha256 == sha_on);
}

TEST_CASE("S4 Round 6 P1-4: EnsureOverlayTimelineCoW and PlanPatch reject nonexistent, staged, and 2-hop CoW branches",
          "[v3][editor][s4_round6]") {
  TempDirGuard tmp("v3_editor_r6_p14");
  const std::string pkg_dir =
      (std::filesystem::path(MUON_CORE_CONFIGS_DIR) / "conditions" / "shentie").string();
  const std::string db_path = (tmp.path / "r6_p14.cond.db").string();
  std::string err;
  REQUIRE(ConditionsEditor::InitStore(db_path, pkg_dir, "shentie-cow2", "tester", err));

  std::unique_ptr<SqliteConditionsStoreV3> writer;
  REQUIRE(SqliteConditionsStoreV3::OpenWriter(db_path, writer, err));

  auto has_timeline = [&](std::string_view tl_name) {
    std::vector<TimelineRecord> tls;
    std::string lerr;
    if (!writer->ListTimelines(GasOperatingState::kTypeId, tls, lerr)) return false;
    for (const auto& t : tls) {
      if (t.timeline == tl_name) return true;
    }
    return false;
  };

  // Nonexistent copy_from_timeline -> must fail and NOT create branch!
  REQUIRE_FALSE(ConditionsEditor::BranchTimeline(
      *writer, GasOperatingState::kTypeId, "bad_missing", "does_not_exist", 1000LL, err));
  REQUIRE_FALSE(has_timeline("bad_missing"));

  // Reserved staged copy_from_timeline -> must fail and NOT create branch!
  REQUIRE_FALSE(ConditionsEditor::BranchTimeline(
      *writer, GasOperatingState::kTypeId, "bad_staged", kTimelineStaged, 1000LL, err));
  REQUIRE_FALSE(has_timeline("bad_staged"));

  // 1-hop CoW from canonical `reconciled` -> succeeds.
  REQUIRE(ConditionsEditor::BranchTimeline(
      *writer, GasOperatingState::kTypeId, "hop1", kTimelineReconciled, 1000LL, err));
  REQUIRE(has_timeline("hop1"));

  // 2-hop CoW from `hop1` (already overlay_bounded) -> must fail and NOT create `hop2`!
  REQUIRE_FALSE(ConditionsEditor::BranchTimeline(
      *writer, GasOperatingState::kTypeId, "hop2", "hop1", 2000LL, err));
  REQUIRE_FALSE(has_timeline("hop2"));

  // PlanPatch must also reject 2-hop CoW and nonexistent copy_from.
  ConditionsPatchSpec p_2hop{};
  p_2hop.station_id = "shentie-cow2";
  p_2hop.author = "tester";
  p_2hop.reason = "reject 2-hop";
  p_2hop.timelines.push_back(
      PatchTimelineDecl{"hop2", GasOperatingState::kTypeId, kTimelineOnline, std::string("hop1")});
  PatchPlanReport rep{};
  REQUIRE_FALSE(ConditionsEditor::PlanPatch(*writer, p_2hop, tmp.path.string(), rep, err));

  ConditionsPatchSpec p_miss{};
  p_miss.station_id = "shentie-cow2";
  p_miss.author = "tester";
  p_miss.reason = "reject missing";
  p_miss.timelines.push_back(PatchTimelineDecl{
      "bad_tl", GasOperatingState::kTypeId, kTimelineOnline, std::string("no_such_tl")});
  REQUIRE_FALSE(ConditionsEditor::PlanPatch(*writer, p_miss, tmp.path.string(), rep, err));
}

TEST_CASE("S4 Round 9 F-03: BranchTimeline rejects already-existing timeline and does not duplicate CoW windows",
          "[v3][editor][s4_round9]") {
  TempDirGuard tmp("v3_editor_r9_f03");
  const std::string pkg_dir =
      (std::filesystem::path(MUON_CORE_CONFIGS_DIR) / "conditions" / "shentie").string();
  const std::string db_path = (tmp.path / "r9_f03.cond.db").string();
  std::string err;
  REQUIRE(ConditionsEditor::InitStore(db_path, pkg_dir, "shentie-r9f03", "tester", err));

  std::unique_ptr<SqliteConditionsStoreV3> writer;
  REQUIRE(SqliteConditionsStoreV3::OpenWriter(db_path, writer, err));

  REQUIRE(ConditionsEditor::BranchTimeline(
      *writer, GasOperatingState::kTypeId, "study_dup", kTimelineReconciled, 1000LL, err));

  // Second BranchTimeline with same name MUST return false!
  REQUIRE_FALSE(ConditionsEditor::BranchTimeline(
      *writer, GasOperatingState::kTypeId, "study_dup", kTimelineOnline, 2000LL, err));
}

TEST_CASE("S4 Round 10 P0-1: ExpandPlanarPackage / ExpandPlanarPackageToml confines [[payloads]] file within base_dir",
          "[v3][baseline][security][s4_round10]") {
  TempDirGuard tmp("v3_baseline_r10_p01");
  const std::filesystem::path pkg_dir = tmp.path / "pkg";
  std::filesystem::create_directories(pkg_dir);

  const std::filesystem::path src_geom =
      std::filesystem::path(MUON_CORE_CONFIGS_DIR) / "conditions" / "shentie" /
      "planar.geometry.cond.toml";
  const std::filesystem::path outside_geom = tmp.path / "outside_geom.cond.toml";
  std::filesystem::copy_file(src_geom, outside_geom);

  // Copy valid file inside pkg_dir too for positive control.
  const std::filesystem::path inside_geom = pkg_dir / "planar.geometry.cond.toml";
  std::filesystem::copy_file(outside_geom, inside_geom);

  // Create symlink inside pkg_dir pointing outside pkg_dir.
  const std::filesystem::path sym_geom = pkg_dir / "sym_geom.cond.toml";
  std::filesystem::create_symlink(outside_geom, sym_geom);

  auto make_pkg_toml = [](const std::string& file_entry) {
    return std::string(R"([package]
package_id = "sec-pkg"
detector_model = "shentie"
author = "tester"
[[payloads]]
condition_type = "planar.geometry"
file = ")") + file_entry + "\"\n";
  };

  std::string err;
  std::vector<ConditionDocument> docs;

  // (a) Absolute path outside base_dir -> MUST reject!
  {
    const std::string t_abs = make_pkg_toml(outside_geom.string());
    WriteFile(pkg_dir / "condition_package.toml", t_abs);
    REQUIRE_FALSE(BaselineGenerator::ExpandPlanarPackageToml(t_abs, pkg_dir.string(), docs, err));
    REQUIRE_FALSE(BaselineGenerator::ExpandPlanarPackage(pkg_dir.string(), docs, err));
  }

  // (b) Traversal ../ path escaping base_dir -> MUST reject!
  {
    const std::string t_rel = make_pkg_toml("../outside_geom.cond.toml");
    WriteFile(pkg_dir / "condition_package.toml", t_rel);
    REQUIRE_FALSE(BaselineGenerator::ExpandPlanarPackageToml(t_rel, pkg_dir.string(), docs, err));
    REQUIRE_FALSE(BaselineGenerator::ExpandPlanarPackage(pkg_dir.string(), docs, err));
  }

  // (c) Symlink inside base_dir resolving outside base_dir -> MUST reject!
  {
    const std::string t_sym = make_pkg_toml("sym_geom.cond.toml");
    WriteFile(pkg_dir / "condition_package.toml", t_sym);
    REQUIRE_FALSE(BaselineGenerator::ExpandPlanarPackageToml(t_sym, pkg_dir.string(), docs, err));
    REQUIRE_FALSE(BaselineGenerator::ExpandPlanarPackage(pkg_dir.string(), docs, err));
  }

  // (d) Empty base_dir with [[payloads]] file -> MUST reject!
  {
    const std::string t_in = make_pkg_toml("planar.geometry.cond.toml");
    REQUIRE_FALSE(BaselineGenerator::ExpandPlanarPackageToml(t_in, "", docs, err));
  }

  // (e) Relative file strictly inside base_dir -> MUST succeed!
  {
    const std::string t_ok = make_pkg_toml("planar.geometry.cond.toml");
    WriteFile(pkg_dir / "condition_package.toml", t_ok);
    INFO("positive ExpandPlanarPackageToml err=" << err);
    REQUIRE(BaselineGenerator::ExpandPlanarPackageToml(t_ok, pkg_dir.string(), docs, err));
    REQUIRE(BaselineGenerator::ExpandPlanarPackage(pkg_dir.string(), docs, err));
    REQUIRE(!docs.empty());
  }
}

TEST_CASE("Round 12 P2-1: PutWindowEdit accepts optional reason property in patch manifest",
          "[v3][editor][s4_round12]") {
  const std::string patch_toml = R"(
[patch]
station_id = "shentie-r12"
author = "tester"
reason = "r12 put_window reason schema test"

[[edits]]
op = "put_window"
condition_type = "gas.operating_state"
timeline = "reconciled"
valid_from = "2026-12-23T00:00:00Z"
valid_to = "inf"
payload_path = "payloads/gas.cond.json"
reason = "optional per-edit reason on PutWindowEdit"
)";
  ConditionsPatchSpec spec{};
  std::string err;
  INFO("ParseConditionsPatchToml err=" << err);
  REQUIRE(ParseConditionsPatchToml(patch_toml, spec, err));
  REQUIRE(spec.edits.size() == 1U);
  REQUIRE(spec.edits[0].reason == "optional per-edit reason on PutWindowEdit");
}
