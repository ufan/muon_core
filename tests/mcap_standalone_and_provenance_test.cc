#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#define MCAP_IMPLEMENTATION
#include <mcap/mcap.hpp>

#include <nlohmann/json.hpp>

#include "muon/calibration/calibration_stages.hh"
#include "muon/conditions/schema_validator.hh"
#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/document.hh"
#include "muon/conditions/v3/inspector_editor.hh"
#include "muon/conditions/v3/provider.hh"
#include "muon/conditions/v3/store.hh"
#include "muon/edm/batch_frame.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/column_schema.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/provenance.hh"
#include "muon/edm/readout_edm.hh"
#include "muon/edm/tpc_edm.hh"
#include "muon/io/data_sinks.hh"
#include "muon/io/data_sources.hh"
#include "muon/io/dataset_export.hh"
#include "muon/io/edm_io.hh"
#include "muon/io/mcap_io.hh"

#if defined(MUON_WITH_ROOT) && MUON_WITH_ROOT
#include <TFile.h>
#include <TH1D.h>
#include <TNamed.h>
#include <TTree.h>
#endif

#if defined(MUON_WITH_ARROW) && MUON_WITH_ARROW
#include <arrow/api.h>
#include <arrow/io/file.h>
#include <arrow/util/key_value_metadata.h>
#include <parquet/arrow/reader.h>
#endif
#include "muon/monitoring/monitoring_stages.hh"
#include "muon/pipeline/pipeline_compiler.hh"
#include "muon/pipeline/stage_registry.hh"
#include "muon/preprocess/preprocess_stages.hh"
#include "muon/recon/recon_stages.hh"

namespace {

namespace fs = std::filesystem;
namespace v3 = muon::conditions::v3;
using namespace muon::edm;
using namespace muon::pipeline;
using namespace muon::io;

void RegisterAll() {
  RegisterBuiltinEdmColumns();
  v3::RegisterBuiltinConditionTypes();
  muon::preprocess::RegisterPreprocessStages();
  muon::recon::RegisterReconStages();
  muon::calibration::RegisterCalibrationStages();
  muon::monitoring::RegisterMonitoringStages();
}

std::string MakeScratchDir(const char* name) {
  const auto p = fs::temp_directory_path() /
                 (std::string("muon_v3_mcap_prov_") + name + "_" +
                  std::to_string(static_cast<long>(::getpid())));
  std::error_code ec;
  fs::remove_all(p, ec);
  fs::create_directories(p, ec);
  return p.string();
}

class CollectTracksSink final : public IDataSink {
 public:
  std::string_view Name() const noexcept override { return "CollectTracksSink"; }
  bool Open(const BatchSchema& s, std::string&) override {
    tr_slot_ = s.FindSlot("tracks.world");
    if (tr_slot_ == kInvalidSlotId) tr_slot_ = s.FindSlot("tracks");
    return tr_slot_ != kInvalidSlotId;
  }
  bool Consume(const BatchFrame& f, std::string&) override {
    if (f.SlotWritten(tr_slot_)) {
      const auto& col = f.ConstColumn<Track>(tr_slot_);
      tracks.insert(tracks.end(), col.rows().begin(), col.rows().end());
    }
    return true;
  }
  bool Close(std::string&) override { return true; }

  SlotId tr_slot_{kInvalidSlotId};
  std::vector<Track> tracks;
};

}  // namespace

TEST_CASE("V3 MCAP standalone :memory: hydration, pack-standalone & 4-layer provenance",
          "[v3][mcap][provenance]") {
  RegisterAll();
  const std::string scratch = MakeScratchDir("main");
  const std::string f2_dat = std::string(MUON_CORE_FIXTURES_DIR) + "/f2_cosmic_t0.dat";
  const std::string t1_toml = std::string(MUON_CORE_TOPOLOGIES_DIR) + "/T1_standard_muon.toml";
  const std::string shentie_pkg = std::string(MUON_CORE_CONDITIONS_DIR) + "/shentie";
  const std::string nankeda_pkg = std::string(MUON_CORE_CONDITIONS_DIR) + "/nankeda";

  std::string err;

  // 1. Seed a standalone v3 DB and pack it into an MCAP (`pack-standalone`).
  const std::string db_path = scratch + "/station.cond.db";
  const std::string zst_path = scratch + "/conditions.cond.db.zst";
  const std::string raw_mcap = scratch + "/raw.mcap";
  const std::string standalone_mcap = scratch + "/standalone.mcap";

  REQUIRE(v3::ConditionsEditor::InitStore(
      db_path, shentie_pkg, "standalone-mcap-station", "v3-test", err));
  {
    std::unique_ptr<v3::SqliteConditionsStoreV3> ro;
    REQUIRE(v3::SqliteConditionsStoreV3::OpenReadOnly(db_path, ro, err));
    REQUIRE(ro->ExportZstdBundleToFile(zst_path, err));
  }

  REQUIRE(ConvertDatToMcap(f2_dat, raw_mcap, "standalone-run", 64U, err, 1781409600000000000ULL));

  const auto pack_t0 = std::chrono::steady_clock::now();
  REQUIRE(PackStandaloneMcap(raw_mcap, zst_path, standalone_mcap, err));
  const double pack_ms =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - pack_t0).count();
  INFO("PackStandaloneMcap elapsed_ms=" << pack_ms);
  REQUIRE(pack_ms < 250.0);  // Well under interactive/batch ceiling (typically < 10 ms)

  McapInspectSummary minsp;
  REQUIRE(InspectMcapFile(standalone_mcap, minsp, err));
  REQUIRE(minsp.has_conditions_bundle);
  REQUIRE(minsp.conditions_bundle_bytes > 0U);

  // 2. Compile & run `standalone.mcap` WITHOUT --db or --conditions-package:
  //    PipelineCompiler hydrates `:memory:` directly from embedded `muon.conditions_bundle`!
  const std::string out_edm = scratch + "/out.edm";
  const std::string out_jsonl = scratch + "/out.jsonl";
  const std::string out_mcap = scratch + "/out_prod.mcap";
  std::string pipe_provenance_json;
  {
    PipelineConfig cfg;
    REQUIRE(LoadPipelineConfigFromToml(t1_toml, cfg, err));
    // Clear TOML default package source to force pure MCAP `:memory:` hydration.
    cfg.conditions.binding = v3::ConditionsBindingConfig{};
    cfg.sources[0].kind = "mcap";
    cfg.sources[0].path = standalone_mcap;

    CompileOptions copts{};
    auto msrc = std::make_shared<McapFileSource>(standalone_mcap, 64U);
    copts.preattached_sources["primary"] = msrc;

    std::unique_ptr<CompiledPipeline> pipe;
    REQUIRE(PipelineCompiler::Compile(cfg, copts, pipe, err));
    REQUIRE(pipe->conditions_receipt().entries.size() >= 8U);
    bool saw_mcap_bundle_src = false;
    for (const auto& re : pipe->conditions_receipt().entries) {
      if (re.condition_type == "planar.channel_map" &&
          re.authority_status == v3::AuthorityStatus::kAuthoritativeStore &&
          re.source_target.empty() && !re.payload_sha256s.empty()) {
        saw_mcap_bundle_src = true;
      }
    }
    REQUIRE(saw_mcap_bundle_src);

    auto sink_tr = std::make_shared<CollectTracksSink>();
    REQUIRE(pipe->AttachSink("default", sink_tr, err));
    REQUIRE(pipe->Run(err));
    REQUIRE(sink_tr->tracks.size() >= 7U);
    pipe_provenance_json = pipe->provenance_json();
    REQUIRE(!pipe_provenance_json.empty());
  }

  // Emit `.edm`, `.jsonl`, `.mcap` with embedded provenance and validate against Draft 2020-12 schema!
  auto run_to_sink = [&](const std::shared_ptr<IDataSink>& sink) {
    PipelineConfig cfg;
    REQUIRE(LoadPipelineConfigFromToml(t1_toml, cfg, err));
    cfg.conditions.binding = v3::ConditionsBindingConfig{};
    cfg.sources[0].kind = "mcap";
    cfg.sources[0].path = standalone_mcap;
    CompileOptions copts{};
    copts.preattached_sources["primary"] = std::make_shared<McapFileSource>(standalone_mcap, 64U);
    std::unique_ptr<CompiledPipeline> pipe;
    REQUIRE(PipelineCompiler::Compile(cfg, copts, pipe, err));
    REQUIRE(pipe->AttachSink("default", sink, err));
    REQUIRE(pipe->Run(err));
    REQUIRE(!pipe->provenance_json().empty());
  };

  run_to_sink(std::make_shared<EdmBinarySink>(out_edm));
  run_to_sink(std::make_shared<JsonlSummarySink>(out_jsonl));
  run_to_sink(std::make_shared<McapFileSink>(out_mcap, "standalone-run"));

  muon::conditions::SchemaValidator schema_val("");
  // Validate `.edm` provenance trailer
  {
    EdmInspectSummary einsp;
    REQUIRE(InspectEdmFile(out_edm, einsp, err));
    REQUIRE(einsp.has_provenance);
    REQUIRE(schema_val.ValidateJsonString("conditions_provenance.schema.json", einsp.provenance_json, err));
    const auto pj = nlohmann::json::parse(einsp.provenance_json);
    REQUIRE(pj["schema"] == "muon.provenance.v1");
    REQUIRE(pj.contains("layers"));
    REQUIRE(pj["layers"].contains("L0_acquisition"));
    REQUIRE(pj["layers"].contains("L1_preprocess"));
    REQUIRE(pj["layers"].contains("L2_recon"));
  }
  // Validate `.mcap` provenance attachment
  {
    McapInspectSummary oinsp;
    REQUIRE(InspectMcapFile(out_mcap, oinsp, err));
    REQUIRE(!oinsp.provenance_json.empty());
    REQUIRE(schema_val.ValidateJsonString("conditions_provenance.schema.json", oinsp.provenance_json, err));
  }
  // Validate `.jsonl` provenance tail record
  {
    std::ifstream jfs(out_jsonl);
    std::string last_line, line;
    while (std::getline(jfs, line)) {
      if (!line.empty()) last_line = line;
    }
    const auto lj = nlohmann::json::parse(last_line);
    REQUIRE(lj["record_type"] == "muon.provenance.v1");
    REQUIRE(schema_val.ValidateJsonString(
        "conditions_provenance.schema.json", lj["provenance"].dump(), err));
  }

  // 3. `--from` .edm provenance continuity guard!
  {
    const std::string ckpt_edm = scratch + "/ckpt_eb.edm";
    {
      PipelineConfig cfg;
      REQUIRE(LoadPipelineConfigFromToml(t1_toml, cfg, err));
      cfg.conditions.binding = v3::ConditionsBindingConfig{};
      cfg.conditions.binding.package_dir = shentie_pkg;
      cfg.sources[0].path = f2_dat;
      CompileOptions copts{};
      copts.until_stage = "event_builder";
      std::unique_ptr<CompiledPipeline> pipe;
      REQUIRE(PipelineCompiler::Compile(cfg, copts, pipe, err));
      auto edm_sink = std::make_shared<EdmBinarySink>(ckpt_edm);
      edm_sink->SetProvenanceJson(pipe->provenance_json());
      REQUIRE(pipe->AttachSink("default", std::move(edm_sink), err));
      REQUIRE(pipe->AttachSource("primary", std::make_shared<RawDatFileSource>(f2_dat, 64U), err));
      REQUIRE(pipe->Run(err));
    }

    // Resume with DIFFERENT geometry/package (nankeda != shentie) MUST fail without override!
    PipelineConfig res_cfg;
    REQUIRE(LoadPipelineConfigFromToml(t1_toml, res_cfg, err));
    res_cfg.conditions.binding = v3::ConditionsBindingConfig{};
    res_cfg.conditions.binding.package_dir = nankeda_pkg;
    res_cfg.sources[0].kind = "edm";
    res_cfg.sources[0].path = ckpt_edm;

    CompileOptions bad_opts{};
    bad_opts.from_stage = "spacepoint_builder";
    bad_opts.resume_source = std::make_shared<EdmFileSource>(ckpt_edm);
    bad_opts.preattached_sources["primary"] = bad_opts.resume_source;
    bad_opts.allow_provenance_mismatch = false;

    std::unique_ptr<CompiledPipeline> bad_pipe;
    REQUIRE(!PipelineCompiler::Compile(res_cfg, bad_opts, bad_pipe, err));
    REQUIRE(err.find("provenance") != std::string::npos);

    // Explicitly passing allow_provenance_mismatch = true permits override.
    CompileOptions ok_opts{};
    ok_opts.from_stage = "spacepoint_builder";
    ok_opts.resume_source = std::make_shared<EdmFileSource>(ckpt_edm);
    ok_opts.preattached_sources["primary"] = ok_opts.resume_source;
    ok_opts.allow_provenance_mismatch = true;
    ok_opts.override_conditions_binding = v3::ConditionsBindingConfig{};
    ok_opts.override_conditions_binding->package_dir = shentie_pkg;
    std::unique_ptr<CompiledPipeline> ok_pipe;
    INFO("ok_pipe err=" << err);
    REQUIRE(PipelineCompiler::Compile(res_cfg, ok_opts, ok_pipe, err));
  }

  // 4. `--pre-iov-grace-s` strict fail-fast default vs `CLAMPED_FORWARD`.
  {
    const std::string late_db = scratch + "/late.cond.db";
    const std::int64_t t_iov = 1781409700000000000LL;
    const std::int64_t t_query = t_iov - 5000000000LL;  // 5s BEFORE IOV starts
    std::vector<v3::ConditionDocument> docs;
    REQUIRE(v3::BaselineGenerator::ExpandPlanarPackage(shentie_pkg, docs, err));

    v3::StationMetaRecord sm{};
    sm.station_id = "grace-station";
    sm.db_instance_uuid = "grace0123456789abcdef0123456789";
    sm.created_utc_ns = t_iov;
    std::unique_ptr<v3::SqliteConditionsStoreV3> writer;
    REQUIRE(v3::SqliteConditionsStoreV3::CreateEmptyWriter(late_db, sm, writer, err));
    v3::ConditionSetRecord cs_live{};
    cs_live.condition_set = v3::kConditionSetLiveOnline;
    cs_live.locked = false;
    cs_live.description = "Live online";
    cs_live.created_utc_ns = t_iov;
    cs_live.author = "grace-test";
    for (const auto& d : docs) {
      const auto codec = v3::ConditionTypeRegistry::Instance().FindCodec(d.condition_type());
      REQUIRE(codec != nullptr);
      REQUIRE(writer->EnsureTypeRegistered(codec->Traits(), codec->Traits().schema_json, t_iov, err));
      REQUIRE(writer->EnsureTimeline(
          {d.condition_type(), v3::kTimelineOnline, std::nullopt, "since_stream", "", t_iov}, err));
      std::string sha;
      const auto fmt = (d.repr_kind() == v3::ConditionReprKind::kArrowTable)
                           ? v3::PayloadFormat::kArrowZst
                           : v3::PayloadFormat::kJsonZst;
      REQUIRE(writer->PutPayload(d, fmt, t_iov, sha, err));
      v3::WindowInsertSpec ws{};
      ws.condition_type = d.condition_type();
      ws.timeline = v3::kTimelineOnline;
      ws.valid_from_ns = t_iov;
      ws.epoch_id = 1U;
      ws.payload_sha256 = sha;
      ws.clock_quality = v3::ClockQuality::kOfflineAuthored;
      ws.committed_utc_ns = t_iov;
      ws.author = "grace-test";
      std::uint64_t oseq = 0, lseq = 0;
      REQUIRE(writer->InsertWindow(ws, oseq, lseq, err));
      cs_live.members[d.condition_type()] = v3::kTimelineOnline;
    }
    REQUIRE(writer->UpsertConditionSet(cs_live, false, err));
    writer.reset();

    v3::ConditionsBindingConfig bind{};
    bind.db_path = late_db;
    bind.spec.defaults.condition_set = v3::kConditionSetLiveOnline;
    bind.spec.defaults.missing_policy = v3::MissingPolicy::kFailFastProduction;

    std::unique_ptr<v3::ConditionsProvider> prov;
    REQUIRE(v3::ConditionsProvider::Open(bind, prov, err));

    std::shared_ptr<const v3::ConditionsSlice> s_fail;
    REQUIRE(!prov->AcquireSlice(t_query, s_fail, err, /*pre_iov_grace_s=*/0.0));

    std::shared_ptr<const v3::ConditionsSlice> s_ok;
    INFO("AcquireSlice grace err=" << err);
    REQUIRE(prov->AcquireSlice(t_query, s_ok, err, /*pre_iov_grace_s=*/10.0));
    REQUIRE(s_ok != nullptr);
    REQUIRE(s_ok->pre_iov_clamp_status == v3::PreIovClampStatus::kClampedForward);
  }

  std::error_code ec;
  fs::remove_all(scratch, ec);
}

#ifdef MUON_PIPE_BIN
TEST_CASE("muon-pipe CLI export/inspect Arrow provenance and --conditions-package override",
          "[v3][cli][arrow][provenance]") {
  RegisterAll();
  const std::string scratch = MakeScratchDir("cli_arrow_override");
  const std::string dat_path = std::string(MUON_CORE_FIXTURES_DIR) + "/f2_cosmic_t0.dat";
  const std::string topo_path = std::string(MUON_CORE_TOPOLOGIES_DIR) + "/T1_standard_muon.toml";
  const std::string only150_pkg = std::string(MUON_CORE_CONDITIONS_DIR) + "/150only";
  const std::string shentie_pkg = std::string(MUON_CORE_CONDITIONS_DIR) + "/shentie";
  const std::string arrow_out = scratch + "/tracks.arrow";

  auto run_cmd = [](const std::string& cmd, std::string& stdout_str) -> int {
    stdout_str.clear();
    FILE* pipe = ::popen(cmd.c_str(), "r");
    if (!pipe) return -1;
    char buf[4096];
    while (std::fgets(buf, sizeof(buf), pipe) != nullptr) {
      stdout_str += buf;
    }
    const int rc = ::pclose(pipe);
    return WIFEXITED(rc) ? WEXITSTATUS(rc) : -1;
  };

  // 1. Export Arrow IPC file & inspect it via muon-pipe inspect.
  nlohmann::json j_def;
  {
    std::string out_exp;
    const std::string cmd_exp = std::string(MUON_PIPE_BIN) + " export -i \"" + dat_path +
                                "\" -c \"" + topo_path + "\" -o \"" + arrow_out + "\"";
    const int rc_exp = run_cmd(cmd_exp, out_exp);
    INFO("export stdout:\n" << out_exp);
    REQUIRE(rc_exp == 0);
    REQUIRE(fs::exists(arrow_out));
    j_def = nlohmann::json::parse(out_exp);

    std::string out_insp;
    const std::string cmd_insp =
        std::string(MUON_PIPE_BIN) + " inspect \"" + arrow_out + "\"";
    const int rc_insp = run_cmd(cmd_insp, out_insp);
    INFO("inspect stdout:\n" << out_insp);
    REQUIRE(rc_insp == 0);

    const auto insp_j = nlohmann::json::parse(out_insp);
    REQUIRE(insp_j.value("format", "") == "arrow");
    REQUIRE(insp_j.value("row_count", 0ULL) > 0ULL);
    REQUIRE(insp_j.contains("columns"));
    REQUIRE(insp_j["columns"].size() == 21U);
    REQUIRE(insp_j.contains("provenance"));
    REQUIRE(insp_j["provenance"].is_object());
    REQUIRE(insp_j["provenance"].value("schema", "") == "muon.provenance.v1");

    muon::conditions::SchemaValidator prov_val("");
    std::string verr;
    INFO("schema verr=" << verr);
    REQUIRE(prov_val.ValidateJsonString(
        "conditions_provenance.schema.json", insp_j["provenance"].dump(), verr));
  }

  // 2. --conditions-package 150only must override T1_standard_muon.toml's [conditions.sources.base] (shentie).
  {
    auto pkg_geom_sha = [&](const std::string& pkg_dir) {
      std::string err;
      v3::ConditionsBindingConfig bind{};
      bind.package_dir = pkg_dir;
      std::unique_ptr<v3::ConditionsProvider> prov;
      REQUIRE(v3::ConditionsProvider::Open(bind, prov, err));
      std::shared_ptr<const v3::ConditionsSlice> slice;
      REQUIRE(prov->AcquireSlice(1781409700000000000LL, slice, err));
      for (const auto& e : slice->receipt.entries) {
        if (e.condition_type == "planar.geometry" && !e.payload_sha256s.empty()) {
          return e.payload_sha256s[0];
        }
      }
      return std::string{};
    };
    const std::string expected_shentie_sha = pkg_geom_sha(shentie_pkg);
    const std::string expected_150_sha = pkg_geom_sha(only150_pkg);
    REQUIRE(!expected_shentie_sha.empty());
    REQUIRE(!expected_150_sha.empty());
    REQUIRE(expected_shentie_sha != expected_150_sha);

    const std::string arrow_150 = scratch + "/tracks_150.arrow";
    std::string out_ovr;
    const int rc_ovr = run_cmd(std::string(MUON_PIPE_BIN) + " export -i \"" + dat_path +
                                   "\" -c \"" + topo_path + "\" --conditions-package \"" +
                                   only150_pkg + "\" -o \"" + arrow_150 + "\"",
                               out_ovr);
    INFO("override export stdout:\n" << out_ovr);
    REQUIRE(rc_ovr == 0);
    const auto j_ovr = nlohmann::json::parse(out_ovr);

    auto receipt_geom_sha = [](const nlohmann::json& rj) {
      for (const auto& e : rj.at("entries")) {
        if (e.value("condition_type", "") == "planar.geometry" &&
            !e["payload_sha256s"].empty()) {
          return e["payload_sha256s"][0].get<std::string>();
        }
      }
      return std::string{};
    };
    const std::string got_def_sha = receipt_geom_sha(j_def["conditions_receipt"]);
    const std::string got_ovr_sha = receipt_geom_sha(j_ovr["conditions_receipt"]);
    REQUIRE(got_def_sha == expected_shentie_sha);
    REQUIRE(got_ovr_sha == expected_150_sha);
    REQUIRE(got_ovr_sha != got_def_sha);
  }

  // 3. `conditions init --tier` help, `--pre-iov-grace-s` on `--explain`, and repeatable `--overlay`.
  {
    std::string out_help;
    REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " conditions init --help", out_help) == 0);
    REQUIRE(out_help.find("standalone|appliance|fleet_edge|fleet_center|candidate_overlay|portable_bundle") !=
            std::string::npos);

    const std::string base_db = scratch + "/cond_base.db";
    const std::string ovl1_db = scratch + "/cond_ovl1.db";
    const std::string ovl2_db = scratch + "/cond_ovl2.db";
    const std::int64_t kT0 = 100LL * 1'000'000'000LL;
    const std::int64_t kTPre = 90LL * 1'000'000'000LL;
    std::string err;

    const auto gas_codec =
        v3::ConditionTypeRegistry::Instance().FindCodec(v3::GasOperatingState::kTypeId);
    REQUIRE(gas_codec != nullptr);
    auto seed_gas_db = [&](const std::string& dbp, double temp_c, std::string& sha_out) {
      v3::ConditionMeta m{};
      m.author = "CliTester";
      m.created_utc = "2026-12-22T08:00:00Z";
      m.detector_model = "mm-planar-3c6v-400";
      m.pedigree = "CALIBRATED";
      v3::GasOperatingState g{};
      g.box_temp_c = temp_c;
      g.ambient_baro_kpa = 101.2;
      g.chamber_mesh_hv_v = {530.0};
      g.chamber_mesh_current_na = {10.0};
      g.hv_state = "on";
      v3::ConditionDocument doc;
      REQUIRE(gas_codec->Decompile(&g, m, doc, err));

      v3::StationMetaRecord sm{};
      sm.station_id = "cli-ovl-station";
      sm.db_instance_uuid = dbp;
      sm.created_utc_ns = kT0;
      std::unique_ptr<v3::SqliteConditionsStoreV3> w;
      REQUIRE(v3::SqliteConditionsStoreV3::CreateEmptyWriter(dbp, sm, w, err));
      REQUIRE(w->EnsureTypeRegistered(gas_codec->Traits(), gas_codec->Traits().schema_json, kT0, err));
      REQUIRE(w->EnsureTimeline(
          {v3::GasOperatingState::kTypeId, v3::kTimelineOnline, std::nullopt, "since_stream", "", kT0},
          err));
      REQUIRE(w->PutPayload(doc, v3::PayloadFormat::kJsonZst, kT0, sha_out, err));
      v3::WindowInsertSpec ws{};
      ws.condition_type = v3::GasOperatingState::kTypeId;
      ws.timeline = v3::kTimelineOnline;
      ws.valid_from_ns = kT0;
      ws.payload_sha256 = sha_out;
      ws.clock_quality = v3::ClockQuality::kOfflineAuthored;
      ws.committed_utc_ns = kT0;
      ws.author = "cli-ovl-test";
      std::uint64_t os = 0, ls = 0;
      REQUIRE(w->InsertWindow(ws, os, ls, err));
      v3::ConditionSetRecord cs{};
      cs.condition_set = v3::kConditionSetLiveOnline;
      cs.members[v3::GasOperatingState::kTypeId] = v3::kTimelineOnline;
      cs.created_utc_ns = kT0;
      cs.author = "cli-ovl-test";
      REQUIRE(w->UpsertConditionSet(cs, false, err));
    };

    std::string sha_base, sha_ovl1, sha_ovl2;
    seed_gas_db(base_db, 20.0, sha_base);
    seed_gas_db(ovl1_db, 25.0, sha_ovl1);
    seed_gas_db(ovl2_db, 30.0, sha_ovl2);

    std::string out_exp_grace;
    const int rc_grace = run_cmd(
        std::string(MUON_PIPE_BIN) + " conditions inspect --db \"" + base_db + "\" --overlay \"" +
            ovl1_db + "\" --overlay \"" + ovl2_db + "\" --condition-set LIVE_ONLINE --explain" +
            " --at-utc " + std::to_string(kTPre) + " --pre-iov-grace-s 30.0",
        out_exp_grace);
    INFO("inspect --explain grace stdout:\n" << out_exp_grace);
    REQUIRE(rc_grace == 0);
    const auto j_grace = nlohmann::json::parse(out_exp_grace);
    REQUIRE(j_grace.value("pre_iov_clamp_status", "") == "CLAMPED_FORWARD");
    REQUIRE(j_grace["entries"].size() == 1U);
    REQUIRE(j_grace["entries"][0]["payload_sha256s"][0] == sha_ovl2);

    std::string out_tl;
    const int rc_tl = run_cmd(
        std::string(MUON_PIPE_BIN) + " conditions inspect --db \"" + base_db + "\" --overlay \"" +
            ovl1_db + "\" --overlay \"" + ovl2_db + "\" --condition-set LIVE_ONLINE --timeline" +
            " --from-utc " + std::to_string(kT0) + " --to-utc " +
            std::to_string(kT0 + 1'000'000'000LL),
        out_tl);
    INFO("inspect --timeline stdout:\n" << out_tl);
    REQUIRE(rc_tl == 0);
    const auto j_tl = nlohmann::json::parse(out_tl);
    REQUIRE(j_tl["series"].size() == 1U);
    REQUIRE(j_tl["series"][0]["spans"].size() == 1U);
    REQUIRE(j_tl["series"][0]["spans"][0]["payload_sha256"] == sha_ovl2);
  }

  // 4. P1-1: `muon-pipe run --mount-rotation 0,30,0` must emit schema-valid station.extrinsics
  //    (exit 0) and actually rotate world-frame tracks.
  {
    const std::string base_jsonl = scratch + "/tracks_norot.jsonl";
    const std::string rot_jsonl = scratch + "/tracks_rot0300.jsonl";
    std::string out_base, out_rot;
    const int rc_base =
        run_cmd(std::string(MUON_PIPE_BIN) + " run --config \"" + topo_path + "\" --input \"" +
                    dat_path + "\" --output \"" + base_jsonl + "\"",
                out_base);
    INFO("base run stdout:\n" << out_base);
    REQUIRE(rc_base == 0);

    const int rc_rot =
        run_cmd(std::string(MUON_PIPE_BIN) + " run --config \"" + topo_path + "\" --input \"" +
                    dat_path + "\" --output \"" + rot_jsonl + "\" --mount-rotation 0,30,0",
                out_rot);
    INFO("mount-rotation run stdout:\n" << out_rot);
    REQUIRE(rc_rot == 0);

    auto read_first_world_track = [](const std::string& p, double& kx_out,
                                       double& theta_out) -> bool {
      std::ifstream ifs(p);
      std::string line;
      while (std::getline(ifs, line)) {
        if (line.empty()) continue;
        const auto j = nlohmann::json::parse(line, nullptr, false);
        if (j.contains("columns") && j["columns"].contains("tracks.world") &&
            j["columns"]["tracks.world"].contains("rows") &&
            j["columns"]["tracks.world"]["rows"].is_array() &&
            !j["columns"]["tracks.world"]["rows"].empty()) {
          const auto& tr = j["columns"]["tracks.world"]["rows"][0];
          kx_out = tr.value("kx", 0.0);
          theta_out = tr.value("theta_deg", 0.0);
          return true;
        }
      }
      return false;
    };
    double kx0 = 0.0, th0 = 0.0, kx_r = 0.0, th_r = 0.0;
    REQUIRE(read_first_world_track(base_jsonl, kx0, th0));
    REQUIRE(read_first_world_track(rot_jsonl, kx_r, th_r));
    REQUIRE(std::abs(kx_r - kx0) + std::abs(th_r - th0) > 1e-3);
  }

  // 5. Round 7 P1-5: `muon-pipe conditions pack --mode seed` writes DDL-valid activation_policy
  //    and produces an importable .cond.db.zst bundle.
  {
    const std::string seed_src_db = scratch + "/seed_src.cond.db";
    const std::string seed_dst_db = scratch + "/seed_dst.cond.db";
    const std::string seed_bundle = scratch + "/seed.cond.db.zst";
    const auto gas_codec =
        v3::ConditionTypeRegistry::Instance().FindCodec(v3::GasOperatingState::kTypeId);
    REQUIRE(gas_codec != nullptr);
    std::string err;
    v3::ConditionMeta m{};
    m.author = "SeedTester";
    m.created_utc = "2026-12-22T08:00:00Z";
    m.detector_model = "mm-planar-3c6v-400";
    m.pedigree = "CALIBRATED";
    v3::GasOperatingState g{};
    g.box_temp_c = 22.5;
    g.ambient_baro_kpa = 101.2;
    g.chamber_mesh_hv_v = {530.0};
    g.chamber_mesh_current_na = {10.0};
    g.hv_state = "on";
    v3::ConditionDocument doc;
    REQUIRE(gas_codec->Decompile(&g, m, doc, err));

    v3::StationMetaRecord sm{};
    sm.station_id = "seed-station";
    sm.db_instance_uuid = "seed-src-uuid-000001";
    std::unique_ptr<v3::SqliteConditionsStoreV3> w;
    REQUIRE(v3::SqliteConditionsStoreV3::CreateEmptyWriter(seed_src_db, sm, w, err));
    REQUIRE(w->EnsureTypeRegistered(gas_codec->Traits(), gas_codec->Traits().schema_json, 0, err));
    REQUIRE(w->EnsureTimeline(
        {v3::GasOperatingState::kTypeId, v3::kTimelineOnline, std::nullopt, "since_stream", "", 0},
        err));
    std::string sha;
    std::uint64_t os = 0, ls = 0;
    REQUIRE(w->PutPayload(doc, v3::PayloadFormat::kJsonZst, 0, sha, err));
    REQUIRE(w->InsertWindow(
        {v3::GasOperatingState::kTypeId, v3::kTimelineOnline, 0, std::nullopt, false, false, 1U,
         sha, std::nullopt, std::nullopt, 0, v3::ClockQuality::kOfflineAuthored, 0, "", "", "t",
         "{}"},
        os, ls, err));
    w->Close();

    std::string out_pack;
    const int rc_pack =
        run_cmd(std::string(MUON_PIPE_BIN) + " conditions pack --mode seed --db \"" +
                    seed_src_db + "\" --out \"" + seed_bundle +
                    "\" --station-id seed-station",
                out_pack);
    INFO("pack --mode seed stdout:\n" << out_pack);
    REQUIRE(rc_pack == 0);
    REQUIRE(fs::exists(seed_bundle));

    std::ifstream bfs(seed_bundle, std::ios::binary);
    const std::string zbytes((std::istreambuf_iterator<char>(bfs)),
                             std::istreambuf_iterator<char>());
    v3::StationMetaRecord dm = sm;
    dm.db_instance_uuid = "seed-dst-uuid-000002";
    std::unique_ptr<v3::SqliteConditionsStoreV3> dw;
    REQUIRE(v3::SqliteConditionsStoreV3::CreateEmptyWriter(seed_dst_db, dm, dw, err));
    REQUIRE(dw->AttachAndMergeBundleZstd(zbytes, err));

    // 6. Round 8 F-05: `conditions pack --mode upgrade|seed` CLI validation
    {
      std::string out_bad;
      const std::string bad_bundle = scratch + "/bad_pack.cond.db.zst";
      // Missing --station-id on --mode upgrade
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " conditions pack --mode upgrade --db \"" +
                          seed_src_db + "\" --bundle-seq 2 --out \"" + bad_bundle + "\"",
                      out_bad) != 0);
      // Missing --bundle-seq on --mode upgrade
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " conditions pack --mode upgrade --db \"" +
                          seed_src_db + "\" --station-id seed-station --out \"" + bad_bundle +
                          "\"",
                      out_bad) != 0);
      // Non-positive --bundle-seq 0 on --mode upgrade
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " conditions pack --mode upgrade --db \"" +
                          seed_src_db +
                          "\" --station-id seed-station --bundle-seq 0 --out \"" + bad_bundle +
                          "\"",
                      out_bad) != 0);
      // Missing --station-id on --mode seed
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " conditions pack --mode seed --db \"" +
                          seed_src_db + "\" --out \"" + bad_bundle + "\"",
                      out_bad) != 0);
      // Valid --mode upgrade with --station-id and --bundle-seq 2 succeeds
      const std::string ok_upg = scratch + "/ok_upg.cond.db.zst";
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " conditions pack --mode upgrade --db \"" +
                          seed_src_db +
                          "\" --station-id seed-station --bundle-seq 2 --out \"" + ok_upg + "\"",
                      out_bad) == 0);
      REQUIRE(fs::exists(ok_upg));
    }
  }

  // 7. Round 8 F-06: Explicit `--mount-rotation ""` rejected cleanly on `run` and `qc`
  {
    const std::string pkg_shentie = std::string(MUON_CORE_CONDITIONS_DIR) + "/shentie";
    std::string out_bad;
    REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " run --config \"" + topo_path + "\" --input \"" +
                        dat_path + "\" --conditions-package \"" + pkg_shentie +
                        "\" --mount-rotation \"\"",
                    out_bad) != 0);
    REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " qc -c \"" + topo_path + "\" -r \"" + dat_path +
                        "\" --conditions-package \"" + pkg_shentie +
                        "\" --mount-rotation \"\"",
                    out_bad) != 0);

    // 8. Round 9 F-04: Reject trailing/empty comma tokens & non-finite numbers in --mount-rotation / publish-pose
    for (const char* bad_rot : {"0,0,0,", "0,,30", ",0,30,0", "0,0,", "nan,0,0"}) {
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " run --config \"" + topo_path +
                          "\" --input \"" + dat_path + "\" --conditions-package \"" +
                          pkg_shentie + "\" --mount-rotation \"" + bad_rot + "\"",
                      out_bad) != 0);
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " qc -c \"" + topo_path + "\" -r \"" +
                          dat_path + "\" --conditions-package \"" + pkg_shentie +
                          "\" --mount-rotation \"" + bad_rot + "\"",
                      out_bad) != 0);
    }
    const std::string bad_pose_out = scratch + "/bad_pose.cond.toml";
    for (const char* bad_vec : {"0,0,0,", "nan,0,0", "inf,0,0"}) {
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " publish-pose --mount-rotation \"" + bad_vec +
                          "\" -o \"" + bad_pose_out + "\"",
                      out_bad) != 0);
    }
  }

  // 9. Round 11 P1: `muon-pipe conditions inspect --explain` fails non-zero on unknown source aliases
  {
    const std::string r11_db = scratch + "/r11_inspect.cond.db";
    const auto gas_codec =
        v3::ConditionTypeRegistry::Instance().FindCodec(v3::GasOperatingState::kTypeId);
    REQUIRE(gas_codec != nullptr);
    std::string err;
    v3::ConditionMeta m{};
    m.author = "R11Tester";
    m.created_utc = "2026-12-23T08:00:00Z";
    m.detector_model = "mm-planar-3c6v-400";
    m.pedigree = "CALIBRATED";
    v3::GasOperatingState g{};
    g.box_temp_c = 22.5;
    g.ambient_baro_kpa = 101.2;
    g.chamber_mesh_hv_v = {530.0};
    g.chamber_mesh_current_na = {10.0};
    g.hv_state = "on";
    v3::ConditionDocument doc;
    REQUIRE(gas_codec->Decompile(&g, m, doc, err));
    v3::StationMetaRecord sm{};
    sm.station_id = "r11-station";
    sm.db_instance_uuid = "r11-inspect-uuid-000001";
    std::unique_ptr<v3::SqliteConditionsStoreV3> w;
    REQUIRE(v3::SqliteConditionsStoreV3::CreateEmptyWriter(r11_db, sm, w, err));
    REQUIRE(w->EnsureTypeRegistered(gas_codec->Traits(), gas_codec->Traits().schema_json, 0, err));
    REQUIRE(w->EnsureTimeline(
        {v3::GasOperatingState::kTypeId, v3::kTimelineOnline, std::nullopt, "since_stream", "", 0},
        err));
    std::string sha;
    std::uint64_t os = 0, ls = 0;
    REQUIRE(w->PutPayload(doc, v3::PayloadFormat::kJsonZst, 0, sha, err));
    REQUIRE(w->InsertWindow(
        {v3::GasOperatingState::kTypeId, v3::kTimelineOnline, 0, std::nullopt, false, false, 1U,
         sha, std::nullopt, std::nullopt, 0, v3::ClockQuality::kOfflineAuthored, 0, "", "", "t",
         "{}"},
        os, ls, err));
    w->Close();

    const std::string bind_bad_rule = scratch + "/bind_bad_rule.toml";
    {
      std::ofstream bf(bind_bad_rule);
      bf << "[conditions.sources.base]\ndb = \"" << r11_db << "\"\n"
         << "[conditions.defaults]\nsource = \"base\"\nset = \"LIVE_ONLINE\"\n"
         << "[conditions.bindings]\n"
         << "\"gas.operating_state\" = { source = \"bogus_cli_src\" }\n";
    }
    const std::string bind_bad_def = scratch + "/bind_bad_def.toml";
    {
      std::ofstream bf(bind_bad_def);
      bf << "[conditions.sources.base]\ndb = \"" << r11_db << "\"\n"
         << "[conditions.defaults]\nsource = \"bogus_default_cli\"\nset = \"LIVE_ONLINE\"\n";
    }
    std::string out_bad;
    REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " conditions inspect --db \"" + r11_db +
                        "\" --bind \"" + bind_bad_rule + "\" --explain --at-utc 1000000000",
                    out_bad) != 0);
    REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " conditions inspect --db \"" + r11_db +
                        "\" --bind \"" + bind_bad_def + "\" --explain --at-utc 1000000000",
                    out_bad) != 0);

    // 10. Round 12 P1-3: `conditions inspect --explain --bind` preserves [conditions.defaults]
    //     set & eval_mode unless explicitly overridden by --condition-set / --eval-mode.
    const std::string bind_r12 = scratch + "/bind_r12_defaults.toml";
    {
      std::ofstream bf(bind_r12);
      bf << "[conditions.sources.base]\ndb = \"" << r11_db << "\"\n"
         << "[conditions.defaults]\nsource = \"base\"\nset = \"LIVE_ONLINE\"\n"
         << "eval_mode = \"bracketed_interp\"\n";
    }
    std::string out_r12;
    const int rc_r12 = run_cmd(std::string(MUON_PIPE_BIN) + " conditions inspect --db \"" + r11_db +
                                   "\" --bind \"" + bind_r12 + "\" --explain --at-utc 1000000000",
                               out_r12);
    INFO("r12 inspect --bind stdout:\n" << out_r12);
    REQUIRE(rc_r12 == 0);
    const auto j_r12 = nlohmann::json::parse(out_r12);
    REQUIRE(j_r12["entries"].is_array());
    REQUIRE(j_r12["entries"].size() == 1U);
    REQUIRE(j_r12["entries"][0]["condition_set_or_timeline"] == "LIVE_ONLINE");
    REQUIRE(j_r12["entries"][0]["eval_mode"] == "bracketed_interp");

    // Explicit CLI overrides must still win over --bind defaults.
    std::string out_ovr;
    const int rc_ovr =
        run_cmd(std::string(MUON_PIPE_BIN) + " conditions inspect --db \"" + r11_db +
                    "\" --bind \"" + bind_r12 +
                    "\" --condition-set LATEST_RECONCILED --eval-mode step_hold --explain "
                    "--at-utc 1000000000",
                out_ovr);
    INFO("r12 inspect --bind override stdout:\n" << out_ovr);
    REQUIRE(rc_ovr == 0);
    const auto j_ovr = nlohmann::json::parse(out_ovr);
    REQUIRE(j_ovr["entries"][0]["condition_set_or_timeline"] == "LATEST_RECONCILED");
    REQUIRE(j_ovr["entries"][0]["eval_mode"] == "step_hold");

    // 11. Round 13 P2-2: `conditions inspect --bind` supplies db_path, defaults, and per-type
    //     source resolution for --timeline, --log, and --explain even when --db is omitted.
    const std::string r13_aux_db = scratch + "/r13_aux.cond.db";
    {
      const auto ctx_codec =
          v3::ConditionTypeRegistry::Instance().FindCodec(v3::StationContext::kTypeId);
      REQUIRE(ctx_codec != nullptr);
      v3::StationContext ctx{};
      ctx.noise_level = "quiet";
      ctx.motion_state = "stationary";
      ctx.regime_label = "R13_AUX_CTX";
      ctx.origin_tier = "commissioned_default";
      v3::ConditionDocument cdoc;
      REQUIRE(ctx_codec->Decompile(&ctx, m, cdoc, err));
      v3::StationMetaRecord am{};
      am.station_id = "r13-aux-station";
      am.db_instance_uuid = "r13-aux-inspect-uuid-001";
      std::unique_ptr<v3::SqliteConditionsStoreV3> aw;
      REQUIRE(v3::SqliteConditionsStoreV3::CreateEmptyWriter(r13_aux_db, am, aw, err));
      REQUIRE(aw->EnsureTypeRegistered(ctx_codec->Traits(), ctx_codec->Traits().schema_json, 0,
                                       err));
      REQUIRE(aw->EnsureTimeline(
          {v3::StationContext::kTypeId, v3::kTimelineOnline, std::nullopt, "since_stream", "", 0},
          err));
      std::string csha;
      REQUIRE(aw->PutPayload(cdoc, v3::PayloadFormat::kJsonZst, 0, csha, err));
      REQUIRE(aw->InsertWindow(
          {v3::StationContext::kTypeId, v3::kTimelineOnline, 0, std::nullopt, false, false, 1U,
           csha, std::nullopt, std::nullopt, 0, v3::ClockQuality::kOfflineAuthored, 0, "", "",
           "t", "{}"},
          os, ls, err));
      aw->Close();
    }
    const std::string bind_r13 = scratch + "/bind_r13_full.toml";
    {
      std::ofstream bf(bind_r13);
      bf << "[conditions.sources.base]\ndb = \"" << r11_db << "\"\n"
         << "[conditions.sources.aux]\ndb = \"" << r13_aux_db << "\"\n"
         << "[conditions.defaults]\nsource = \"base\"\nset = \"LIVE_ONLINE\"\n"
         << "eval_mode = \"bracketed_interp\"\n"
         << "[conditions.bindings.\"station.context\"]\n"
         << "source = \"aux\"\nset = \"LIVE_ONLINE\"\n";
    }

    // --timeline without --db uses --bind sources, defaults.set, and per-type source ("aux")
    std::string out_tl;
    const int rc_tl = run_cmd(std::string(MUON_PIPE_BIN) + " conditions inspect --bind \"" +
                                  bind_r13 + "\" --timeline --from-utc 0 --to-utc 2000000000",
                              out_tl);
    INFO("r13 --timeline stdout:\n" << out_tl);
    REQUIRE(rc_tl == 0);
    const auto j_tl = nlohmann::json::parse(out_tl);
    REQUIRE(j_tl["condition_set"] == "LIVE_ONLINE");
    bool saw_gas = false;
    bool saw_ctx = false;
    for (const auto& s : j_tl["series"]) {
      if (s["condition_type"] == "gas.operating_state" && !s["spans"].empty()) saw_gas = true;
      if (s["condition_type"] == "station.context" && !s["spans"].empty()) saw_ctx = true;
    }
    REQUIRE(saw_gas);
    REQUIRE(saw_ctx);

    // --log without --db succeeds via --bind
    std::string out_log;
    const int rc_log =
        run_cmd(std::string(MUON_PIPE_BIN) + " conditions inspect --bind \"" + bind_r13 + "\" --log",
                out_log);
    INFO("r13 --log stdout:\n" << out_log);
    REQUIRE(rc_log == 0);
    REQUIRE(nlohmann::json::parse(out_log).value("ok", false));

    // --explain without --db succeeds via --bind
    std::string out_exp13;
    const int rc_exp13 = run_cmd(std::string(MUON_PIPE_BIN) + " conditions inspect --bind \"" +
                                     bind_r13 + "\" --explain --at-utc 1000000000",
                                 out_exp13);
    INFO("r13 --explain stdout:\n" << out_exp13);
    REQUIRE(rc_exp13 == 0);
    const auto j_exp13 = nlohmann::json::parse(out_exp13);
    bool exp_saw_ctx_aux = false;
    for (const auto& e : j_exp13["entries"]) {
      if (e["condition_type"] == "station.context" && e["source_target"] == r13_aux_db) {
        exp_saw_ctx_aux = true;
      }
    }
    REQUIRE(exp_saw_ctx_aux);

    // 12. Round 15 P2-1: `conditions inspect --bind` supports `file` sources, per-binding `file = ...`
    //     overrides under `--timeline`, and relative paths resolved against `--bind` TOML parent dir.
    const fs::path p21_dir = fs::path(scratch) / "p21_rel_dir";
    std::error_code p21_ec;
    fs::create_directories(p21_dir, p21_ec);
    const std::string p21_gas_file = (p21_dir / "gas_ovr.cond.toml").string();
    const std::string p21_ctx_file = (p21_dir / "ctx_ovr.cond.toml").string();
    {
      v3::GasOperatingState govr{};
      govr.box_temp_c = 44.5;
      govr.ambient_baro_kpa = 101.2;
      govr.chamber_mesh_hv_v = {530.0};
      govr.chamber_mesh_current_na = {10.0};
      govr.hv_state = "on";
      v3::ConditionDocument gdoc;
      REQUIRE(gas_codec->Decompile(&govr, m, gdoc, err));
      std::string toml_out;
      REQUIRE(v3::FormatCondToml(gdoc, toml_out, err));
      std::ofstream gf(p21_gas_file);
      gf << toml_out;

      const auto ctx_codec =
          v3::ConditionTypeRegistry::Instance().FindCodec(v3::StationContext::kTypeId);
      REQUIRE(ctx_codec != nullptr);
      v3::StationContext covr{};
      covr.noise_level = "quiet";
      covr.motion_state = "stationary";
      covr.regime_label = "P21_FILE_RULE";
      covr.origin_tier = "commissioned_default";
      v3::ConditionDocument cdoc;
      REQUIRE(ctx_codec->Decompile(&covr, m, cdoc, err));
      REQUIRE(v3::FormatCondToml(cdoc, toml_out, err));
      std::ofstream cf(p21_ctx_file);
      cf << toml_out;
    }
    fs::copy_file(r11_db, p21_dir / "local_base.cond.db", fs::copy_options::overwrite_existing, p21_ec);
    const std::string bind_p21 = (p21_dir / "bind_p21.toml").string();
    {
      std::ofstream bf(bind_p21);
      bf << "[conditions.sources.base]\ndb = \"local_base.cond.db\"\n"
         << "[conditions.sources.gas_file]\nfile = \"gas_ovr.cond.toml\"\n"
         << "[conditions.defaults]\nsource = \"base\"\nset = \"LIVE_ONLINE\"\n"
         << "[conditions.bindings.\"gas.operating_state\"]\n"
         << "source = \"gas_file\"\n"
         << "[conditions.bindings.\"station.context\"]\n"
         << "file = \"ctx_ovr.cond.toml\"\n";
    }

    std::string out_p21_exp;
    const int rc_p21_exp = run_cmd(std::string(MUON_PIPE_BIN) + " conditions inspect --bind \"" +
                                       bind_p21 + "\" --explain --at-utc 1000000000",
                                   out_p21_exp);
    INFO("r15 p21 --explain stdout:\n" << out_p21_exp);
    REQUIRE(rc_p21_exp == 0);
    const auto j_p21_exp = nlohmann::json::parse(out_p21_exp);
    bool exp_gas_file = false;
    bool exp_ctx_file = false;
    for (const auto& e : j_p21_exp["entries"]) {
      if (e["condition_type"] == "gas.operating_state" && e["authority_status"] == "EPHEMERAL_OVERRIDE") {
        exp_gas_file = true;
      }
      if (e["condition_type"] == "station.context" && e["authority_status"] == "EPHEMERAL_OVERRIDE") {
        exp_ctx_file = true;
      }
    }
    REQUIRE(exp_gas_file);
    REQUIRE(exp_ctx_file);

    std::string out_p21_tl;
    const int rc_p21_tl = run_cmd(std::string(MUON_PIPE_BIN) + " conditions inspect --bind \"" +
                                      bind_p21 + "\" --timeline --from-utc 0 --to-utc 2000000000",
                                  out_p21_tl);
    INFO("r15 p21 --timeline stdout:\n" << out_p21_tl);
    REQUIRE(rc_p21_tl == 0);
    const auto j_p21_tl = nlohmann::json::parse(out_p21_tl);
    bool tl_gas_file = false;
    bool tl_ctx_file = false;
    for (const auto& s : j_p21_tl["series"]) {
      if (s["condition_type"] == "gas.operating_state" && !s["spans"].empty() &&
          s["spans"][0]["timeline"] == "ephemeral_override") {
        tl_gas_file = true;
      }
      if (s["condition_type"] == "station.context" && !s["spans"].empty() &&
          s["spans"][0]["timeline"] == "ephemeral_override") {
        tl_ctx_file = true;
      }
    }
    REQUIRE(tl_gas_file);
    REQUIRE(tl_ctx_file);

    // 13. Gate 2 P2-1: `conditions inspect --bind <file-only.toml>` in default summary mode
    //     must exit 0 with clean JSON, and `--timeline` must reject condition_type mismatch.
    const std::string bind_file_only = (p21_dir / "bind_file_only.toml").string();
    {
      std::ofstream bf(bind_file_only);
      bf << "[conditions.sources.gas_file]\nfile = \"gas_ovr.cond.toml\"\n"
         << "[conditions.bindings.\"gas.operating_state\"]\n"
         << "source = \"gas_file\"\n"
         << "[conditions.bindings.\"station.context\"]\n"
         << "file = \"ctx_ovr.cond.toml\"\n";
    }
    std::string out_file_only;
    const int rc_file_only =
        run_cmd(std::string(MUON_PIPE_BIN) + " conditions inspect --bind \"" + bind_file_only + "\"",
                out_file_only);
    INFO("gate2 p2-1 file-only summary stdout:\n" << out_file_only);
    REQUIRE(rc_file_only == 0);
    const auto j_file_only = nlohmann::json::parse(out_file_only);
    REQUIRE(j_file_only.value("ok", false));
    REQUIRE(j_file_only.value("command", "") == "conditions inspect");
    REQUIRE(j_file_only["registered_types"].is_array());
    REQUIRE(j_file_only["registered_types"].empty());
    REQUIRE(j_file_only["condition_sets"].is_array());
    REQUIRE(j_file_only["condition_sets"].empty());
    REQUIRE(j_file_only.value("station_id", "nonempty") == "");
    REQUIRE(j_file_only.contains("file_overrides"));
    REQUIRE(j_file_only["file_overrides"].contains("gas.operating_state"));
    REQUIRE(j_file_only["file_overrides"].contains("station.context"));

    const std::string bind_mismatch_custom = (p21_dir / "bind_mismatch_custom.toml").string();
    {
      std::ofstream bf(bind_mismatch_custom);
      bf << "[conditions.sources.base]\ndb = \"local_base.cond.db\"\n"
         << "[conditions.defaults]\nsource = \"base\"\nset = \"LIVE_ONLINE\"\n"
         << "[conditions.bindings.\"custom.mismatched_type\"]\n"
         << "file = \"gas_ovr.cond.toml\"\n";
    }
    std::string out_mismatch_custom;
    const int rc_mismatch_custom = run_cmd(
        std::string(MUON_PIPE_BIN) + " conditions inspect --bind \"" + bind_mismatch_custom +
            "\" --timeline --from-utc 0 --to-utc 2000000000",
        out_mismatch_custom);
    INFO("gate2 p2-1 mismatch custom stdout:\n" << out_mismatch_custom);
    REQUIRE(rc_mismatch_custom != 0);

    const std::string bind_mismatch_reg = (p21_dir / "bind_mismatch_reg.toml").string();
    {
      std::ofstream bf(bind_mismatch_reg);
      bf << "[conditions.sources.base]\ndb = \"local_base.cond.db\"\n"
         << "[conditions.defaults]\nsource = \"base\"\nset = \"LIVE_ONLINE\"\n"
         << "[conditions.bindings.\"station.context\"]\n"
         << "file = \"gas_ovr.cond.toml\"\n";
    }
    std::string out_mismatch_reg;
    const int rc_mismatch_reg = run_cmd(
        std::string(MUON_PIPE_BIN) + " conditions inspect --bind \"" + bind_mismatch_reg +
            "\" --timeline --from-utc 0 --to-utc 2000000000",
        out_mismatch_reg);
    INFO("gate2 p2-1 mismatch reg stdout:\n" << out_mismatch_reg);
    REQUIRE(rc_mismatch_reg != 0);

    // 14. Round 16 P2-1: `ParseConditionsBindingTomlFile` MUST NOT fall back to CWD decoy
    //     when a `--bind`-relative path is missing next to `bind.toml`.
    const fs::path p21_sub = p21_dir / "missing_rel_sub";
    fs::create_directories(p21_sub, p21_ec);
    const std::string bind_decoy = (p21_sub / "bind_decoy.toml").string();
    {
      std::ofstream bf(bind_decoy);
      bf << "[conditions.sources.gas_file]\nfile = \"gas_ovr.cond.toml\"\n"
         << "[conditions.bindings.\"gas.operating_state\"]\n"
         << "source = \"gas_file\"\n";
    }
    std::string out_decoy;
    const int rc_decoy =
        run_cmd("cd \"" + p21_dir.string() + "\" && " + std::string(MUON_PIPE_BIN) +
                    " conditions inspect --bind \"" + bind_decoy +
                    "\" --timeline --from-utc 0 --to-utc 2000000000",
                out_decoy);
    INFO("r16 p2-1 CWD decoy stdout:\n" << out_decoy);
    REQUIRE(rc_decoy != 0);

    // 15. Round 17 P1-1: Canonical package resolution works from any CWD and ignores CWD `./shentie`
    //     decoys across `conditions inspect --bind`, `conditions init --conditions-package`, and
    //     `ConditionsProvider::Open(ParseConditionsBindingTomlFile)`.
    {
      auto pkg_cmap_sha = [&](const std::string& pkg_dir) {
        std::string perr;
        v3::ConditionsBindingConfig bind{};
        bind.package_dir = pkg_dir;
        std::unique_ptr<v3::ConditionsProvider> prov;
        REQUIRE(v3::ConditionsProvider::Open(bind, prov, perr));
        std::shared_ptr<const v3::ConditionsSlice> slice;
        REQUIRE(prov->AcquireSlice(1000000000LL, slice, perr));
        for (const auto& e : slice->receipt.entries) {
          if (e.condition_type == "planar.channel_map" && !e.payload_sha256s.empty()) {
            return e.payload_sha256s[0];
          }
        }
        return std::string{};
      };
      const std::string canon_shentie_cmap = pkg_cmap_sha(shentie_pkg);
      const std::string decoy_150_cmap = pkg_cmap_sha(only150_pkg);
      REQUIRE(!canon_shentie_cmap.empty());
      REQUIRE(!decoy_150_cmap.empty());
      REQUIRE(canon_shentie_cmap != decoy_150_cmap);

      const fs::path unrelated_cwd = fs::path(scratch) / "r17_unrelated_cwd";
      const fs::path decoy_cwd = fs::path(scratch) / "r17_decoy_cwd";
      std::error_code r17_ec;
      fs::create_directories(unrelated_cwd, r17_ec);
      fs::create_directories(decoy_cwd, r17_ec);
      fs::copy(only150_pkg, decoy_cwd / "shentie",
               fs::copy_options::recursive | fs::copy_options::overwrite_existing, r17_ec);
      REQUIRE(!r17_ec);

      for (const fs::path& cwd : {unrelated_cwd, decoy_cwd}) {
        // (a) `conditions inspect --bind <T1_standard_muon.toml> --explain --at-utc 1000000000`
        std::string out_exp17;
        const int rc_exp17 = run_cmd(
            "cd \"" + cwd.string() + "\" && " + std::string(MUON_PIPE_BIN) +
                " conditions inspect --bind \"" + topo_path + "\" --explain --at-utc 1000000000",
            out_exp17);
        INFO("r17 p1-1 explain cwd=" << cwd << " stdout:\n" << out_exp17);
        REQUIRE(rc_exp17 == 0);
        const auto j_exp17 = nlohmann::json::parse(out_exp17);
        std::string got_cmap_sha;
        for (const auto& e : j_exp17["entries"]) {
          if (e["condition_type"] == "planar.channel_map" && !e["payload_sha256s"].empty()) {
            got_cmap_sha = e["payload_sha256s"][0].get<std::string>();
          }
        }
        REQUIRE(got_cmap_sha == canon_shentie_cmap);

        // (b) `conditions inspect --bind <T1_standard_muon.toml>` summary mode
        std::string out_sum17;
        const int rc_sum17 =
            run_cmd("cd \"" + cwd.string() + "\" && " + std::string(MUON_PIPE_BIN) +
                        " conditions inspect --bind \"" + topo_path + "\"",
                    out_sum17);
        INFO("r17 p1-1 summary cwd=" << cwd << " stdout:\n" << out_sum17);
        REQUIRE(rc_sum17 == 0);
        const auto j_sum17 = nlohmann::json::parse(out_sum17);
        REQUIRE(j_sum17.value("ok", false));
        REQUIRE(!j_sum17["registered_types"].empty());
      }

      // (c) `conditions init --db ... --station-id ST1 --conditions-package shentie` from unrelated CWD
      const std::string init_db = (unrelated_cwd / "init_shentie.db").string();
      std::string out_init17;
      const int rc_init17 = run_cmd(
          "cd \"" + unrelated_cwd.string() + "\" && " + std::string(MUON_PIPE_BIN) +
              " conditions init --db \"" + init_db + "\" --station-id ST1 --conditions-package shentie",
          out_init17);
      INFO("r17 p1-1 init stdout:\n" << out_init17);
      REQUIRE(rc_init17 == 0);
      REQUIRE(fs::exists(init_db));

      // (d) `ConditionsProvider::Open(ParseConditionsBindingTomlFile(T1_standard_muon.toml))` from decoy CWD
      struct CwdRestore {
        fs::path orig;
        ~CwdRestore() {
          std::error_code ec;
          fs::current_path(orig, ec);
        }
      } restore{fs::current_path()};
      fs::current_path(decoy_cwd);
      v3::ConditionsBindingConfig t1_cfg{};
      std::string perr;
      REQUIRE(v3::ParseConditionsBindingTomlFile(topo_path, t1_cfg, perr));
      std::unique_ptr<v3::ConditionsProvider> t1_prov;
      INFO("r17 p1-1 provider open err=" << perr);
      REQUIRE(v3::ConditionsProvider::Open(t1_cfg, t1_prov, perr));
      std::shared_ptr<const v3::ConditionsSlice> t1_slice;
      REQUIRE(t1_prov->AcquireSlice(1000000000LL, t1_slice, perr));
      std::string prov_cmap_sha;
      for (const auto& e : t1_slice->receipt.entries) {
        if (e.condition_type == "planar.channel_map" && !e.payload_sha256s.empty()) {
          prov_cmap_sha = e.payload_sha256s[0];
        }
      }
      REQUIRE(prov_cmap_sha == canon_shentie_cmap);

      // 16. Round 17 P2-1: `muon-pipe run --config <cfg_dir/t1_decoy.toml>` referencing missing
      //     `missing_station.db` MUST fail non-zero even when a decoy `missing_station.db` exists in CWD.
      const fs::path cfg_dir = fs::path(scratch) / "r17_cfg_dir";
      fs::create_directories(cfg_dir, r17_ec);
      fs::copy_file(r11_db, decoy_cwd / "missing_station.db",
                    fs::copy_options::overwrite_existing, r17_ec);
      REQUIRE(!r17_ec);
      std::string t1_text;
      {
        std::ifstream t1_ifs(topo_path);
        std::ostringstream t1_oss;
        t1_oss << t1_ifs.rdbuf();
        t1_text = t1_oss.str();
      }
      const auto pkg_pos = t1_text.find("package = \"shentie\"");
      REQUIRE(pkg_pos != std::string::npos);
      t1_text.replace(pkg_pos, std::string("package = \"shentie\"").size(),
                      "db = \"missing_station.db\"");
      const std::string t1_decoy_cfg = (cfg_dir / "t1_decoy.toml").string();
      {
        std::ofstream cf(t1_decoy_cfg);
        cf << t1_text;
      }
      std::string out_run_decoy;
      const int rc_run_decoy = run_cmd(
          "cd \"" + decoy_cwd.string() + "\" && " + std::string(MUON_PIPE_BIN) +
              " run --config \"" + t1_decoy_cfg + "\" --input \"" + dat_path + "\"",
          out_run_decoy);
      INFO("r17 p2-1 run decoy stdout:\n" << out_run_decoy);
      REQUIRE(rc_run_decoy != 0);
    }

    // 17. Round 18 P1-1: `muon-pipe build-thresholds --pedestal <file.cond.ecsv>` preserves
    //     n_samples & statuses so channels do not fail as 2304/2304 missing_pedestal.
    {
      const fs::path golden_ped_dat =
          fs::path(MUON_CORE_CONDITIONS_DIR) / "../../../testdata/golden/fx3-gen1-raw/v1/f1_baseline_shentie.dat";
      std::error_code g_ec;
      const std::string base_dat =
          fs::exists(golden_ped_dat, g_ec)
              ? golden_ped_dat.string()
              : (std::string(MUON_CORE_FIXTURES_DIR) + "/f1_baseline_t0.dat");
      const std::string tz_db = (fs::path(scratch) / "r18_tz.db").string();
      const std::string ped_ecsv = (fs::path(scratch) / "r18_ped.cond.ecsv").string();
      const std::string thr_ecsv = (fs::path(scratch) / "r18_thr.cond.ecsv").string();
      const std::string thr_ovl = (fs::path(scratch) / "r18_thr_ovl.db").string();

      std::string out_init18;
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " conditions init --db \"" + tz_db +
                          "\" --station-id shentie --conditions-package shentie",
                      out_init18) == 0);

      std::string out_ext18;
      const int rc_ext18 = run_cmd(
          std::string(MUON_PIPE_BIN) + " extract --input \"" + base_dat + "\" --db \"" + tz_db +
              "\" -o \"" + ped_ecsv + "\"",
          out_ext18);
      INFO("r18 p1-1 extract stdout:\n" << out_ext18);
      REQUIRE(rc_ext18 == 0);
      REQUIRE(fs::exists(ped_ecsv));

      std::string out_bt18;
      const int rc_bt18 = run_cmd(
          std::string(MUON_PIPE_BIN) + " build-thresholds --pedestal \"" + ped_ecsv +
              "\" --db \"" + tz_db + "\" -o \"" + thr_ecsv + "\" --out-candidate \"" + thr_ovl + "\"",
          out_bt18);
      INFO("r18 p1-1 build-thresholds stdout:\n" << out_bt18);
      REQUIRE(rc_bt18 == 0);
      const auto j_bt18 = nlohmann::json::parse(out_bt18);
      REQUIRE(j_bt18.value("ok", false));
      REQUIRE(j_bt18.value("budget_passed", false));
      REQUIRE(j_bt18.value("channel_count", 0U) > 0U);
      REQUIRE(j_bt18.value("masked_total_count", 999999U) < j_bt18.value("channel_count", 0U));
    }

    // 18. Round 18 P1-2: `McapFileSource::Open` MUST NOT double-apply `/daq/clock_corr` anchors.
    {
      const std::string clk_mcap = (fs::path(scratch) / "r18_clock_corr.mcap").string();
      std::ifstream f2ifs(dat_path, std::ios::binary);
      const std::vector<std::byte> f2_bytes = [&]() {
        std::vector<char> raw((std::istreambuf_iterator<char>(f2ifs)),
                              std::istreambuf_iterator<char>());
        std::vector<std::byte> out(raw.size());
        std::memcpy(out.data(), raw.data(), raw.size());
        return out;
      }();
      REQUIRE(!f2_bytes.empty());

      mcap::McapWriterOptions wopts("mcap.v1");
      wopts.compression = mcap::Compression::None;
      mcap::McapWriter writer;
      REQUIRE(writer.open(clk_mcap, wopts).ok());

      mcap::Schema sc_clk("muon.daq.clock_corr.v1", "jsonschema", "{}");
      writer.addSchema(sc_clk);
      mcap::Channel ch_clk("/daq/clock_corr", "json", sc_clk.id);
      writer.addChannel(ch_clk);

      mcap::Schema sc_raw("muon.daq.raw_bytes.v1", "raw", "");
      writer.addSchema(sc_raw);
      mcap::Channel ch_raw("/daq/raw_frames", "raw", sc_raw.id);
      writer.addChannel(ch_raw);

      const std::string clk_payload =
          R"({"mono_ns":10000000000,"utc_ns":1767225600000000000,"slope":1.0})";
      mcap::Message m_clk;
      m_clk.channelId = ch_clk.id;
      m_clk.sequence = 0U;
      m_clk.logTime = 10000000000ULL;
      m_clk.publishTime = 10000000000ULL;
      m_clk.data = reinterpret_cast<const std::byte*>(clk_payload.data());
      m_clk.dataSize = clk_payload.size();
      REQUIRE(writer.write(m_clk).ok());

      mcap::Message m_raw1;
      m_raw1.channelId = ch_raw.id;
      m_raw1.sequence = 1U;
      m_raw1.logTime = 10000000000ULL;
      m_raw1.publishTime = 10000000000ULL;
      m_raw1.data = f2_bytes.data();
      m_raw1.dataSize = f2_bytes.size();
      REQUIRE(writer.write(m_raw1).ok());

      mcap::Message m_raw2;
      m_raw2.channelId = ch_raw.id;
      m_raw2.sequence = 2U;
      m_raw2.logTime = 15000000000ULL;
      m_raw2.publishTime = 15000000000ULL;
      m_raw2.data = f2_bytes.data();
      m_raw2.dataSize = f2_bytes.size();
      REQUIRE(writer.write(m_raw2).ok());
      writer.close();

      BatchSchema rschema;
      McapFileSource msrc(clk_mcap, 512U);
      std::string merr;
      REQUIRE(msrc.DeclareOutputColumns(rschema, "primary", merr));
      REQUIRE(msrc.Open(rschema, merr));
      const SlotId rslot = rschema.FindSlot("raw.bytes");
      REQUIRE(rslot != kInvalidSlotId);

      BatchFrame bf(rschema);
      std::uint64_t bid = 0, seq = 0, ekey = 0;
      bool eof = false;
      REQUIRE(msrc.NextBatch(bf, bid, seq, ekey, eof, merr));
      REQUIRE_FALSE(eof);
      REQUIRE(bf.timestamp_ns() == 1767225600000000000ULL);
      REQUIRE(bf.ConstColumn<RawBytesSlice>(rslot).rows().size() == 1U);
      const auto& s1 = bf.ConstColumn<RawBytesSlice>(rslot).rows()[0];
      REQUIRE(s1.host_mono_ns == 1767225600000000000ULL);
      REQUIRE(s1.recorded_mono_ns == 1767225600000000000ULL);

      REQUIRE(msrc.NextBatch(bf, bid, seq, ekey, eof, merr));
      REQUIRE_FALSE(eof);
      REQUIRE(bf.timestamp_ns() == 1767225605000000000ULL);
      REQUIRE(bf.ConstColumn<RawBytesSlice>(rslot).rows().size() == 1U);
      const auto& s2 = bf.ConstColumn<RawBytesSlice>(rslot).rows()[0];
      REQUIRE(s2.host_mono_ns == 1767225605000000000ULL);
      REQUIRE(s2.recorded_mono_ns == 1767225605000000000ULL);
      msrc.Close();
    }

    // 19. Round 18 P1-3: `muon-pipe export --input <file.edm>` supports both track-bearing `.edm`
    //     (direct export) and intermediate `--until fx3_framer` `.edm` (resume compile).
    {
      const std::string t1_edm = (fs::path(scratch) / "r18_t1.edm").string();
      const std::string fx3_edm = (fs::path(scratch) / "r18_only_fx3.edm").string();
      const std::string exp_full_csv = (fs::path(scratch) / "r18_exp_full.csv").string();
      const std::string exp_fx3_csv = (fs::path(scratch) / "r18_exp_fx3.csv").string();

      std::string out_run_full;
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " run --config \"" + topo_path + "\" --input \"" +
                          dat_path + "\" --output \"" + t1_edm + "\"",
                      out_run_full) == 0);
      REQUIRE(fs::exists(t1_edm));

      std::string out_exp_full;
      const int rc_exp_full = run_cmd(
          std::string(MUON_PIPE_BIN) + " export --config \"" + topo_path + "\" --input \"" +
              t1_edm + "\" --output \"" + exp_full_csv + "\"",
          out_exp_full);
      INFO("r18 p1-3 export full edm stdout:\n" << out_exp_full);
      REQUIRE(rc_exp_full == 0);
      const auto j_exp_full = nlohmann::json::parse(out_exp_full);
      REQUIRE(j_exp_full.value("ok", false));
      REQUIRE(j_exp_full.value("rows_exported", 0ULL) > 0ULL);

      std::string out_run_fx3;
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " run --config \"" + topo_path + "\" --input \"" +
                          dat_path + "\" --until fx3_framer --output \"" + fx3_edm + "\"",
                      out_run_fx3) == 0);
      REQUIRE(fs::exists(fx3_edm));

      std::string out_exp_fx3;
      const int rc_exp_fx3 = run_cmd(
          std::string(MUON_PIPE_BIN) + " export --config \"" + topo_path + "\" --input \"" +
              fx3_edm + "\" --output \"" + exp_fx3_csv + "\"",
          out_exp_fx3);
      INFO("r18 p1-3 export fx3 edm stdout:\n" << out_exp_fx3);
      REQUIRE(rc_exp_fx3 == 0);
      const auto j_exp_fx3 = nlohmann::json::parse(out_exp_fx3);
      REQUIRE(j_exp_fx3.value("ok", false));
      REQUIRE(j_exp_fx3.value("rows_exported", 0ULL) == j_exp_full.value("rows_exported", 0ULL));
    }

    // 20. Round 18 P2-1: `muon-pipe run --config <parent/sub/run.toml>` referencing
    //     `db = "missing_station.db"` MUST fail even when `parent/missing_station.db` exists.
    {
      const fs::path anc_parent = fs::path(scratch) / "r18_anc_parent";
      const fs::path anc_sub = anc_parent / "sub";
      std::error_code anc_ec;
      fs::create_directories(anc_sub, anc_ec);
      fs::copy_file(r11_db, anc_parent / "missing_station.db",
                    fs::copy_options::overwrite_existing, anc_ec);
      REQUIRE(!anc_ec);
      std::string t1_text;
      {
        std::ifstream t1_ifs(topo_path);
        std::ostringstream t1_oss;
        t1_oss << t1_ifs.rdbuf();
        t1_text = t1_oss.str();
      }
      const auto pkg_pos = t1_text.find("package = \"shentie\"");
      REQUIRE(pkg_pos != std::string::npos);
      t1_text.replace(pkg_pos, std::string("package = \"shentie\"").size(),
                      "db = \"missing_station.db\"");
      const std::string anc_cfg = (anc_sub / "run.toml").string();
      {
        std::ofstream cf(anc_cfg);
        cf << t1_text;
      }
      std::string out_anc;
      const int rc_anc = run_cmd(
          std::string(MUON_PIPE_BIN) + " run --config \"" + anc_cfg + "\" --input \"" + dat_path + "\"",
          out_anc);
      INFO("r18 p2-1 ancestor decoy stdout:\n" << out_anc);
      REQUIRE(rc_anc != 0);
    }

    // 21. Round 19 P1-1: UTC frame.timestamp_ns() vs relative EventHeader::t0_ns MUST NOT mix
    //     in exposure_epochs (neither in PipelineCompiler nor QcEngine).
    {
      const fs::path golden_cos_dat =
          fs::path(MUON_CORE_CONDITIONS_DIR) /
          "../../../testdata/golden/fx3-gen1-raw/v1/f2_cosmic_shentie_3adm.dat";
      std::error_code g_ec;
      const std::string src_cos =
          fs::exists(golden_cos_dat, g_ec) ? golden_cos_dat.string() : dat_path;
      const std::string tz_dat = (fs::path(scratch) / "20260311_1835_run-0.dat").string();
      fs::copy_file(src_cos, tz_dat, fs::copy_options::overwrite_existing, g_ec);
      REQUIRE(!g_ec);

      const std::string tz_edm = (fs::path(scratch) / "r19_tz.edm").string();
      std::string out_tz_run;
      const int rc_tz_run = run_cmd(
          std::string(MUON_PIPE_BIN) + " run --config \"" + topo_path + "\" --input \"" + tz_dat +
              "\" --tz-offset-hours 8 --output \"" + tz_edm + "\"",
          out_tz_run);
      INFO("r19 p1-1 tz run stdout:\n" << out_tz_run);
      REQUIRE(rc_tz_run == 0);

      std::string out_tz_insp;
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " inspect \"" + tz_edm + "\"", out_tz_insp) == 0);
      INFO("r19 p1-1 tz inspect stdout:\n" << out_tz_insp);
      const auto j_tz_insp = nlohmann::json::parse(out_tz_insp);
      REQUIRE(j_tz_insp.contains("provenance"));
      const auto& tz_eps = j_tz_insp["provenance"]["exposure_epochs"];
      REQUIRE(tz_eps.is_array());
      REQUIRE(!tz_eps.empty());
      for (const auto& ep : tz_eps) {
        REQUIRE(ep.value("valid_from_utc_ns", 0LL) >= 1000000000000000000LL);
        REQUIRE(ep.value("valid_live_seconds", 1e9) < 600.0);
      }

      const std::string r19_mcap = (fs::path(scratch) / "r19_utc.mcap").string();
      const std::string r19_mcap_edm = (fs::path(scratch) / "r19_mcap.edm").string();
      std::string merr;
      REQUIRE(ConvertDatToMcap(src_cos, r19_mcap, "r19-mcap-run", 64U, merr, 1781409600000000000ULL));
      std::string out_mcap_run;
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " run --config \"" + topo_path + "\" --input \"" +
                          r19_mcap + "\" --output \"" + r19_mcap_edm + "\"",
                      out_mcap_run) == 0);
      std::string out_mcap_insp;
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " inspect \"" + r19_mcap_edm + "\"",
                      out_mcap_insp) == 0);
      INFO("r19 p1-1 mcap inspect stdout:\n" << out_mcap_insp);
      const auto j_mcap_insp = nlohmann::json::parse(out_mcap_insp);
      const auto& mcap_eps = j_mcap_insp["provenance"]["exposure_epochs"];
      REQUIRE(mcap_eps.is_array());
      REQUIRE(!mcap_eps.empty());
      for (const auto& ep : mcap_eps) {
        REQUIRE(ep.value("valid_from_utc_ns", 0LL) >= 1000000000000000000LL);
        REQUIRE(ep.value("valid_live_seconds", 1e9) < 600.0);
      }
    }

    // 22. Round 19 P1-2: CWD-relative CLI flags (--db, --overlay, --conditions-package, --override)
    //     work when `--config` lives in another directory, plus `inline:{...}` overrides.
    {
      const fs::path r19_cwd = fs::path(scratch) / "r19_cli_cwd";
      std::error_code c_ec;
      fs::create_directories(r19_cwd, c_ec);
      const std::string local_db = (r19_cwd / "local_st.db").string();
      const std::string local_ovl = (r19_cwd / "local_thr.db").string();
      std::string out_init;
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " conditions init --db \"" + local_db +
                          "\" --station-id shentie --conditions-package shentie",
                      out_init) == 0);
      fs::copy_file(local_db, local_ovl, fs::copy_options::overwrite_existing, c_ec);
      fs::copy(shentie_pkg, r19_cwd / "local_pkg",
               fs::copy_options::recursive | fs::copy_options::overwrite_existing, c_ec);
      fs::copy_file(p21_ctx_file, r19_cwd / "ctx.cond.toml",
                    fs::copy_options::overwrite_existing, c_ec);
      REQUIRE(!c_ec);

      std::string out_db_cli;
      const int rc_db_cli = run_cmd(
          "cd \"" + r19_cwd.string() + "\" && " + std::string(MUON_PIPE_BIN) +
              " run --config \"" + topo_path + "\" --input \"" + dat_path +
              "\" --db ./local_st.db --overlay ./local_thr.db --override station.context=./ctx.cond.toml",
          out_db_cli);
      INFO("r19 p1-2 db/overlay/override cwd stdout:\n" << out_db_cli);
      REQUIRE(rc_db_cli == 0);

      std::string out_pkg_cli;
      const int rc_pkg_cli = run_cmd(
          "cd \"" + r19_cwd.string() + "\" && " + std::string(MUON_PIPE_BIN) +
              " run --config \"" + topo_path + "\" --input \"" + dat_path +
              "\" --conditions-package ./local_pkg",
          out_pkg_cli);
      INFO("r19 p1-2 local_pkg cwd stdout:\n" << out_pkg_cli);
      REQUIRE(rc_pkg_cli == 0);

      std::string out_inline_cli;
      const int rc_inline_cli = run_cmd(
          "cd \"" + r19_cwd.string() + "\" && " + std::string(MUON_PIPE_BIN) +
              " run --config \"" + topo_path + "\" --input \"" + dat_path +
              "\" --override 'planar.trigger_logic=inline:{\"trigger_chambers_min\":2,\"fired_strips_min\":1,\"window_ticks\":16,\"deadtime_ticks\":8}'",
          out_inline_cli);
      INFO("r19 p1-2 inline override stdout:\n" << out_inline_cli);
      REQUIRE(rc_inline_cli == 0);
    }

    // 23. Round 19 P1-3: `export --input ckpt_tf.edm` (`tracks`-only) accurately sets
    //     `coordinate_frame=detector`/`pose_source=identity` without flags and resumes
    //     `site_transform` with `frame_id=1` when `--mount-rotation 0,30,0` is given.
    {
      const std::string ckpt_tf = (fs::path(scratch) / "r19_ckpt_tf.edm").string();
      const std::string exp_det_csv = (fs::path(scratch) / "r19_exp_det.csv").string();
      const std::string exp_rot_csv = (fs::path(scratch) / "r19_exp_rot.csv").string();
      std::string out_tf;
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " run --config \"" + topo_path + "\" --input \"" +
                          dat_path + "\" --until track_fitter --output \"" + ckpt_tf + "\"",
                      out_tf) == 0);
      REQUIRE(fs::exists(ckpt_tf));

      std::string out_exp_det;
      const int rc_exp_det = run_cmd(
          std::string(MUON_PIPE_BIN) + " export --config \"" + topo_path + "\" --input \"" +
              ckpt_tf + "\" --output \"" + exp_det_csv + "\"",
          out_exp_det);
      INFO("r19 p1-3 export det stdout:\n" << out_exp_det);
      REQUIRE(rc_exp_det == 0);
      const auto j_exp_det = nlohmann::json::parse(out_exp_det);
      REQUIRE(j_exp_det.value("coordinate_frame", "") == "detector");
      REQUIRE(j_exp_det.value("pose_source", "") == "identity");
      REQUIRE(j_exp_det.value("rows_exported", 0ULL) > 0ULL);

      std::string out_exp_rot;
      const int rc_exp_rot = run_cmd(
          std::string(MUON_PIPE_BIN) + " export --config \"" + topo_path + "\" --input \"" +
              ckpt_tf + "\" --mount-rotation 0,30,0 --output \"" + exp_rot_csv + "\"",
          out_exp_rot);
      INFO("r19 p1-3 export rot stdout:\n" << out_exp_rot);
      REQUIRE(rc_exp_rot == 0);
      const auto j_exp_rot = nlohmann::json::parse(out_exp_rot);
      REQUIRE(j_exp_rot.value("coordinate_frame", "") == "site_world");
      REQUIRE(j_exp_rot.value("rows_exported", 0ULL) == j_exp_det.value("rows_exported", 0ULL));

      auto parse_first_csv_row = [](const std::string& p, int& frame_id_out, double& kx_out) {
        std::ifstream ifs(p);
        std::string hdr, row;
        if (!std::getline(ifs, hdr) || !std::getline(ifs, row)) return false;
        std::vector<std::string> cols;
        std::stringstream ss(row);
        std::string tok;
        while (std::getline(ss, tok, ',')) cols.push_back(tok);
        if (cols.size() < 20U) return false;
        kx_out = std::stod(cols[6]);
        frame_id_out = std::stoi(cols[19]);
        return true;
      };
      int fid_det = -1, fid_rot = -1;
      double kx_det = 0.0, kx_rot = 0.0;
      REQUIRE(parse_first_csv_row(exp_det_csv, fid_det, kx_det));
      REQUIRE(parse_first_csv_row(exp_rot_csv, fid_rot, kx_rot));
      REQUIRE(fid_det == static_cast<int>(kTrackFrameDetector));
      REQUIRE(fid_rot == static_cast<int>(kTrackFrameWorld));
      REQUIRE(std::abs(kx_rot - kx_det) > 1e-3);
    }

    // 24. Round 19 P2-2: `conditions inspect --timeline/--explain --override ...=inline:{...}`
    {
      const std::string inline_json =
          R"({"trigger_chambers_min":2,"fired_strips_min":1,"window_ticks":16,"deadtime_ticks":8})";
      v3::ConditionMeta imeta{};
      imeta.author = "cli_override";
      imeta.created_utc = "2026-01-01T00:00:00Z";
      imeta.detector_model = "override";
      imeta.pedigree = "SYNTHETIC";
      v3::ConditionDocument idoc;
      std::string ierr, expected_sha;
      REQUIRE(v3::ConditionDocument::FromJsonTreeString(
          "planar.trigger_logic", "planar.trigger_logic.v1", imeta, std::nullopt, inline_json,
          idoc, ierr));
      REQUIRE(idoc.ComputeParamsCanonicalSha256(expected_sha, ierr));

      std::string out_tl24;
      const int rc_tl24 = run_cmd(
          std::string(MUON_PIPE_BIN) + " conditions inspect --bind \"" + topo_path +
              "\" --timeline --from-utc 0 --to-utc 2000000000 --override 'planar.trigger_logic=inline:" +
              inline_json + "'",
          out_tl24);
      INFO("r19 p2-2 timeline inline stdout:\n" << out_tl24);
      REQUIRE(rc_tl24 == 0);
      const auto j_tl24 = nlohmann::json::parse(out_tl24);
      bool saw_tl_override = false;
      for (const auto& s : j_tl24["series"]) {
        if (s["condition_type"] == "planar.trigger_logic" && !s["spans"].empty() &&
            s["spans"][0]["timeline"] == "ephemeral_override" &&
            s["spans"][0]["payload_sha256"] == expected_sha) {
          saw_tl_override = true;
        }
      }
      REQUIRE(saw_tl_override);

      std::string out_ex24;
      const int rc_ex24 = run_cmd(
          std::string(MUON_PIPE_BIN) + " conditions inspect --bind \"" + topo_path +
              "\" --explain --at-utc 1000000000 --override 'planar.trigger_logic=inline:" +
              inline_json + "'",
          out_ex24);
      INFO("r19 p2-2 explain inline stdout:\n" << out_ex24);
      REQUIRE(rc_ex24 == 0);
      const auto j_ex24 = nlohmann::json::parse(out_ex24);
      bool saw_ex_override = false;
      for (const auto& e : j_ex24["entries"]) {
        if (e["condition_type"] == "planar.trigger_logic" &&
            e["authority_status"] == "EPHEMERAL_OVERRIDE" &&
            !e["payload_sha256s"].empty() && e["payload_sha256s"][0] == expected_sha) {
          saw_ex_override = true;
        }
      }
      REQUIRE(saw_ex_override);
    }

    // 25. Round 20 P1-1: `align`, `qc --auto-recalibrate`, `recalibrate`, and `tune` preserve
    //     `--config` TOML `[conditions]` when no CLI conditions overrides are passed (and when
    //     partial flags like `--overlay` or `--mount-rotation` are passed).
    {
      const fs::path golden_2026_dir =
          fs::path(MUON_CORE_CONDITIONS_DIR) /
          "../../../testdata/golden/shentie/v1/device_3/20260311_1835";
      const fs::path golden_run226 = golden_2026_dir / "run-226.dat";
      const fs::path golden_base_shentie =
          fs::path(MUON_CORE_CONDITIONS_DIR) /
          "../../../testdata/golden/fx3-gen1-raw/v1/f1_baseline_shentie.dat";
      std::error_code g_ec;
      const fs::path iso_root = fs::path(scratch) / "r20_iso_root";
      const fs::path run_root = iso_root / "run";
      const fs::path cos_dir = run_root / "cosmic";
      const fs::path base_dir = run_root / "baseline";
      const fs::path recal_out_dir = iso_root / "auto_out";
      fs::create_directories(cos_dir, g_ec);
      fs::create_directories(base_dir, g_ec);
      fs::create_directories(recal_out_dir, g_ec);
      if (fs::exists(golden_base_shentie, g_ec)) {
        fs::create_symlink(golden_base_shentie, base_dir / golden_base_shentie.filename(), g_ec);
      }
      std::string cos_dat;
      const bool have_golden_cosmic = fs::exists(golden_run226, g_ec);
      if (have_golden_cosmic) {
        cos_dat = (cos_dir / "run-226.dat").string();
        fs::create_symlink(golden_run226, cos_dir / "run-226.dat", g_ec);
        for (int idx = 0; idx < 6; ++idx) {
          const fs::path seg = golden_2026_dir / ("run-" + std::to_string(220 + idx) + ".dat");
          if (fs::exists(seg, g_ec)) {
            fs::create_symlink(seg, cos_dir / seg.filename(), g_ec);
          }
        }
      } else {
        cos_dat = (cos_dir / "seg_0.dat").string();
        for (int rep = 0; rep < 8; ++rep) {
          fs::copy_file(dat_path, cos_dir / ("seg_" + std::to_string(rep) + ".dat"),
                        fs::copy_options::overwrite_existing, g_ec);
        }
      }
      const std::string al_cand_db = (fs::path(scratch) / "r20_al_cand.db").string();
      const std::string al_rot_cand_db = (fs::path(scratch) / "r20_al_rot_cand.db").string();
      const std::string tune_cand_db = (fs::path(scratch) / "r20_tune_cand.db").string();
      const std::string pose_cand_db = (fs::path(scratch) / "r20_pose_cand.db").string();

      std::string out_align20;
      const int rc_align20 = run_cmd(
          std::string(MUON_PIPE_BIN) + " align --config \"" + topo_path + "\" --input \"" +
              cos_dir.string() + "\" --valid-from-utc-ns 1 --force --out-candidate \"" +
              al_cand_db + "\"",
          out_align20);
      INFO("r20 p1-1 align stdout:\n" << out_align20);
      std::string al_sha;
      if (have_golden_cosmic) {
        REQUIRE(rc_align20 == 0);
        const auto j_align20 = nlohmann::json::parse(out_align20);
        REQUIRE(j_align20.value("ok", false));
        al_sha = j_align20.value("payload_sha256", "");
        REQUIRE(!al_sha.empty());
      } else {
        REQUIRE(out_align20.find("Stage-2 alignment gate failed") != std::string::npos);
        REQUIRE(fs::exists(al_cand_db));
        std::unique_ptr<v3::SqliteConditionsStoreV3> al_ro;
        std::string al_err;
        REQUIRE(v3::SqliteConditionsStoreV3::OpenReadOnly(al_cand_db, al_ro, al_err));
        std::optional<v3::EffectiveWindow> al_ew;
        REQUIRE(al_ro->Resolve("planar.alignment", v3::kConditionSetLatestReconciled, true, 1,
                               al_ew, al_err));
        REQUIRE(al_ew.has_value());
        al_sha = al_ew->payload_sha256;
        REQUIRE(!al_sha.empty());
      }
      REQUIRE(fs::exists(al_cand_db));

      // Partial override (`--mount-rotation` without `--db` / `--conditions-package`) also
      // merges on top of `--config`'s `[conditions]`.
      std::string out_align_rot20;
      const int rc_align_rot20 = run_cmd(
          std::string(MUON_PIPE_BIN) + " align --config \"" + topo_path + "\" --input \"" +
              cos_dir.string() + "\" --mount-rotation 0,5,0 --force --out-candidate \"" +
              al_rot_cand_db + "\"",
          out_align_rot20);
      INFO("r20 p1-1 align partial --mount-rotation stdout:\n" << out_align_rot20);
      if (have_golden_cosmic) {
        REQUIRE(rc_align_rot20 == 0);
        REQUIRE(nlohmann::json::parse(out_align_rot20).value("ok", false));
      } else {
        REQUIRE(out_align_rot20.find("Stage-2 alignment gate failed") != std::string::npos);
      }
      REQUIRE(fs::exists(al_rot_cand_db));

      std::string out_qc_auto20;
      const int rc_qc_auto20 = run_cmd(
          std::string(MUON_PIPE_BIN) + " qc --auto-recalibrate --config \"" + topo_path +
              "\" -r \"" + cos_dir.string() + "\" --max-segments 2 --out-candidate-dir \"" +
              recal_out_dir.string() + "\" --max-calib-segments 2 --min-calib-tracks 20",
          out_qc_auto20);
      INFO("r20 p1-1 qc --auto-recalibrate rc=" << rc_qc_auto20 << " stdout:\n" << out_qc_auto20);
      const auto j_qc_auto20 = nlohmann::json::parse(out_qc_auto20);
      REQUIRE(j_qc_auto20.value("ok", false));
      REQUIRE(j_qc_auto20.contains("initial_qc"));
      REQUIRE(j_qc_auto20.contains("final_qc"));
      if (fs::exists(golden_base_shentie, g_ec)) {
        REQUIRE(j_qc_auto20["calibration_provenance"].value("pedestal_published", false));
        REQUIRE(j_qc_auto20.value("promoted", false));
        REQUIRE(!j_qc_auto20.value("rolled_back", true));
        bool found_ped_pass = false;
        for (const auto& fd : j_qc_auto20["final_qc"]["findings"]) {
          if (fd.value("check_id", "") == "pedestal_fallback_fraction") {
            REQUIRE(fd.value("observed_value", 1.0) < 0.01);
            REQUIRE(fd.value("severity", "") == "PASS");
            found_ped_pass = true;
          }
        }
        REQUIRE(found_ped_pass);
      }

      std::string out_recal20;
      const int rc_recal20 = run_cmd(
          std::string(MUON_PIPE_BIN) + " recalibrate --config \"" + topo_path + "\" -r \"" +
              cos_dat + "\" --overlay \"" + al_cand_db + "\" --out-candidate-dir \"" +
              (iso_root / "recal_out").string() +
              "\" --max-segments 1 --max-calib-segments 2 --min-calib-tracks 20",
          out_recal20);
      INFO("r20 p1-1 recalibrate rc=" << rc_recal20 << " stdout:\n" << out_recal20);
      const auto j_recal20 = nlohmann::json::parse(out_recal20);
      REQUIRE(j_recal20.value("ok", false));
      REQUIRE(j_recal20.contains("initial_qc"));
      REQUIRE(j_recal20.contains("final_qc"));

      std::string out_tune20;
      const int rc_tune20 = run_cmd(
          std::string(MUON_PIPE_BIN) + " tune --config \"" + topo_path + "\" --input \"" +
              cos_dir.string() + "\" --max-segments 6 --force --out-candidate \"" + tune_cand_db +
              "\"",
          out_tune20);
      INFO("r20 p1-1 tune stdout:\n" << out_tune20);
      if (have_golden_cosmic) {
        REQUIRE(rc_tune20 == 0);
        REQUIRE(out_tune20.find("[meta]") != std::string::npos);
      }
      REQUIRE(fs::exists(tune_cand_db));

      // 26. Round 20 P1-2: `muon-pipe run --config T1_standard_muon.toml --overlay <cand.db>`
      //     (WITHOUT `--condition-set LATEST_RECONCILED`) automatically sees `reconciled` /
      //     `LATEST_RECONCILED` candidate overlays (`CANDIDATE_OVERLAY` + matching SHA),
      //     including `publish-pose --out-candidate`.
      std::string out_run_ovl20;
      const int rc_run_ovl20 = run_cmd(
          std::string(MUON_PIPE_BIN) + " run --config \"" + topo_path + "\" --input \"" +
              dat_path + "\" --overlay \"" + al_cand_db + "\"",
          out_run_ovl20);
      INFO("r20 p1-2 run --overlay stdout:\n" << out_run_ovl20);
      REQUIRE(rc_run_ovl20 == 0);
      const auto j_run_ovl20 = nlohmann::json::parse(out_run_ovl20);
      bool saw_al_cand = false;
      for (const auto& re : j_run_ovl20["conditions_receipt"]["entries"]) {
        if (re["condition_type"] == "planar.alignment" &&
            re["authority_status"] == "CANDIDATE_OVERLAY" &&
            !re["payload_sha256s"].empty() && re["payload_sha256s"][0] == al_sha) {
          saw_al_cand = true;
        }
      }
      REQUIRE(saw_al_cand);

      std::string out_pose20;
      const int rc_pose20 = run_cmd(
          std::string(MUON_PIPE_BIN) +
              " publish-pose --detector shentie --mount-rotation 0,25,0 --valid-from-utc-ns 1 "
              "--out-candidate \"" +
              pose_cand_db + "\"",
          out_pose20);
      INFO("r20 p1-2 publish-pose stdout:\n" << out_pose20);
      REQUIRE(rc_pose20 == 0);
      const auto j_pose20 = nlohmann::json::parse(out_pose20);
      REQUIRE(j_pose20.value("ok", false));
      const std::string pose_sha = j_pose20.value("payload_sha256", "");
      REQUIRE(!pose_sha.empty());

      std::string out_run_pose20;
      const int rc_run_pose20 = run_cmd(
          std::string(MUON_PIPE_BIN) + " run --config \"" + topo_path + "\" --input \"" +
              dat_path + "\" --overlay \"" + pose_cand_db + "\"",
          out_run_pose20);
      INFO("r20 p1-2 run --overlay pose_cand stdout:\n" << out_run_pose20);
      REQUIRE(rc_run_pose20 == 0);
      const auto j_run_pose20 = nlohmann::json::parse(out_run_pose20);
      bool saw_pose_cand = false;
      for (const auto& re : j_run_pose20["conditions_receipt"]["entries"]) {
        if (re["condition_type"] == "station.extrinsics" &&
            re["authority_status"] == "CANDIDATE_OVERLAY" &&
            !re["payload_sha256s"].empty() && re["payload_sha256s"][0] == pose_sha) {
          saw_pose_cand = true;
        }
      }
      REQUIRE(saw_pose_cand);
    }

    // 27. Round 20 P1-3 & R19-P2-2: `export --input full.edm` honors `--mount-rotation` and
    //     `--override` (instead of silently outputting pre-baked unrotated tracks), and plain
    //     `export --input full.edm` populates `conditions_receipt` from `.edm` provenance.
    {
      const std::string full_edm20 = (fs::path(scratch) / "r20_full.edm").string();
      const std::string exp_plain_csv = (fs::path(scratch) / "r20_exp_plain.csv").string();
      const std::string exp_rot_csv = (fs::path(scratch) / "r20_exp_rot.csv").string();
      const std::string exp_ovr_csv = (fs::path(scratch) / "r20_exp_ovr.csv").string();

      std::string out_full_run20;
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " run --config \"" + topo_path + "\" --input \"" +
                          dat_path + "\" --output \"" + full_edm20 + "\"",
                      out_full_run20) == 0);
      REQUIRE(fs::exists(full_edm20));

      std::string out_plain20;
      const int rc_plain20 = run_cmd(
          std::string(MUON_PIPE_BIN) + " export --config \"" + topo_path + "\" --input \"" +
              full_edm20 + "\" --output \"" + exp_plain_csv + "\"",
          out_plain20);
      INFO("r20 p1-3 export plain stdout:\n" << out_plain20);
      REQUIRE(rc_plain20 == 0);
      const auto j_plain20 = nlohmann::json::parse(out_plain20);
      REQUIRE(j_plain20.value("coordinate_frame", "") == "site_world");
      REQUIRE(j_plain20.value("pose_source", "") == "identity");
      REQUIRE(j_plain20["conditions_receipt"].contains("receipts"));
      REQUIRE(!j_plain20["conditions_receipt"]["receipts"].empty());

      std::string out_rot20;
      const int rc_rot20 = run_cmd(
          std::string(MUON_PIPE_BIN) + " export --config \"" + topo_path + "\" --input \"" +
              full_edm20 + "\" --mount-rotation 0,30,0 --output \"" + exp_rot_csv + "\"",
          out_rot20);
      INFO("r20 p1-3 export --mount-rotation stdout:\n" << out_rot20);
      REQUIRE(rc_rot20 == 0);
      const auto j_rot20 = nlohmann::json::parse(out_rot20);
      REQUIRE(j_rot20.value("coordinate_frame", "") == "site_world");
      REQUIRE(j_rot20.value("pose_source", "") == "cli_mount_rotation");

      const std::string ext_json =
          R"({"parent_frame_id":"site_metric","child_frame_id":"detector_local","site_origin_id":"station","position_source":"static_survey","t_m":[0.0,0.0,0.0],"q_xyzw":[0.0,0.25881904510252074,0.0,0.9659258262890683],"cov_6x6":[0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0]})";
      std::string out_ovr20;
      const int rc_ovr20 = run_cmd(
          std::string(MUON_PIPE_BIN) + " export --config \"" + topo_path + "\" --input \"" +
              full_edm20 + "\" --override 'station.extrinsics=inline:" + ext_json +
              "' --output \"" + exp_ovr_csv + "\"",
          out_ovr20);
      INFO("r20 p1-3 export --override stdout:\n" << out_ovr20);
      REQUIRE(rc_ovr20 == 0);
      const auto j_ovr20 = nlohmann::json::parse(out_ovr20);
      REQUIRE(j_ovr20.value("pose_source", "") == "station_extrinsics");
      bool saw_ext_ovr = false;
      for (const auto& re : j_ovr20["conditions_receipt"]["entries"]) {
        if (re["condition_type"] == "station.extrinsics" &&
            re["authority_status"] == "EPHEMERAL_OVERRIDE") {
          saw_ext_ovr = true;
        }
      }
      REQUIRE(saw_ext_ovr);

      auto read_first_kx = [](const std::string& p, double& kx_out) {
        std::ifstream ifs(p);
        std::string hdr, row;
        if (!std::getline(ifs, hdr) || !std::getline(ifs, row)) return false;
        std::vector<std::string> cols;
        std::stringstream ss(row);
        std::string tok;
        while (std::getline(ss, tok, ',')) cols.push_back(tok);
        if (cols.size() < 20U) return false;
        kx_out = std::stod(cols[6]);
        return true;
      };
      double kx_plain = 0.0, kx_rot = 0.0, kx_ovr = 0.0;
      REQUIRE(read_first_kx(exp_plain_csv, kx_plain));
      REQUIRE(read_first_kx(exp_rot_csv, kx_rot));
      REQUIRE(read_first_kx(exp_ovr_csv, kx_ovr));
      REQUIRE(std::abs(kx_rot - kx_plain) > 1e-3);
      REQUIRE(std::abs(kx_ovr - kx_rot) < 1e-6);
    }

    // 28. Round 21 P1-1: Relative or omitted `--config` (when `ResolveDefaultTopologyConfig`
    //     returns relative `core/configs/topologies/T1_standard_muon.toml`) must not cause
    //     double relative path resolution (`core/configs/topologies/core/configs/conditions/...`).
    {
      std::error_code r21_ec;
      const fs::path wt_root =
          fs::weakly_canonical(fs::path(MUON_CORE_CONDITIONS_DIR) / "../../..", r21_ec);
      const std::string rel_topo = "core/configs/topologies/T1_standard_muon.toml";
      REQUIRE(fs::exists(wt_root / rel_topo, r21_ec));

      const fs::path r21_iso = fs::path(scratch) / "r21_iso";
      const fs::path r21_cos = r21_iso / "run" / "cosmic";
      fs::create_directories(r21_cos, r21_ec);
      const fs::path g2026 =
          wt_root / "testdata/golden/shentie/v1/device_3/20260311_1835";
      const bool have_r21_golden = fs::exists(g2026 / "run-220.dat", r21_ec);
      if (have_r21_golden) {
        for (int idx = 0; idx < 6; ++idx) {
          const fs::path seg = g2026 / ("run-" + std::to_string(220 + idx) + ".dat");
          if (fs::exists(seg, r21_ec)) {
            fs::create_symlink(seg, r21_cos / seg.filename(), r21_ec);
          }
        }
      } else {
        for (int rep = 0; rep < 8; ++rep) {
          fs::copy_file(dat_path, r21_cos / ("seg_" + std::to_string(rep) + ".dat"),
                        fs::copy_options::overwrite_existing, r21_ec);
        }
      }

      const std::string r21_run_edm = (r21_iso / "r21_run.edm").string();
      const std::string r21_al_toml = (r21_iso / "r21_al.toml").string();
      const std::string r21_tune_toml = (r21_iso / "r21_tune.toml").string();
      const std::string r21_rec_json = (r21_iso / "r21_rec.json").string();
      const std::string r21_qc_json = (r21_iso / "r21_qc.json").string();
      const std::string r21_exp_csv = (r21_iso / "r21_exp.csv").string();

      auto run_from_wt = [&](const std::string& args, std::string& out) -> int {
        return run_cmd("cd \"" + wt_root.string() + "\" && \"" + std::string(MUON_PIPE_BIN) +
                           "\" " + args + " 2>&1",
                       out);
      };

      std::string out1;
      const int rc1 = run_from_wt("run --config \"" + rel_topo + "\" --input \"" + dat_path +
                                      "\" -o \"" + r21_run_edm + "\"",
                                  out1);
      INFO("r21 run stdout:\n" << out1);
      REQUIRE(rc1 == 0);
      REQUIRE(fs::exists(r21_run_edm));

      std::string out2;
      const int rc2 = run_from_wt("align --config \"" + rel_topo + "\" -i \"" + r21_cos.string() +
                                      "\" --max-segments 4 --force -o \"" + r21_al_toml + "\"",
                                  out2);
      INFO("r21 align stdout:\n" << out2);
      if (have_r21_golden) {
        REQUIRE(rc2 == 0);
      } else {
        REQUIRE(out2.find("Stage-2 alignment gate failed") != std::string::npos);
      }
      REQUIRE(fs::exists(r21_al_toml));

      std::string out3;
      const int rc3 = run_from_wt("tune --config \"" + rel_topo + "\" -i \"" + r21_cos.string() +
                                      "\" --max-segments 6 --force -o \"" + r21_tune_toml + "\"",
                                  out3);
      INFO("r21 tune stdout:\n" << out3);
      if (have_r21_golden) {
        REQUIRE(rc3 == 0);
      }
      REQUIRE(fs::exists(r21_tune_toml));

      std::string out4;
      const int rc4 = run_from_wt("recalibrate --config \"" + rel_topo + "\" -r \"" +
                                      r21_cos.string() + "\" --max-segments 2 --max-calib-segments 2 "
                                      "--min-calib-tracks 20 -o \"" +
                                      r21_rec_json + "\"",
                                  out4);
      INFO("r21 recalibrate rc=" << rc4 << " stdout:\n" << out4);
      REQUIRE(out4.find("core/configs/topologies/core/configs/conditions") == std::string::npos);
      REQUIRE(fs::exists(r21_rec_json));
      {
        std::ifstream ifs(r21_rec_json);
        const auto j4 = nlohmann::json::parse(ifs);
        REQUIRE(j4.value("ok", false));
        REQUIRE(j4.contains("initial_qc"));
      }

      std::string out5;
      const int rc5 = run_from_wt("qc --auto-recalibrate --config \"" + rel_topo + "\" -r \"" +
                                      r21_cos.string() + "\" --max-segments 2 --max-calib-segments 2 "
                                      "--min-calib-tracks 20 -o \"" +
                                      r21_qc_json + "\"",
                                  out5);
      INFO("r21 qc --auto-recalibrate rc=" << rc5 << " stdout:\n" << out5);
      REQUIRE(out5.find("core/configs/topologies/core/configs/conditions") == std::string::npos);
      REQUIRE(fs::exists(r21_qc_json));
      {
        std::ifstream ifs(r21_qc_json);
        const auto j5 = nlohmann::json::parse(ifs);
        REQUIRE(j5.value("ok", false));
        REQUIRE(j5.contains("initial_qc"));
      }

      std::string out6;
      const int rc6 = run_from_wt("export --input \"" + r21_run_edm +
                                      "\" --mount-rotation 0,30,0 -o \"" + r21_exp_csv + "\"",
                                  out6);
      INFO("r21 export (omitted -c) stdout:\n" << out6);
      REQUIRE(rc6 == 0);
      REQUIRE(fs::exists(r21_exp_csv));
      const auto j6 = nlohmann::json::parse(out6);
      REQUIRE(j6.value("pose_source", "") == "cli_mount_rotation");
      REQUIRE(j6.value("coordinate_frame", "") == "site_world");
    }

    // 29. Round 23 P1-1: Direct `.edm` export with `--mount-rotation` or `--override` must
    //     update `muon.provenance.v1` (`layers.L2_recon` + `exposure_epochs[0]`) embedded in the
    //     exported `.arrow` output and pass `conditions_provenance.schema.json`.
    {
      const std::string r23_edm = (fs::path(scratch) / "r23_full.edm").string();
      const std::string r23_rot_arrow = (fs::path(scratch) / "r23_rot.arrow").string();
      const std::string r23_ovr_arrow = (fs::path(scratch) / "r23_ovr.arrow").string();

      std::string out_run23;
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " run --config \"" + topo_path + "\" --input \"" +
                          dat_path + "\" --output \"" + r23_edm + "\"",
                      out_run23) == 0);

      muon::io::EdmInspectSummary orig_edm_info;
      std::string ierr;
      REQUIRE(muon::io::InspectEdmFile(r23_edm, orig_edm_info, ierr));
      const auto orig_pj = nlohmann::json::parse(orig_edm_info.provenance_json);
      const std::string orig_digest =
          orig_pj["exposure_epochs"][0].value("slice_digest_sha256", "");
      REQUIRE(orig_pj["layers"]["L2_recon"].value("reproducible_grade", false) == true);

      std::string out_rot23;
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " export --config \"" + topo_path +
                          "\" --input \"" + r23_edm +
                          "\" --mount-rotation 0,30,0 --output \"" + r23_rot_arrow + "\"",
                      out_rot23) == 0);

      std::string insp_rot23;
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " inspect \"" + r23_rot_arrow + "\"",
                      insp_rot23) == 0);
      INFO("r23 rot arrow inspect:\n" << insp_rot23);
      const auto j_rot = nlohmann::json::parse(insp_rot23);
      REQUIRE(j_rot.value("pose_source", "") == "cli_mount_rotation");
      REQUIRE(j_rot.value("coordinate_frame", "") == "site_world");
      REQUIRE(j_rot.contains("provenance"));
      muon::conditions::SchemaValidator prov_val23("");
      std::string verr23;
      REQUIRE(prov_val23.ValidateJsonString(
          "conditions_provenance.schema.json", j_rot["provenance"].dump(), verr23));
      REQUIRE(j_rot["provenance"]["layers"]["L2_recon"].value("reproducible_grade", true) == false);
      bool saw_ext_ephem = false;
      for (const auto& r : j_rot["provenance"]["layers"]["L2_recon"]["receipts"]) {
        if (r.value("condition_type", "") == "station.extrinsics" &&
            r.value("authority_status", "") == "EPHEMERAL_OVERRIDE") {
          saw_ext_ephem = true;
        }
      }
      REQUIRE(saw_ext_ephem);
      REQUIRE(!j_rot["provenance"]["exposure_epochs"].empty());
      const auto& ep0_rot = j_rot["provenance"]["exposure_epochs"][0];
      REQUIRE(ep0_rot.value("slice_digest_sha256", "") != orig_digest);
      const double qy_rot = ep0_rot["T_site_from_det"]["q_xyzw"][1].get<double>();
      const double qw_rot = ep0_rot["T_site_from_det"]["q_xyzw"][3].get<double>();
      REQUIRE(std::abs(qy_rot - std::sin(15.0 * 3.14159265358979323846 / 180.0)) < 1e-6);
      REQUIRE(std::abs(qw_rot - std::cos(15.0 * 3.14159265358979323846 / 180.0)) < 1e-6);

      const std::string ext_json23 =
          R"({"parent_frame_id":"site_metric","child_frame_id":"detector_local","site_origin_id":"station","position_source":"static_survey","t_m":[1.5,-2.0,0.25],"q_xyzw":[0.0,0.25881904510252074,0.0,0.9659258262890683],"cov_6x6":[0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0]})";
      std::string out_ovr23;
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " export --config \"" + topo_path +
                          "\" --input \"" + r23_edm + "\" --override 'station.extrinsics=inline:" +
                          ext_json23 + "' --output \"" + r23_ovr_arrow + "\"",
                      out_ovr23) == 0);
      std::string insp_ovr23;
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " inspect \"" + r23_ovr_arrow + "\"",
                      insp_ovr23) == 0);
      INFO("r23 ovr arrow inspect:\n" << insp_ovr23);
      const auto j_ovr23 = nlohmann::json::parse(insp_ovr23);
      REQUIRE(j_ovr23.value("pose_source", "") == "station_extrinsics");
      REQUIRE(prov_val23.ValidateJsonString(
          "conditions_provenance.schema.json", j_ovr23["provenance"].dump(), verr23));
      REQUIRE(j_ovr23["provenance"]["layers"]["L2_recon"].value("reproducible_grade", true) ==
              false);
      REQUIRE(std::abs(
                  j_ovr23["provenance"]["exposure_epochs"][0]["T_site_from_det"]["t_m"][0]
                      .get<double>() -
                  1.5) < 1e-6);
    }

    // 30. Round 23 P1-2: `PackStandaloneMcap` and `mcap pack-standalone` given a live WAL-mode
    //     `.cond.db` (with committed rows still in `-wal`, uncheckpointed) must serialize via
    //     `journal_mode=DELETE` so `OpenInMemoryFromZstd` and `conditions inspect --db` succeed.
    {
      std::string perr;
      const std::string wal_db = (fs::path(scratch) / "r23_wal.cond.db").string();
      const std::string raw_mcap23 = (fs::path(scratch) / "r23_raw.mcap").string();
      const std::string packed_mcap23 = (fs::path(scratch) / "r23_packed.mcap").string();
      const std::string shentie_pkg23 = std::string(MUON_CORE_CONDITIONS_DIR) + "/shentie";
      REQUIRE(v3::ConditionsEditor::InitStore(wal_db, shentie_pkg23, "st-wal-23", "r23", perr));
      REQUIRE(muon::io::ConvertDatToMcap(
          dat_path, raw_mcap23, "r23-wal-run", 64U, perr, 1781409600000000000ULL));

      std::unique_ptr<v3::SqliteConditionsStoreV3> wstore;
      REQUIRE(v3::SqliteConditionsStoreV3::OpenWriter(wal_db, wstore, perr));
      v3::ConditionMeta gmeta{};
      gmeta.author = "r23";
      gmeta.created_utc = "2026-12-24T00:00:00Z";
      gmeta.pedigree = "CALIBRATED";
      v3::ConditionDocument gdoc;
      REQUIRE(v3::ConditionDocument::FromJsonTreeString(
          "gas.operating_state", "gas.operating_state.v1", gmeta, std::nullopt,
          R"({"box_temp_c":42.5,"box_humidity_rh":30.0,"ambient_baro_kpa":101.325,"box_gauge_kpa":0.05,"gas_mode":"continuous","effective_flow_in_sccm":50.0,"effective_flow_out_sccm":49.5,"gas_protection_state":"normal","chamber_mesh_hv_v":[880.0,880.0,880.0],"chamber_mesh_current_na":[120.0,115.0,110.0],"drift_hv_v":1500.0,"hv_state":"on"})",
          gdoc, perr));
      std::string gsha;
      std::uint64_t gseq = 0U;
      INFO("AppendStreamWindow perr=" << perr);
      REQUIRE(wstore->AppendStreamWindow(
          "gas.operating_state", gdoc, 2000000000LL, 0U, 2000000000LL,
          v3::ClockQuality::kSyncedNtp, 1U, gsha, gseq, perr));
      std::error_code wal_ec;
      REQUIRE(fs::exists(wal_db + "-wal", wal_ec));
      REQUIRE(fs::file_size(wal_db + "-wal", wal_ec) > 0U);

      REQUIRE(muon::io::PackStandaloneMcap(raw_mcap23, wal_db, packed_mcap23, perr));
      const std::string packed_cli23 = (fs::path(scratch) / "r23_packed_cli.mcap").string();
      std::string out_ps23;
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " mcap pack-standalone \"" + raw_mcap23 +
                          "\" --db \"" + wal_db + "\" -o \"" + packed_cli23 + "\"",
                      out_ps23) == 0);
      wstore.reset();

      std::string zst_extracted;
      REQUIRE(muon::io::ExtractMcapConditionsBundleZstd(packed_cli23, zst_extracted, perr));
      std::unique_ptr<v3::SqliteConditionsStoreV3> mem_ro;
      REQUIRE(v3::SqliteConditionsStoreV3::OpenInMemoryFromZstd(zst_extracted, mem_ro, perr));
      std::optional<v3::EffectiveWindow> gwin;
      REQUIRE(mem_ro->Resolve(
          "gas.operating_state", v3::kConditionSetLiveOnline, true, 2500000000LL, gwin, perr));
      REQUIRE(gwin.has_value());
      REQUIRE(gwin->payload_sha256 == gsha);

      std::string out_cond_insp;
      const int rc_ci = run_cmd(
          std::string(MUON_PIPE_BIN) + " conditions inspect --db \"" + packed_mcap23 +
              "\" --explain --at-utc 2500000000",
          out_cond_insp);
      INFO("r23 conditions inspect mcap stdout:\n" << out_cond_insp);
      REQUIRE(rc_ci == 0);
      REQUIRE(out_cond_insp.find(gsha) != std::string::npos);

      const std::string bad_bundle = (fs::path(scratch) / "r23_bad.bin").string();
      {
        std::ofstream ofs(bad_bundle);
        ofs << "not a sqlite or zstd file";
      }
      const std::string bad_out = (fs::path(scratch) / "r23_bad.mcap").string();
      REQUIRE(!muon::io::PackStandaloneMcap(raw_mcap23, bad_bundle, bad_out, perr));
    }

    // 31. Round 24 P1-1 (3 sub-cases):
    //     1) Direct `.edm` export against a 2-epoch `--db` splits upstream epoch dynamically,
    //        rewrites `Track::exposure_epoch_idx`, and emits 2 `exposure_epochs`.
    //     2) Multi-epoch `CompiledPipeline::Run` AND `HandleExport` retain ALL non-duplicate
    //        `payload_sha256s` per condition_type across epochs (`COND-009`), and report
    //        `pose_source == "station_extrinsics"` when any epoch uses extrinsics.
    //     3) Direct `.edm` export with `-c/--config` omitted does NOT substitute `shentie`,
    //        preserving `150fullsys` `planar.geometry` SHA and 8-view / 384-ch `acceptance_state`.
    {
      std::string r24_err;
      const std::string r24_db = (fs::path(scratch) / "r24_2ep.cond.db").string();
      const std::string shentie_pkg24 = std::string(MUON_CORE_CONDITIONS_DIR) + "/shentie";
      REQUIRE(v3::ConditionsEditor::InitStore(r24_db, shentie_pkg24, "st-r24-2ep", "r24", r24_err));

      std::string gas_ep0_sha, gas_ep1_sha, ext_ep0_sha, ext_ep1_sha;
      {
        std::unique_ptr<v3::SqliteConditionsStoreV3> w24;
        REQUIRE(v3::SqliteConditionsStoreV3::OpenWriter(r24_db, w24, r24_err));

        std::optional<v3::EffectiveWindow> w_gas0, w_ext0;
        REQUIRE(w24->Resolve(
            "gas.operating_state", v3::kConditionSetLiveOnline, true, 1000000000LL, w_gas0, r24_err));
        REQUIRE(w24->Resolve(
            "station.extrinsics", v3::kConditionSetLiveOnline, true, 1000000000LL, w_ext0, r24_err));
        REQUIRE(w_gas0.has_value());
        REQUIRE(w_ext0.has_value());
        gas_ep0_sha = w_gas0->payload_sha256;
        ext_ep0_sha = w_ext0->payload_sha256;

        v3::ConditionMeta gm{};
        gm.author = "r24";
        gm.created_utc = "2026-12-24T00:00:00Z";
        gm.pedigree = "CALIBRATED";
        v3::ConditionDocument gdoc1;
        REQUIRE(v3::ConditionDocument::FromJsonTreeString(
            "gas.operating_state", "gas.operating_state.v1", gm, std::nullopt,
            R"({"box_temp_c":35.0,"box_humidity_rh":30.0,"ambient_baro_kpa":101.325,"box_gauge_kpa":0.05,"gas_mode":"continuous","effective_flow_in_sccm":50.0,"effective_flow_out_sccm":49.5,"gas_protection_state":"normal","chamber_mesh_hv_v":[880.0,880.0,880.0],"chamber_mesh_current_na":[120.0,115.0,110.0],"drift_hv_v":1500.0,"hv_state":"on"})",
            gdoc1, r24_err));
        std::uint64_t seq_g = 0U;
        REQUIRE(w24->AppendStreamWindow(
            "gas.operating_state", gdoc1, 20000000000LL, 0U, 20000000000LL,
            v3::ClockQuality::kSyncedNtp, 2U, gas_ep1_sha, seq_g, r24_err));

        v3::ConditionDocument edoc1;
        REQUIRE(v3::ConditionDocument::FromJsonTreeString(
            "station.extrinsics", "station.extrinsics.v1", gm, std::nullopt,
            R"({"parent_frame_id":"site_metric","child_frame_id":"detector_local","site_origin_id":"station","position_source":"static_survey","t_m":[2.5,-1.0,0.5],"q_xyzw":[0.0,0.25881904510252074,0.0,0.9659258262890683],"cov_6x6":[0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0]})",
            edoc1, r24_err));
        REQUIRE(w24->PutPayload(edoc1, v3::PayloadFormat::kJsonZst, 20000000000LL, ext_ep1_sha, r24_err));
        v3::WindowInsertSpec ws_e1{};
        ws_e1.condition_type = "station.extrinsics";
        ws_e1.timeline = v3::kTimelineOnline;
        ws_e1.valid_from_ns = 20000000000LL;
        ws_e1.is_epoch_promotion = true;
        ws_e1.epoch_id = 2U;
        ws_e1.payload_sha256 = ext_ep1_sha;
        ws_e1.clock_quality = v3::ClockQuality::kOfflineAuthored;
        ws_e1.committed_utc_ns = 20000000000LL;
        ws_e1.author = "r24";
        std::uint64_t oseq_e = 0U, lseq_e = 0U;
        REQUIRE(w24->InsertWindow(ws_e1, oseq_e, lseq_e, r24_err));
      }
      REQUIRE(gas_ep0_sha != gas_ep1_sha);
      REQUIRE(ext_ep0_sha != ext_ep1_sha);

      // 31a (Sub-case 1 & 2): 1-epoch `.edm` exported against 2-epoch `--db`
      const std::string r24_1ep_edm = (fs::path(scratch) / "r24_1ep.edm").string();
      const std::string r24_split_arrow = (fs::path(scratch) / "r24_split.arrow").string();
      const std::string r24_split_csv = (fs::path(scratch) / "r24_split.csv").string();
      std::string out_1ep;
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " run --config \"" + topo_path + "\" --input \"" +
                          dat_path + "\" --until track_fitter --output \"" + r24_1ep_edm + "\"",
                      out_1ep) == 0);
      std::string out_split_arr;
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " export --config \"" + topo_path + "\" --db \"" +
                          r24_db + "\" --input \"" + r24_1ep_edm + "\" --output \"" +
                          r24_split_arrow + "\"",
                      out_split_arr) == 0);
      std::string out_split_csv;
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " export --config \"" + topo_path + "\" --db \"" +
                          r24_db + "\" --input \"" + r24_1ep_edm + "\" --output \"" +
                          r24_split_csv + "\"",
                      out_split_csv) == 0);

      std::string insp_split;
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " inspect \"" + r24_split_arrow + "\"",
                      insp_split) == 0);
      INFO("r24 split arrow inspect:\n" << insp_split);
      const auto j_split = nlohmann::json::parse(insp_split);
      REQUIRE(j_split.value("pose_source", "") == "station_extrinsics");
      muon::conditions::SchemaValidator prov_val24("");
      std::string verr24;
      REQUIRE(prov_val24.ValidateJsonString(
          "conditions_provenance.schema.json", j_split["provenance"].dump(), verr24));
      REQUIRE(j_split["provenance"]["exposure_epochs"].size() == 2U);

      auto receipt_has_both = [](const nlohmann::json& receipts,
                                 const std::string& ctype,
                                 const std::string& sha0,
                                 const std::string& sha1) {
        for (const auto& r : receipts) {
          if (r.value("condition_type", "") == ctype && r.contains("payload_sha256s")) {
            bool h0 = false, h1 = false;
            for (const auto& s : r["payload_sha256s"]) {
              if (s.get<std::string>() == sha0) h0 = true;
              if (s.get<std::string>() == sha1) h1 = true;
            }
            return h0 && h1;
          }
        }
        return false;
      };
      REQUIRE(receipt_has_both(
          j_split["provenance"]["layers"]["L2_recon"]["receipts"], "gas.operating_state",
          gas_ep0_sha, gas_ep1_sha));
      REQUIRE(receipt_has_both(
          j_split["provenance"]["layers"]["L2_recon"]["receipts"], "station.extrinsics",
          ext_ep0_sha, ext_ep1_sha));

      {
        std::ifstream cfs(r24_split_csv);
        std::string hdr, row;
        REQUIRE(std::getline(cfs, hdr));
        bool saw_ep0 = false, saw_ep1 = false;
        while (std::getline(cfs, row)) {
          if (row.empty()) continue;
          const auto pos = row.rfind(',');
          if (pos != std::string::npos) {
            const int ep_val = std::stoi(row.substr(pos + 1U));
            if (ep_val == 0) saw_ep0 = true;
            if (ep_val == 1) saw_ep1 = true;
          }
        }
        REQUIRE(saw_ep0);
        REQUIRE(saw_ep1);
      }

      // 31b (Sub-case 2): `muon-pipe run` 2-epoch `.edm` retains both epochs' payload_sha256s
      const std::string r24_2ep_edm = (fs::path(scratch) / "r24_2ep.edm").string();
      std::string out_2ep;
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " run --config \"" + topo_path + "\" --db \"" +
                          r24_db + "\" --input \"" + dat_path + "\" --output \"" +
                          r24_2ep_edm + "\"",
                      out_2ep) == 0);
      std::string insp_2ep;
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " inspect \"" + r24_2ep_edm + "\"",
                      insp_2ep) == 0);
      INFO("r24 2ep edm inspect:\n" << insp_2ep);
      const auto j_2ep = nlohmann::json::parse(insp_2ep);
      REQUIRE(prov_val24.ValidateJsonString(
          "conditions_provenance.schema.json", j_2ep["provenance"].dump(), verr24));
      REQUIRE(j_2ep["provenance"]["exposure_epochs"].size() == 2U);
      REQUIRE(receipt_has_both(
          j_2ep["provenance"]["layers"]["L2_recon"]["receipts"], "gas.operating_state",
          gas_ep0_sha, gas_ep1_sha));
      REQUIRE(receipt_has_both(
          j_2ep["provenance"]["layers"]["L2_recon"]["receipts"], "station.extrinsics",
          ext_ep0_sha, ext_ep1_sha));

      // 31c (Sub-case 3): `150fullsys` `.edm` exported WITHOUT `-c/--config` must preserve
      //     `150fullsys` `planar.geometry` SHA and 8-view / ch0=384 `acceptance_state`.
      const fs::path t9_topo =
          fs::path(MUON_CORE_TOPOLOGIES_DIR) / "T9_dut_calibration_bench.toml";
      const fs::path f3_dat =
          fs::path(MUON_CORE_CONDITIONS_DIR) /
          "../../../testdata/golden/fx3-gen1-raw/v1/f3_cosmic_150fullsys_4adm.dat";
      if (fs::exists(t9_topo) && fs::exists(f3_dat)) {
        const std::string r24_150_edm = (fs::path(scratch) / "r24_150.edm").string();
        const std::string r24_150_arrow = (fs::path(scratch) / "r24_150_rot.arrow").string();
        std::string out_150;
        REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " run --config \"" + t9_topo.string() +
                            "\" --input \"" + f3_dat.string() +
                            "\" --until track_fitter --output \"" + r24_150_edm + "\"",
                        out_150) == 0);

        muon::io::EdmInspectSummary info_150;
        REQUIRE(muon::io::InspectEdmFile(r24_150_edm, info_150, r24_err));
        const auto pj_150 = nlohmann::json::parse(info_150.provenance_json);
        std::string orig_150_geom_sha;
        for (const auto& r : pj_150["layers"]["L2_recon"]["receipts"]) {
          if (r.value("condition_type", "") == "planar.geometry" && !r["payload_sha256s"].empty()) {
            orig_150_geom_sha = r["payload_sha256s"][0].get<std::string>();
          }
        }
        REQUIRE(!orig_150_geom_sha.empty());
        REQUIRE(pj_150["exposure_epochs"][0]["acceptance_state"]["view_states"].size() == 8U);
        REQUIRE(pj_150["exposure_epochs"][0]["acceptance_state"]["view_states"][0]
                    .value("total_channels", 0U) == 384U);

        std::string out_150_exp;
        REQUIRE(run_cmd("cd /tmp && \"" + std::string(MUON_PIPE_BIN) + "\" export -i \"" +
                            r24_150_edm + "\" --mount-rotation 0,30,0 -o \"" + r24_150_arrow + "\"",
                        out_150_exp) == 0);

        std::string insp_150;
        REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " inspect \"" + r24_150_arrow + "\"",
                        insp_150) == 0);
        INFO("r24 150fullsys export no-config inspect:\n" << insp_150);
        const auto j_150 = nlohmann::json::parse(insp_150);
        REQUIRE(j_150.value("pose_source", "") == "cli_mount_rotation");
        REQUIRE(prov_val24.ValidateJsonString(
            "conditions_provenance.schema.json", j_150["provenance"].dump(), verr24));
        REQUIRE(j_150["provenance"]["layers"]["L2_recon"].value("reproducible_grade", true) ==
                false);
        std::string got_150_geom_sha;
        bool got_ext_ephem = false;
        for (const auto& r : j_150["provenance"]["layers"]["L2_recon"]["receipts"]) {
          if (r.value("condition_type", "") == "planar.geometry" && !r["payload_sha256s"].empty()) {
            got_150_geom_sha = r["payload_sha256s"][0].get<std::string>();
          }
          if (r.value("condition_type", "") == "station.extrinsics" &&
              r.value("authority_status", "") == "EPHEMERAL_OVERRIDE") {
            got_ext_ephem = true;
          }
        }
        REQUIRE(got_150_geom_sha == orig_150_geom_sha);
        REQUIRE(got_ext_ephem);
        REQUIRE(j_150["provenance"]["exposure_epochs"][0]["acceptance_state"]["view_states"]
                    .size() == 8U);
        REQUIRE(j_150["provenance"]["exposure_epochs"][0]["acceptance_state"]["view_states"][0]
                    .value("total_channels", 0U) == 384U);
        const double qy_150 =
            j_150["provenance"]["exposure_epochs"][0]["T_site_from_det"]["q_xyzw"][1].get<double>();
        REQUIRE(std::abs(qy_150 - std::sin(15.0 * 3.14159265358979323846 / 180.0)) < 1e-6);
      }
    }

    // 32. Round 25 P1-1 CLI: `apply-overlay` with `[condition_set] name = "LATEST_RECONCILED"`
    //     mapping `"gas.operating_state" = "ovl_gas"` must take effect across `muon-pipe run` and
    //     `muon-pipe export` (CANDIDATE_OVERLAY + reproducible_grade == false + ovl_gas SHA).
    {
      std::string r25_err;
      const std::string r25_base_db = (fs::path(scratch) / "r25_base.cond.db").string();
      const std::string r25_ovl_db = (fs::path(scratch) / "r25_ovl.cond.db").string();
      const std::string r25_gas_toml = (fs::path(scratch) / "r25_gas.cond.toml").string();
      const std::string r25_patch_toml = (fs::path(scratch) / "r25_patch.toml").string();
      const std::string shentie_pkg25 = std::string(MUON_CORE_CONDITIONS_DIR) + "/shentie";
      REQUIRE(v3::ConditionsEditor::InitStore(
          r25_base_db, shentie_pkg25, "st-r25-cli", "r25-cli", r25_err));

      v3::ConditionMeta gm25{};
      gm25.author = "r25-cli";
      gm25.created_utc = "2026-12-24T00:00:00Z";
      gm25.detector_model = "shentie";
      gm25.pedigree = "CALIBRATED";
      v3::ConditionDocument gdoc25;
      REQUIRE(v3::ConditionDocument::FromJsonTreeString(
          "gas.operating_state", "gas.operating_state.v1", gm25, std::nullopt,
          R"({"box_temp_c":39.25,"box_humidity_rh":30.0,"ambient_baro_kpa":101.325,"box_gauge_kpa":0.05,"gas_mode":"continuous","effective_flow_in_sccm":50.0,"effective_flow_out_sccm":49.5,"gas_protection_state":"normal","chamber_mesh_hv_v":[880.0,880.0,880.0],"chamber_mesh_current_na":[120.0,115.0,110.0],"drift_hv_v":1500.0,"hv_state":"on"})",
          gdoc25, r25_err));
      std::string ovl_gas_sha25;
      REQUIRE(v3::ComputeParamsCanonicalSha256(gdoc25, ovl_gas_sha25, r25_err));
      std::string gas_toml_str25;
      REQUIRE(v3::FormatCondToml(gdoc25, gas_toml_str25, r25_err));
      {
        std::ofstream ofs(r25_gas_toml, std::ios::binary | std::ios::trunc);
        ofs << gas_toml_str25;
      }
      {
        std::ofstream ofs(r25_patch_toml, std::ios::binary | std::ios::trunc);
        ofs << "[patch]\n"
            << "station_id = \"st-r25-cli\"\n"
            << "author = \"r25-cli\"\n"
            << "reason = \"Route gas to ovl_gas in LATEST_RECONCILED\"\n\n"
            << "[[timelines]]\n"
            << "name = \"ovl_gas\"\n"
            << "condition_type = \"gas.operating_state\"\n"
            << "parent_timeline = \"online\"\n\n"
            << "[[edits]]\n"
            << "op = \"put_window\"\n"
            << "condition_type = \"gas.operating_state\"\n"
            << "timeline = \"ovl_gas\"\n"
            << "valid_from = \"1970-01-01T00:00:00Z\"\n"
            << "valid_to = \"inf\"\n"
            << "payload_path = \"r25_gas.cond.toml\"\n"
            << "epoch_id = 1\n\n"
            << "[condition_set]\n"
            << "name = \"LATEST_RECONCILED\"\n"
            << "base_set = \"LATEST_RECONCILED\"\n\n"
            << "[condition_set.members]\n"
            << "\"gas.operating_state\" = \"ovl_gas\"\n";
      }
      std::string out_ao25;
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " conditions apply-overlay --db \"" +
                          r25_base_db + "\" --patch \"" + r25_patch_toml + "\" --out \"" +
                          r25_ovl_db + "\"",
                      out_ao25) == 0);

      const std::string r25_run_edm = (fs::path(scratch) / "r25_ovl.edm").string();
      std::string out_r25_run;
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " run --config \"" + topo_path + "\" --db \"" +
                          r25_base_db + "\" --overlay \"" + r25_ovl_db +
                          "\" --condition-set LATEST_RECONCILED --input \"" + dat_path +
                          "\" --output \"" + r25_run_edm + "\"",
                      out_r25_run) == 0);
      const auto j_r25_run = nlohmann::json::parse(out_r25_run);
      bool saw_ovl_run25 = false;
      for (const auto& re : j_r25_run["conditions_receipt"]["entries"]) {
        if (re["condition_type"] == "gas.operating_state" &&
            re["authority_status"] == "CANDIDATE_OVERLAY" &&
            !re["payload_sha256s"].empty() && re["payload_sha256s"][0] == ovl_gas_sha25) {
          saw_ovl_run25 = true;
        }
      }
      REQUIRE(saw_ovl_run25);

      const std::string r25_exp_arr = (fs::path(scratch) / "r25_ovl.arrow").string();
      std::string out_r25_exp;
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " export --config \"" + topo_path + "\" --db \"" +
                          r25_base_db + "\" --overlay \"" + r25_ovl_db +
                          "\" --condition-set LATEST_RECONCILED --input \"" + dat_path +
                          "\" --output \"" + r25_exp_arr + "\"",
                      out_r25_exp) == 0);
      const auto j_r25_exp = nlohmann::json::parse(out_r25_exp);
      bool saw_ovl_exp25 = false;
      for (const auto& re : j_r25_exp["conditions_receipt"]["entries"]) {
        if (re["condition_type"] == "gas.operating_state" &&
            re["authority_status"] == "CANDIDATE_OVERLAY" &&
            !re["payload_sha256s"].empty() && re["payload_sha256s"][0] == ovl_gas_sha25) {
          saw_ovl_exp25 = true;
        }
      }
      REQUIRE(saw_ovl_exp25);
    }

    // 33. Round 25 P1-2: Multi-file directory `muon-pipe export` across `{seg0.dat, seg1.dat}`
    //     spanning Epoch 0 (identity) and Epoch 1 (`station.extrinsics` + changed
    //     `gas.operating_state`) merges `L0_acquisition.segment_files`, `L2_recon.receipts`
    //     (preserving both epochs' SHAs), `exposure_epochs`, `pose_source`, and offsets
    //     `Track::exposure_epoch_idx` across files.
    {
      std::string r25d_err;
      const fs::path r25_dir = fs::path(scratch) / "r25_dat_dir";
      fs::create_directories(r25_dir);
      const fs::path seg0 = r25_dir / "seg0.dat";
      const fs::path seg1 = r25_dir / "seg1.dat";
      fs::copy_file(dat_path, seg0, fs::copy_options::overwrite_existing);
      fs::copy_file(dat_path, seg1, fs::copy_options::overwrite_existing);

      const std::string r25_db = (fs::path(scratch) / "r25_multifile.cond.db").string();
      const std::string shentie_pkg25d = std::string(MUON_CORE_CONDITIONS_DIR) + "/shentie";
      REQUIRE(v3::ConditionsEditor::InitStore(r25_db, shentie_pkg25d, "st-r25-dir", "r25", r25d_err));

      std::string gas0_sha, gas1_sha, ext0_sha, ext1_sha;
      {
        std::unique_ptr<v3::SqliteConditionsStoreV3> w25;
        REQUIRE(v3::SqliteConditionsStoreV3::OpenWriter(r25_db, w25, r25d_err));
        std::optional<v3::EffectiveWindow> wg0, we0;
        REQUIRE(w25->Resolve(
            "gas.operating_state", v3::kConditionSetLiveOnline, true, 1781409600000000000LL, wg0,
            r25d_err));
        REQUIRE(w25->Resolve(
            "station.extrinsics", v3::kConditionSetLiveOnline, true, 1781409600000000000LL, we0,
            r25d_err));
        gas0_sha = wg0->payload_sha256;
        ext0_sha = we0->payload_sha256;

        v3::ConditionMeta gm{};
        gm.author = "r25";
        gm.created_utc = "2026-12-24T00:00:00Z";
        gm.pedigree = "CALIBRATED";
        v3::ConditionDocument gd1;
        REQUIRE(v3::ConditionDocument::FromJsonTreeString(
            "gas.operating_state", "gas.operating_state.v1", gm, std::nullopt,
            R"({"box_temp_c":41.0,"box_humidity_rh":30.0,"ambient_baro_kpa":101.325,"box_gauge_kpa":0.05,"gas_mode":"continuous","effective_flow_in_sccm":50.0,"effective_flow_out_sccm":49.5,"gas_protection_state":"normal","chamber_mesh_hv_v":[880.0,880.0,880.0],"chamber_mesh_current_na":[120.0,115.0,110.0],"drift_hv_v":1500.0,"hv_state":"on"})",
            gd1, r25d_err));
        std::uint64_t gseq = 0U;
        REQUIRE(w25->AppendStreamWindow(
            "gas.operating_state", gd1, 1781413200000000000LL, 0U, 1781413200000000000LL,
            v3::ClockQuality::kSyncedNtp, 2U, gas1_sha, gseq, r25d_err));

        v3::ConditionDocument ed1;
        REQUIRE(v3::ConditionDocument::FromJsonTreeString(
            "station.extrinsics", "station.extrinsics.v1", gm, std::nullopt,
            R"({"parent_frame_id":"site_metric","child_frame_id":"detector_local","site_origin_id":"station","position_source":"static_survey","t_m":[1.0,2.0,-0.5],"q_xyzw":[0.0,0.25881904510252074,0.0,0.9659258262890683],"cov_6x6":[0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0]})",
            ed1, r25d_err));
        REQUIRE(w25->PutPayload(ed1, v3::PayloadFormat::kJsonZst, 1781413200000000000LL, ext1_sha, r25d_err));
        v3::WindowInsertSpec ws{};
        ws.condition_type = "station.extrinsics";
        ws.timeline = v3::kTimelineOnline;
        ws.valid_from_ns = 1781413200000000000LL;
        ws.is_epoch_promotion = true;
        ws.epoch_id = 2U;
        ws.payload_sha256 = ext1_sha;
        ws.clock_quality = v3::ClockQuality::kOfflineAuthored;
        ws.committed_utc_ns = 1781413200000000000LL;
        ws.author = "r25";
        std::uint64_t oseq = 0U, lseq = 0U;
        REQUIRE(w25->InsertWindow(ws, oseq, lseq, r25d_err));
      }

      const std::string r25_manifest = (fs::path(scratch) / "r25_manifest.csv").string();
      {
        std::ofstream mfs(r25_manifest, std::ios::binary | std::ios::trunc);
        mfs << "source_file,start_utc_ns\n"
            << "seg0.dat,1781409600000000000\n"
            << "seg1.dat,1781413200000000000\n";
      }

      const std::string r25_dir_arrow = (fs::path(scratch) / "r25_dir.arrow").string();
      const std::string r25_dir_csv = (fs::path(scratch) / "r25_dir.csv").string();
      std::string out_dir_arr, out_dir_csv;
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " export --config \"" + topo_path + "\" --db \"" +
                          r25_db + "\" --time-manifest \"" + r25_manifest + "\" --input \"" +
                          r25_dir.string() + "\" --output \"" + r25_dir_arrow + "\"",
                      out_dir_arr) == 0);
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " export --config \"" + topo_path + "\" --db \"" +
                          r25_db + "\" --time-manifest \"" + r25_manifest + "\" --input \"" +
                          r25_dir.string() + "\" --output \"" + r25_dir_csv + "\"",
                      out_dir_csv) == 0);

      std::string insp_dir;
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " inspect \"" + r25_dir_arrow + "\"",
                      insp_dir) == 0);
      INFO("r25 dir arrow inspect:\n" << insp_dir);
      const auto j_dir = nlohmann::json::parse(insp_dir);
      REQUIRE(j_dir.value("pose_source", "") == "station_extrinsics");
      muon::conditions::SchemaValidator prov_val25("");
      std::string verr25;
      REQUIRE(prov_val25.ValidateJsonString(
          "conditions_provenance.schema.json", j_dir["provenance"].dump(), verr25));
      REQUIRE(j_dir["provenance"]["layers"]["L0_acquisition"]["segment_files"].size() == 2U);
      REQUIRE(j_dir["provenance"]["exposure_epochs"].size() == 2U);
      REQUIRE(j_dir["provenance"]["exposure_epochs"][0].value("epoch_idx", 99) == 0);
      REQUIRE(j_dir["provenance"]["exposure_epochs"][1].value("epoch_idx", 99) == 1);

      auto receipt_has_both25 = [](const nlohmann::json& receipts,
                                   const std::string& ctype,
                                   const std::string& s0,
                                   const std::string& s1) {
        for (const auto& r : receipts) {
          if (r.value("condition_type", "") == ctype && r.contains("payload_sha256s")) {
            bool h0 = false, h1 = false;
            for (const auto& x : r["payload_sha256s"]) {
              if (x.get<std::string>() == s0) h0 = true;
              if (x.get<std::string>() == s1) h1 = true;
            }
            return h0 && h1;
          }
        }
        return false;
      };
      REQUIRE(receipt_has_both25(
          j_dir["provenance"]["layers"]["L2_recon"]["receipts"], "gas.operating_state",
          gas0_sha, gas1_sha));
      REQUIRE(receipt_has_both25(
          j_dir["provenance"]["layers"]["L2_recon"]["receipts"], "station.extrinsics",
          ext0_sha, ext1_sha));

      {
        std::ifstream cfs(r25_dir_csv);
        std::string hdr, row;
        REQUIRE(std::getline(cfs, hdr));
        bool saw0 = false, saw1 = false;
        while (std::getline(cfs, row)) {
          if (row.empty()) continue;
          const auto pos = row.rfind(',');
          if (pos != std::string::npos) {
            const int ep_v = std::stoi(row.substr(pos + 1U));
            if (ep_v == 0) saw0 = true;
            if (ep_v == 1) saw1 = true;
          }
        }
        REQUIRE(saw0);
        REQUIRE(saw1);
      }

      // 34. Round 25 P2-1: `CollectInputFiles` must collect `.edm` files in directory mode so
      //     `muon-pipe export -i edm_dir` processes all `.edm` segments cleanly.
      const fs::path r25_edm_dir = fs::path(scratch) / "r25_edm_dir";
      fs::create_directories(r25_edm_dir);
      const std::string edm_a = (r25_edm_dir / "part_a.edm").string();
      const std::string edm_b = (r25_edm_dir / "part_b.edm").string();
      std::string out_ea, out_eb;
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " run --config \"" + topo_path + "\" --input \"" +
                          dat_path + "\" --output \"" + edm_a + "\"",
                      out_ea) == 0);
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " run --config \"" + topo_path + "\" --input \"" +
                          dat_path + "\" --mount-rotation 0,20,0 --output \"" + edm_b + "\"",
                      out_eb) == 0);

      const std::string r25_edm_dir_arrow = (fs::path(scratch) / "r25_edm_dir.arrow").string();
      std::string out_edm_dir;
      const int rc_edm_dir = run_cmd(
          std::string(MUON_PIPE_BIN) + " export -i \"" + r25_edm_dir.string() + "\" -o \"" +
              r25_edm_dir_arrow + "\"",
          out_edm_dir);
      INFO("r25 edm_dir export stdout:\n" << out_edm_dir);
      REQUIRE(rc_edm_dir == 0);
      const auto j_edm_dir = nlohmann::json::parse(out_edm_dir);
      REQUIRE(j_edm_dir.value("files_processed", 0U) == 2U);
      std::string insp_edm_dir;
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " inspect \"" + r25_edm_dir_arrow + "\"",
                      insp_edm_dir) == 0);
      const auto j_iedm_dir = nlohmann::json::parse(insp_edm_dir);
      REQUIRE(j_iedm_dir["provenance"]["exposure_epochs"].size() == 2U);
      REQUIRE(j_iedm_dir["provenance"]["layers"]["L2_recon"].value("reproducible_grade", true) ==
              false);
    }

    // 35. Round 26 P1-1: Multi-epoch `.edm` checkpoint resume (`--from`) and pre-`track_fitter`
    //     `.edm` `export` must probe ALL upstream `exposure_epochs` timestamps so matching `--db`
    //     and `--condition-set` do NOT fail with false provenance mismatch, while a genuine `--db`
    //     hash mismatch still fails cleanly without `--allow-provenance-mismatch`.
    {
      std::string r26_err;
      const std::string r26_db = (fs::path(scratch) / "r26_2ep.cond.db").string();
      const std::string r26_bad_db = (fs::path(scratch) / "r26_2ep_bad.cond.db").string();
      const std::string shentie_pkg26 = std::string(MUON_CORE_CONDITIONS_DIR) + "/shentie";
      REQUIRE(v3::ConditionsEditor::InitStore(r26_db, shentie_pkg26, "st-r26", "r26", r26_err));

      std::string gas0_sha26, gas1_sha26, ext1_sha26;
      {
        std::unique_ptr<v3::SqliteConditionsStoreV3> w26;
        REQUIRE(v3::SqliteConditionsStoreV3::OpenWriter(r26_db, w26, r26_err));
        std::optional<v3::EffectiveWindow> wg0;
        REQUIRE(w26->Resolve(
            "gas.operating_state", v3::kConditionSetLiveOnline, true, 1000000000LL, wg0, r26_err));
        gas0_sha26 = wg0->payload_sha256;

        v3::ConditionMeta gm{};
        gm.author = "r26";
        gm.created_utc = "2026-12-24T00:00:00Z";
        gm.pedigree = "CALIBRATED";
        v3::ConditionDocument gd1;
        REQUIRE(v3::ConditionDocument::FromJsonTreeString(
            "gas.operating_state", "gas.operating_state.v1", gm, std::nullopt,
            R"({"box_temp_c":37.5,"box_humidity_rh":30.0,"ambient_baro_kpa":101.325,"box_gauge_kpa":0.05,"gas_mode":"continuous","effective_flow_in_sccm":50.0,"effective_flow_out_sccm":49.5,"gas_protection_state":"normal","chamber_mesh_hv_v":[880.0,880.0,880.0],"chamber_mesh_current_na":[120.0,115.0,110.0],"drift_hv_v":1500.0,"hv_state":"on"})",
            gd1, r26_err));
        std::uint64_t gseq = 0U;
        REQUIRE(w26->AppendStreamWindow(
            "gas.operating_state", gd1, 20000000000LL, 0U, 20000000000LL,
            v3::ClockQuality::kSyncedNtp, 2U, gas1_sha26, gseq, r26_err));

        v3::ConditionDocument ed1;
        REQUIRE(v3::ConditionDocument::FromJsonTreeString(
            "station.extrinsics", "station.extrinsics.v1", gm, std::nullopt,
            R"({"parent_frame_id":"site_metric","child_frame_id":"detector_local","site_origin_id":"station","position_source":"static_survey","t_m":[1.2,-0.8,0.4],"q_xyzw":[0.0,0.25881904510252074,0.0,0.9659258262890683],"cov_6x6":[0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0]})",
            ed1, r26_err));
        REQUIRE(w26->PutPayload(ed1, v3::PayloadFormat::kJsonZst, 20000000000LL, ext1_sha26, r26_err));
        v3::WindowInsertSpec ws{};
        ws.condition_type = "station.extrinsics";
        ws.timeline = v3::kTimelineOnline;
        ws.valid_from_ns = 20000000000LL;
        ws.is_epoch_promotion = true;
        ws.epoch_id = 2U;
        ws.payload_sha256 = ext1_sha26;
        ws.clock_quality = v3::ClockQuality::kOfflineAuthored;
        ws.committed_utc_ns = 20000000000LL;
        ws.author = "r26";
        std::uint64_t oseq = 0U, lseq = 0U;
        REQUIRE(w26->InsertWindow(ws, oseq, lseq, r26_err));
      }

      // Build a second DB whose epoch 1 gas.operating_state differs.
      fs::copy_file(r26_db, r26_bad_db, fs::copy_options::overwrite_existing);
      {
        std::unique_ptr<v3::SqliteConditionsStoreV3> wb;
        REQUIRE(v3::SqliteConditionsStoreV3::OpenWriter(r26_bad_db, wb, r26_err));
        v3::ConditionMeta gm{};
        gm.author = "r26";
        gm.created_utc = "2026-12-24T00:00:00Z";
        gm.pedigree = "CALIBRATED";
        v3::ConditionDocument gd_bad;
        REQUIRE(v3::ConditionDocument::FromJsonTreeString(
            "gas.operating_state", "gas.operating_state.v1", gm, std::nullopt,
            R"({"box_temp_c":49.5,"box_humidity_rh":30.0,"ambient_baro_kpa":101.325,"box_gauge_kpa":0.05,"gas_mode":"continuous","effective_flow_in_sccm":50.0,"effective_flow_out_sccm":49.5,"gas_protection_state":"normal","chamber_mesh_hv_v":[880.0,880.0,880.0],"chamber_mesh_current_na":[120.0,115.0,110.0],"drift_hv_v":1500.0,"hv_state":"on"})",
            gd_bad, r26_err));
        std::string gbad_sha;
        std::uint64_t gbad_seq = 0U;
        REQUIRE(wb->AppendStreamWindow(
            "gas.operating_state", gd_bad, 20000000000LL, 0U, 20000000000LL,
            v3::ClockQuality::kSyncedNtp, 3U, gbad_sha, gbad_seq, r26_err));
      }

      const std::string r26_ckpt = (fs::path(scratch) / "r26_ckpt_eb.edm").string();
      std::string out_r26_ckpt;
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " run --config \"" + topo_path + "\" --db \"" +
                          r26_db + "\" --input \"" + dat_path +
                          "\" --until event_builder --output \"" + r26_ckpt + "\"",
                      out_r26_ckpt) == 0);

      // (a) Resume with `--from spacepoint_builder` using the SAME 2-epoch `--db` must succeed
      const std::string r26_resumed = (fs::path(scratch) / "r26_resumed.edm").string();
      std::string out_r26_res;
      const int rc_r26_res = run_cmd(
          std::string(MUON_PIPE_BIN) + " run --config \"" + topo_path + "\" --db \"" + r26_db +
              "\" --input \"" + r26_ckpt + "\" --from spacepoint_builder --output \"" +
              r26_resumed + "\"",
          out_r26_res);
      INFO("r26 resume stdout:\n" << out_r26_res);
      REQUIRE(rc_r26_res == 0);

      std::string insp_r26_res;
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " inspect \"" + r26_resumed + "\"",
                      insp_r26_res) == 0);
      const auto j_r26_res = nlohmann::json::parse(insp_r26_res);
      REQUIRE(j_r26_res["provenance"]["exposure_epochs"].size() == 2U);
      bool saw_g0 = false, saw_g1 = false;
      for (const auto& r : j_r26_res["provenance"]["layers"]["L2_recon"]["receipts"]) {
        if (r.value("condition_type", "") == "gas.operating_state") {
          for (const auto& s : r["payload_sha256s"]) {
            if (s.get<std::string>() == gas0_sha26) saw_g0 = true;
            if (s.get<std::string>() == gas1_sha26) saw_g1 = true;
          }
        }
      }
      REQUIRE(saw_g0);
      REQUIRE(saw_g1);

      // (b) `muon-pipe export` on pre-track_fitter 2-epoch `.edm` with the SAME `--db` must succeed
      const std::string r26_ckpt_csv = (fs::path(scratch) / "r26_ckpt.csv").string();
      std::string out_r26_exp;
      const int rc_r26_exp = run_cmd(
          std::string(MUON_PIPE_BIN) + " export --config \"" + topo_path + "\" --db \"" + r26_db +
              "\" --input \"" + r26_ckpt + "\" --output \"" + r26_ckpt_csv + "\"",
          out_r26_exp);
      INFO("r26 pre-track_fitter export stdout:\n" << out_r26_exp);
      REQUIRE(rc_r26_exp == 0);
      const auto j_r26_exp = nlohmann::json::parse(out_r26_exp);
      REQUIRE(j_r26_exp.value("rows_exported", 0U) > 0U);
      REQUIRE(j_r26_exp.value("pose_source", "") == "station_extrinsics");

      // (c) Resuming with a DIFFERENT epoch-1 DB without `--allow-provenance-mismatch` must fail
      const std::string r26_bad_edm = (fs::path(scratch) / "r26_bad_res.edm").string();
      std::string out_r26_bad;
      const int rc_r26_bad = run_cmd(
          std::string(MUON_PIPE_BIN) + " run --config \"" + topo_path + "\" --db \"" + r26_bad_db +
              "\" --input \"" + r26_ckpt + "\" --from spacepoint_builder --output \"" +
              r26_bad_edm + "\"",
          out_r26_bad);
      REQUIRE(rc_r26_bad != 0);

      // 36. Round 26 P2-2: Direct `.edm` export of `tracks.world` `.edm` must distinguish
      //     identity (`w0`), `--mount-rotation` (`w1` -> `cli_mount_rotation`), and
      //     store/overlay extrinsics (`w2` -> `station_extrinsics`) from provenance JSON.
      const std::string w0_edm = (fs::path(scratch) / "r26_w0_id.edm").string();
      const std::string w1_edm = (fs::path(scratch) / "r26_w1_rot.edm").string();
      const std::string w2_edm = (fs::path(scratch) / "r26_w2_ext.edm").string();
      std::string tmp_out;
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " run --config \"" + topo_path + "\" --input \"" +
                          dat_path + "\" --output \"" + w0_edm + "\"",
                      tmp_out) == 0);
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " run --config \"" + topo_path + "\" --input \"" +
                          dat_path + "\" --mount-rotation 0,30,0 --output \"" + w1_edm + "\"",
                      tmp_out) == 0);
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " run --config \"" + topo_path + "\" --db \"" +
                          r26_db + "\" --input \"" + dat_path + "\" --output \"" + w2_edm + "\"",
                      tmp_out) == 0);

      auto export_pose_source = [&](const std::string& in_edm, const std::string& tag) {
        const std::string csv_p = (fs::path(scratch) / ("r26_" + tag + ".csv")).string();
        std::string out_p;
        REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " export -i \"" + in_edm + "\" -o \"" + csv_p +
                            "\"",
                        out_p) == 0);
        const auto jp = nlohmann::json::parse(out_p);
        return jp.value("pose_source", std::string{});
      };
      REQUIRE(export_pose_source(w0_edm, "w0") == "identity");
      REQUIRE(export_pose_source(w1_edm, "w1") == "cli_mount_rotation");
      REQUIRE(export_pose_source(w2_edm, "w2") == "station_extrinsics");
    }

    // 37. Round 27 P1-1: Combined `--from` + `--until` must ONLY ensure upstream-pruned
    //     stage output columns in schema, never leaking downstream `--until`-pruned columns
    //     (which breaks chained `--from` and causes `muon-pipe export` to output 0 rows).
    {
      const std::string ckpt_ped = (fs::path(scratch) / "r27_ckpt_ped.edm").string();
      const std::string res_chain1 = (fs::path(scratch) / "r27_res_chain1.edm").string();
      const std::string res_chain2 = (fs::path(scratch) / "r27_res_chain2.edm").string();
      const std::string res_chain1_csv = (fs::path(scratch) / "r27_res_chain1.csv").string();
      const std::string res_eb1 = (fs::path(scratch) / "r27_res_eb1.edm").string();
      const std::string res_eb2 = (fs::path(scratch) / "r27_res_eb2.edm").string();
      std::string out_r27;
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " run --config \"" + topo_path + "\" --input \"" +
                          dat_path + "\" --until ped_sub --output \"" + ckpt_ped + "\"",
                      out_r27) == 0);
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " run --config \"" + topo_path + "\" --input \"" +
                          ckpt_ped + "\" --from cm_filter --until strip_cluster --output \"" +
                          res_chain1 + "\"",
                      out_r27) == 0);

      muon::io::EdmInspectSummary ei1;
      std::string ei1_err;
      REQUIRE(muon::io::InspectEdmFile(res_chain1, ei1, ei1_err));
      auto has_col = [](const muon::io::EdmInspectSummary& info, const std::string& tag) {
        for (const auto& c : info.columns) {
          if (c.tag == tag) return true;
        }
        return false;
      };
      REQUIRE(has_col(ei1, "clusters.raw"));
      REQUIRE(!has_col(ei1, "clusters"));
      REQUIRE(!has_col(ei1, "events"));
      REQUIRE(!has_col(ei1, "spacepoints"));
      REQUIRE(!has_col(ei1, "tracks"));
      REQUIRE(!has_col(ei1, "tracks.world"));

      std::string out_c2;
      const int rc_c2 = run_cmd(
          std::string(MUON_PIPE_BIN) + " run --config \"" + topo_path + "\" --input \"" +
              res_chain1 + "\" --from centroid_fitter --output \"" + res_chain2 + "\"",
          out_c2);
      INFO("r27 chained centroid_fitter stdout:\n" << out_c2);
      REQUIRE(rc_c2 == 0);
      muon::io::EdmInspectSummary ei2;
      REQUIRE(muon::io::InspectEdmFile(res_chain2, ei2, ei1_err));
      REQUIRE(has_col(ei2, "tracks.world"));
      REQUIRE(ei2.frame_count > 0U);

      std::string out_exp1;
      const int rc_exp1 = run_cmd(
          std::string(MUON_PIPE_BIN) + " export --config \"" + topo_path + "\" --input \"" +
              res_chain1 + "\" --output \"" + res_chain1_csv + "\"",
          out_exp1);
      INFO("r27 export res_chain1 stdout:\n" << out_exp1);
      REQUIRE(rc_exp1 == 0);
      const auto j_exp1 = nlohmann::json::parse(out_exp1);
      REQUIRE(j_exp1.value("rows_exported", 0U) > 0U);

      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " run --config \"" + topo_path + "\" --input \"" +
                          ckpt_ped + "\" --from cm_filter --until event_builder --output \"" +
                          res_eb1 + "\"",
                      out_r27) == 0);
      muon::io::EdmInspectSummary eb_info;
      REQUIRE(muon::io::InspectEdmFile(res_eb1, eb_info, ei1_err));
      REQUIRE(has_col(eb_info, "events"));
      REQUIRE(!has_col(eb_info, "spacepoints"));
      REQUIRE(!has_col(eb_info, "tracks"));
      REQUIRE(!has_col(eb_info, "tracks.world"));

      std::string out_eb2;
      const int rc_eb2 = run_cmd(
          std::string(MUON_PIPE_BIN) + " run --config \"" + topo_path + "\" --input \"" + res_eb1 +
              "\" --from spacepoint_builder --output \"" + res_eb2 + "\"",
          out_eb2);
      INFO("r27 chained spacepoint_builder stdout:\n" << out_eb2);
      REQUIRE(rc_eb2 == 0);
      muon::io::EdmInspectSummary eb2_info;
      REQUIRE(muon::io::InspectEdmFile(res_eb2, eb2_info, ei1_err));
      REQUIRE(has_col(eb2_info, "tracks.world"));
      REQUIRE(eb2_info.frame_count > 0U);
    }

    // 38. Round 28 P1-1: `--from` with `EdmFileSource` must NOT fabricate missing intermediate
    //     columns (so skipping stages fails cleanly), and must NOT prune parallel sibling
    //     branches whose outputs are absent from the checkpoint `.edm` (T3 mux_resolver).
    {
      // Case A: Resuming `ckpt_ped.edm` (up to `ped_sub`) directly at `track_fitter` must fail
      const std::string r28_ckpt_ped = (fs::path(scratch) / "r28_ckpt_ped.edm").string();
      const std::string r28_bad_tf = (fs::path(scratch) / "r28_bad_tf.edm").string();
      std::string out_r28;
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " run --config \"" + topo_path + "\" --input \"" +
                          dat_path + "\" --until ped_sub --output \"" + r28_ckpt_ped + "\"",
                      out_r28) == 0);
      std::string out_bad_tf;
      const int rc_bad_tf = run_cmd(
          std::string(MUON_PIPE_BIN) + " run --config \"" + topo_path + "\" --input \"" +
              r28_ckpt_ped + "\" --from track_fitter --output \"" + r28_bad_tf + "\" 2>&1",
          out_bad_tf);
      INFO("r28 skipped stage stdout:\n" << out_bad_tf);
      REQUIRE(rc_bad_tf != 0);
      REQUIRE(out_bad_tf.find("spacepoints") != std::string::npos);
      REQUIRE(out_bad_tf.find("missing from upstream schema") != std::string::npos);

      // Case B: Branching DAG `T3_parallel_branches_mux.toml` resume at `direct_mapper` must keep
      // parallel sibling `mux_resolver` when resuming from `zero_suppress` checkpoint.
      const std::string t3_toml =
          (fs::path(MUON_CORE_TOPOLOGIES_DIR) / "T3_parallel_branches_mux.toml").string();
      const std::string t3_full_edm = (fs::path(scratch) / "r28_t3_full.edm").string();
      const std::string t3_full_csv = (fs::path(scratch) / "r28_t3_full.csv").string();
      const std::string t3_zs_edm = (fs::path(scratch) / "r28_t3_zs.edm").string();
      const std::string t3_hj_edm = (fs::path(scratch) / "r28_t3_hj.edm").string();
      const std::string t3_end_edm = (fs::path(scratch) / "r28_t3_end.edm").string();
      const std::string t3_end_csv = (fs::path(scratch) / "r28_t3_end.csv").string();

      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " run --config \"" + t3_toml + "\" --input \"" +
                          dat_path + "\" --output \"" + t3_full_edm + "\"",
                      out_r28) == 0);
      std::string out_t3_full_exp;
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " export --config \"" + t3_toml +
                          "\" --input \"" + t3_full_edm + "\" --output \"" + t3_full_csv + "\"",
                      out_t3_full_exp) == 0);
      const std::size_t t3_full_rows =
          nlohmann::json::parse(out_t3_full_exp).value("rows_exported", 0U);
      REQUIRE(t3_full_rows > 0U);

      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " run --config \"" + t3_toml + "\" --input \"" +
                          dat_path + "\" --until zero_suppress --output \"" + t3_zs_edm + "\"",
                      out_r28) == 0);
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " run --config \"" + t3_toml + "\" --input \"" +
                          t3_zs_edm + "\" --from direct_mapper --until hit_join --output \"" +
                          t3_hj_edm + "\"",
                      out_r28) == 0);
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " run --config \"" + t3_toml + "\" --input \"" +
                          t3_hj_edm + "\" --from strip_cluster --output \"" + t3_end_edm + "\"",
                      out_r28) == 0);
      std::string out_t3_end_exp;
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " export --config \"" + t3_toml +
                          "\" --input \"" + t3_end_edm + "\" --output \"" + t3_end_csv + "\"",
                      out_t3_end_exp) == 0);
      const std::size_t t3_end_rows =
          nlohmann::json::parse(out_t3_end_exp).value("rows_exported", 0U);
      INFO("t3_full_rows=" << t3_full_rows << " t3_end_rows=" << t3_end_rows);
      REQUIRE(t3_end_rows == t3_full_rows);
    }

    // 39. Round 28 P2-1: `RunAlignmentCalibration` insufficient-track Stage-2 failure must NOT be
    //     overwritten by `/chambers` schema validation error.
    {
      const std::string f1_dat = (fs::path(MUON_CORE_FIXTURES_DIR) / "f1_baseline_t0.dat").string();
      std::string out_al_fail;
      const int rc_al_fail = run_cmd(
          std::string(MUON_PIPE_BIN) + " align --config \"" + topo_path + "\" --input \"" +
              f1_dat + "\" --max-segments 1",
          out_al_fail);
      INFO("r28 align fail stdout:\n" << out_al_fail);
      REQUIRE(rc_al_fail != 0);
      const auto j_al_fail = nlohmann::json::parse(out_al_fail);
      REQUIRE(j_al_fail.value("ok", true) == false);
      const std::string al_err = j_al_fail.value("error", std::string{});
      REQUIRE(al_err.find("Stage-2 alignment gate failed") != std::string::npos);
      REQUIRE(al_err.find("Minimum number of items") == std::string::npos);
    }

    // 40. Round 28 P2-2: `muon-pipe tune` infers `detector_model` from active `150fullsys`
    //     conditions when `--detector` is omitted, and `extract`/`build-thresholds` exclude
    //     self-type from `inputs.upstream_conditions`.
    {
      const fs::path t9_topo =
          fs::path(MUON_CORE_TOPOLOGIES_DIR) / "T9_dut_calibration_bench.toml";
      const fs::path f3_dat =
          fs::path(MUON_CORE_CONDITIONS_DIR) /
          "../../../testdata/golden/fx3-gen1-raw/v1/f3_cosmic_150fullsys_4adm.dat";
      if (fs::exists(t9_topo) && fs::exists(f3_dat)) {
        const std::string r28_tune_toml = (fs::path(scratch) / "r28_tune.cond.toml").string();
        std::string out_tune;
        const int rc_tune = run_cmd(
            std::string(MUON_PIPE_BIN) + " tune --config \"" + t9_topo.string() + "\" -i \"" +
                f3_dat.string() + "\" --max-segments 1 --force -o \"" + r28_tune_toml + "\"",
            out_tune);
        INFO("r28 tune rc=" << rc_tune << " stdout:\n" << out_tune);
        REQUIRE(fs::exists(r28_tune_toml));
        v3::ConditionDocument tdoc;
        std::string terr;
        REQUIRE(v3::ParseCondTomlFile(r28_tune_toml, tdoc, terr));
        REQUIRE(tdoc.meta().detector_model == "150fullsys");
      }

      const std::string r28_db = (fs::path(scratch) / "r28_calib.cond.db").string();
      std::string err28;
      REQUIRE(v3::ConditionsEditor::InitStore(r28_db, shentie_pkg, "st-r28", "r28", err28));
      const std::string f1_dat = (fs::path(MUON_CORE_FIXTURES_DIR) / "f1_baseline_t0.dat").string();
      const std::string r28_ped = (fs::path(scratch) / "r28_ped.cond.ecsv").string();
      const std::string r28_thr = (fs::path(scratch) / "r28_thr.cond.ecsv").string();
      std::string out_ex, out_th;
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " extract -i \"" + f1_dat + "\" --db \"" +
                          r28_db + "\" -o \"" + r28_ped + "\"",
                      out_ex) == 0);
      REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " build-thresholds --pedestal \"" + r28_ped +
                          "\" --db \"" + r28_db + "\" -o \"" + r28_thr + "\"",
                      out_th) == 0);

      v3::ConditionDocument pdoc, thdoc;
      REQUIRE(v3::ParseCondEcsvFile(r28_ped, pdoc, err28));
      REQUIRE(pdoc.calibration().has_value());
      REQUIRE(pdoc.calibration()->inputs.upstream_conditions.count("planar.pedestal") == 0U);

      REQUIRE(v3::ParseCondEcsvFile(r28_thr, thdoc, err28));
      REQUIRE(thdoc.calibration().has_value());
      REQUIRE(thdoc.calibration()->inputs.upstream_conditions.count("planar.trigger_threshold") ==
              0U);
      REQUIRE(thdoc.calibration()->inputs.upstream_conditions.count("planar.pedestal") == 1U);
    }

    // 41. Round 29 P1-1: `PipelineCompiler::Compile` with `--from` must bind secondary
    //     sources (`cfg.sources[1..N]`) used by kept stages (e.g. `T5_multi_source_fusion.toml`
    //     `--from multi_sync --input-aux ...`) AND omit unused secondary sources when resuming
    //     downstream of the join (`--from voxel_fusion` without `--input-aux`).
    {
      const std::string t5_toml =
          (fs::path(MUON_CORE_TOPOLOGIES_DIR) / "T5_multi_source_fusion.toml").string();
      const std::string t5_aux_csv = (fs::path(scratch) / "r29_aux.csv").string();
      {
        std::ofstream ofs(t5_aux_csv);
        ofs << "sync_key,timestamp_ns,sensor_id,pos_x_mm,pos_y_mm,pos_z_mm,pitch_deg,roll_deg,yaw_deg,temp_c,pressure_kpa\n";
        for (int i = 0; i < 8; ++i) {
          ofs << i << "," << (1000000 + i * 1000) << ",1,0.0,0.0,0.0,0.0,0.0,0.0,"
              << (24.0 + i * 0.2) << ",101.3\n";
        }
      }
      const std::string demo_plugin_dir =
          (fs::path(MUON_PIPE_BIN).parent_path().parent_path() / "plugins/demo_voxel").string();
      const std::string env_prefix =
          "LD_LIBRARY_PATH=\"" + demo_plugin_dir + ":${LD_LIBRARY_PATH:-}\" ";

      const std::string t5_full = (fs::path(scratch) / "r29_t5_full.edm").string();
      const std::string t5_site = (fs::path(scratch) / "r29_t5_site.edm").string();
      const std::string t5_resumed = (fs::path(scratch) / "r29_t5_resumed.edm").string();
      const std::string t5_sync = (fs::path(scratch) / "r29_t5_sync.edm").string();
      const std::string t5_after = (fs::path(scratch) / "r29_t5_after.edm").string();

      std::string out_t5;
      REQUIRE(run_cmd(env_prefix + std::string(MUON_PIPE_BIN) + " run --config \"" + t5_toml +
                          "\" --input \"" + dat_path + "\" --input-aux \"" + t5_aux_csv +
                          "\" --output \"" + t5_full + "\"",
                      out_t5) == 0);
      REQUIRE(run_cmd(env_prefix + std::string(MUON_PIPE_BIN) + " run --config \"" + t5_toml +
                          "\" --input \"" + dat_path + "\" --input-aux \"" + t5_aux_csv +
                          "\" --until site_transform --output \"" + t5_site + "\"",
                      out_t5) == 0);

      std::string out_t5_res;
      const int rc_t5_res = run_cmd(
          env_prefix + std::string(MUON_PIPE_BIN) + " run --config \"" + t5_toml +
              "\" --input \"" + t5_site + "\" --input-aux \"" + t5_aux_csv +
              "\" --from multi_sync --output \"" + t5_resumed + "\" 2>&1",
          out_t5_res);
      INFO("r29 T5 --from multi_sync stdout:\n" << out_t5_res);
      REQUIRE(rc_t5_res == 0);

      muon::io::EdmInspectSummary ei_full, ei_res;
      std::string ei_err;
      REQUIRE(muon::io::InspectEdmFile(t5_full, ei_full, ei_err));
      REQUIRE(muon::io::InspectEdmFile(t5_resumed, ei_res, ei_err));
      auto has_col = [](const muon::io::EdmInspectSummary& info, const std::string& tag) {
        for (const auto& c : info.columns) {
          if (c.tag == tag) return true;
        }
        return false;
      };
      REQUIRE(has_col(ei_full, "voxels.grid"));
      REQUIRE(has_col(ei_res, "voxels.grid"));
      REQUIRE(ei_res.frame_count == ei_full.frame_count);
      REQUIRE(ei_res.frame_count > 0U);

      // Resuming downstream of `multi_sync` without `--input-aux` must also succeed cleanly.
      REQUIRE(run_cmd(env_prefix + std::string(MUON_PIPE_BIN) + " run --config \"" + t5_toml +
                          "\" --input \"" + dat_path + "\" --input-aux \"" + t5_aux_csv +
                          "\" --until multi_sync --output \"" + t5_sync + "\"",
                      out_t5) == 0);
      std::string out_t5_after;
      const int rc_t5_after = run_cmd(
          env_prefix + std::string(MUON_PIPE_BIN) + " run --config \"" + t5_toml +
              "\" --input \"" + t5_sync + "\" --from voxel_fusion --output \"" + t5_after +
              "\" 2>&1",
          out_t5_after);
      INFO("r29 T5 --from voxel_fusion stdout:\n" << out_t5_after);
      REQUIRE(rc_t5_after == 0);
      muon::io::EdmInspectSummary ei_after;
      REQUIRE(muon::io::InspectEdmFile(t5_after, ei_after, ei_err));
      REQUIRE(has_col(ei_after, "voxels.grid"));
      REQUIRE(ei_after.frame_count == ei_full.frame_count);
    }

    // 42. Round 29 P2-1 & P2-2: `tune` and `align` infer exact `detector_model` from `--db`
    //     for all 4 canonical detectors (`shentie`, `150only`, `150fullsys`, `nankeda`) when
    //     `--detector` is omitted, and strip self-types from `inputs.upstream_conditions`.
    {
      const fs::path f3_dat =
          fs::path(MUON_CORE_CONDITIONS_DIR) /
          "../../../testdata/golden/fx3-gen1-raw/v1/f3_cosmic_150fullsys_4adm.dat";
      std::string err29;
      struct SiteCase {
        std::string pkg_name;
        std::string input_file;
      };
      std::vector<SiteCase> sites{
          {"shentie", dat_path},
          {"150only", dat_path},
      };
      if (fs::exists(f3_dat)) {
        sites.push_back({"150fullsys", f3_dat.string()});
        sites.push_back({"nankeda", f3_dat.string()});
      }

      for (const auto& sc : sites) {
        const std::string pkg_dir = std::string(MUON_CORE_CONDITIONS_DIR) + "/" + sc.pkg_name;
        const std::string db_p = (fs::path(scratch) / ("r29_" + sc.pkg_name + ".cond.db")).string();
        REQUIRE(v3::ConditionsEditor::InitStore(db_p, pkg_dir, "st-" + sc.pkg_name, "r29", err29));

        const std::string tune_p =
            (fs::path(scratch) / ("r29_tune_" + sc.pkg_name + ".cond.toml")).string();
        std::string out_t;
        (void)run_cmd(std::string(MUON_PIPE_BIN) + " tune --config \"" + topo_path + "\" --db \"" +
                          db_p + "\" -i \"" + sc.input_file + "\" --max-segments 1 --force -o \"" +
                          tune_p + "\"",
                      out_t);
        INFO("r29 tune pkg=" << sc.pkg_name << " out:\n" << out_t);
        REQUIRE(fs::exists(tune_p));
        v3::ConditionDocument tdoc;
        REQUIRE(v3::ParseCondTomlFile(tune_p, tdoc, err29));
        REQUIRE(tdoc.meta().detector_model == sc.pkg_name);
        REQUIRE(tdoc.calibration().has_value());
        REQUIRE(tdoc.calibration()->inputs.upstream_conditions.count("planar.chamber_response") ==
                0U);
      }

      const fs::path f4_dat =
          fs::path(MUON_CORE_CONDITIONS_DIR) /
          "../../../testdata/golden/fx3-gen1-raw/v1/f4_cosmic_nankeda_4adm.dat";
      if (fs::exists(f4_dat)) {
        const std::string nankeda_db = (fs::path(scratch) / "r29_nankeda.cond.db").string();
        if (!fs::exists(nankeda_db)) {
          const std::string nankeda_pkg = std::string(MUON_CORE_CONDITIONS_DIR) + "/nankeda";
          REQUIRE(v3::ConditionsEditor::InitStore(nankeda_db, nankeda_pkg, "st-nankeda", "r29",
                                                  err29));
        }
        const std::string al_nk_toml = (fs::path(scratch) / "r29_align_nankeda.cond.toml").string();
        std::string out_al;
        const int rc_al = run_cmd(
            std::string(MUON_PIPE_BIN) + " align --config \"" + topo_path + "\" --db \"" +
                nankeda_db + "\" -i \"" + f4_dat.string() +
                "\" --target-tracks 80 --force -o \"" + al_nk_toml + "\"",
            out_al);
        INFO("r29 align nankeda rc=" << rc_al << " out:\n" << out_al);
        REQUIRE(rc_al == 0);
        REQUIRE(fs::exists(al_nk_toml));
        v3::ConditionDocument adoc;
        REQUIRE(v3::ParseCondTomlFile(al_nk_toml, adoc, err29));
        REQUIRE(adoc.meta().detector_model == "nankeda");
        REQUIRE(adoc.calibration().has_value());
        REQUIRE(adoc.calibration()->inputs.upstream_conditions.count("planar.alignment") == 0U);
      }
    }

    // 43. Post-Round-30 P2 polish regression coverage:
    //     - P2-1: default-constructed `v3::StationContext{}` uses schema-valid `"commissioned_default"`
    //     - R30-P2-1: `extract`, `build-thresholds`, and `publish-pose` infer exact `detector_model`
    //       from `--db` and `--conditions-package` when `--detector` is omitted
    //     - R30-P2-2: `--from` resume `L0_acquisition.segment_files` merges newly attached secondary sources
    //     - R30-P2-3: `--from` resume fails fast when a pruned direct upstream stage's output column
    //       is missing from the checkpoint on an optional-input merger stage
    {
      std::string err30;
      // P2-1: default StationContext validates cleanly against station.context.v1.schema.json
      const auto ctx_codec =
          v3::ConditionTypeRegistry::Instance().FindCodec(v3::StationContext::kTypeId);
      REQUIRE(ctx_codec != nullptr);
      v3::StationContext def_ctx{};
      REQUIRE(def_ctx.origin_tier == "commissioned_default");
      v3::ConditionDocument def_ctx_doc;
      REQUIRE(ctx_codec->Decompile(&def_ctx, m, def_ctx_doc, err30));
      REQUIRE(ctx_codec->Validate(def_ctx_doc, err30));

      // R30-P2-1: extract, build-thresholds, and publish-pose without `--detector`
      const std::string f1_base_dat = std::string(MUON_CORE_FIXTURES_DIR) + "/f1_baseline_t0.dat";
      for (const std::string pkg_name : {"150only", "shentie"}) {
        const std::string pkg_dir = std::string(MUON_CORE_CONDITIONS_DIR) + "/" + pkg_name;
        const std::string db_p = (fs::path(scratch) / ("r30_" + pkg_name + ".cond.db")).string();
        REQUIRE(v3::ConditionsEditor::InitStore(db_p, pkg_dir, "st-" + pkg_name, "r30", err30));

        // extract via --db and via --conditions-package (trailing slash) without --detector
        const std::string ped_db_p =
            (fs::path(scratch) / ("r30_ped_db_" + pkg_name + ".cond.ecsv")).string();
        const std::string ped_pkg_p =
            (fs::path(scratch) / ("r30_ped_pkg_" + pkg_name + ".cond.ecsv")).string();
        std::string cmd_out;
        REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " extract -i \"" + f1_base_dat +
                            "\" --db \"" + db_p + "\" -o \"" + ped_db_p + "\"",
                        cmd_out) == 0);
        REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " extract -i \"" + f1_base_dat +
                            "\" --conditions-package \"" + pkg_dir + "/\" -o \"" + ped_pkg_p +
                            "\"",
                        cmd_out) == 0);
        v3::ConditionDocument ped_db_doc, ped_pkg_doc;
        REQUIRE(v3::ParseCondEcsvFile(ped_db_p, ped_db_doc, err30));
        REQUIRE(v3::ParseCondEcsvFile(ped_pkg_p, ped_pkg_doc, err30));
        REQUIRE(ped_db_doc.meta().detector_model == pkg_name);
        REQUIRE(ped_pkg_doc.meta().detector_model == pkg_name);

        // build-thresholds via --db and via --conditions-package without --detector
        const std::string th_db_p =
            (fs::path(scratch) / ("r30_th_db_" + pkg_name + ".cond.ecsv")).string();
        const std::string th_pkg_p =
            (fs::path(scratch) / ("r30_th_pkg_" + pkg_name + ".cond.ecsv")).string();
        REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " build-thresholds --pedestal \"" + ped_db_p +
                            "\" --db \"" + db_p + "\" -o \"" + th_db_p + "\"",
                        cmd_out) == 0);
        REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " build-thresholds --pedestal \"" +
                            ped_pkg_p + "\" --conditions-package \"" + pkg_dir + "\" -o \"" +
                            th_pkg_p + "\"",
                        cmd_out) == 0);
        v3::ConditionDocument th_db_doc, th_pkg_doc;
        REQUIRE(v3::ParseCondEcsvFile(th_db_p, th_db_doc, err30));
        REQUIRE(v3::ParseCondEcsvFile(th_pkg_p, th_pkg_doc, err30));
        REQUIRE(th_db_doc.meta().detector_model == pkg_name);
        REQUIRE(th_pkg_doc.meta().detector_model == pkg_name);

        // publish-pose via --db + --out-candidate and via --conditions-package without --detector
        const std::string pose_db_p =
            (fs::path(scratch) / ("r30_pose_db_" + pkg_name + ".cond.toml")).string();
        const std::string pose_cand_p =
            (fs::path(scratch) / ("r30_pose_cand_" + pkg_name + ".cond.db")).string();
        const std::string pose_pkg_p =
            (fs::path(scratch) / ("r30_pose_pkg_" + pkg_name + ".cond.toml")).string();
        REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) +
                            " publish-pose --mount-rotation 0,0,0 --db \"" + db_p +
                            "\" --out-candidate \"" + pose_cand_p + "\" -o \"" + pose_db_p + "\"",
                        cmd_out) == 0);
        REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) +
                            " publish-pose --mount-rotation 0,0,0 --conditions-package \"" +
                            pkg_dir + "\" -o \"" + pose_pkg_p + "\"",
                        cmd_out) == 0);
        v3::ConditionDocument pose_db_doc, pose_pkg_doc;
        REQUIRE(v3::ParseCondTomlFile(pose_db_p, pose_db_doc, err30));
        REQUIRE(v3::ParseCondTomlFile(pose_pkg_p, pose_pkg_doc, err30));
        REQUIRE(pose_db_doc.meta().detector_model == pkg_name);
        REQUIRE(pose_pkg_doc.meta().detector_model == pkg_name);
      }

      // R30-P2-2: `--until site_transform` (no `--input-aux`) -> `--from multi_sync --input-aux`
      // records newly attached `aux.csv` inside `L0_acquisition.segment_files`.
      {
        const std::string t5_toml =
            (fs::path(MUON_CORE_TOPOLOGIES_DIR) / "T5_multi_source_fusion.toml").string();
        const std::string aux_csv = (fs::path(scratch) / "r30_aux.csv").string();
        {
          std::ofstream ofs(aux_csv);
          ofs << "sync_key,timestamp_ns,sensor_id,pos_x_mm,pos_y_mm,pos_z_mm,pitch_deg,roll_deg,yaw_deg,temp_c,pressure_kpa\n";
          for (int i = 0; i < 8; ++i) {
            ofs << i << "," << (1000000 + i * 1000) << ",1,0.0,0.0,0.0,0.0,0.0,0.0,25.0,101.3\n";
          }
        }
        const std::string demo_plugin_dir =
            (fs::path(MUON_PIPE_BIN).parent_path().parent_path() / "plugins/demo_voxel").string();
        const std::string env_prefix =
            "LD_LIBRARY_PATH=\"" + demo_plugin_dir + ":${LD_LIBRARY_PATH:-}\" ";
        const std::string site_no_aux = (fs::path(scratch) / "r30_t5_site_no_aux.edm").string();
        const std::string res_with_aux = (fs::path(scratch) / "r30_t5_res_with_aux.edm").string();
        std::string cmd_out;
        REQUIRE(run_cmd(env_prefix + std::string(MUON_PIPE_BIN) + " run --config \"" + t5_toml +
                            "\" --input \"" + dat_path + "\" --until site_transform --output \"" +
                            site_no_aux + "\"",
                        cmd_out) == 0);
        REQUIRE(run_cmd(env_prefix + std::string(MUON_PIPE_BIN) + " run --config \"" + t5_toml +
                            "\" --input \"" + site_no_aux + "\" --input-aux \"" + aux_csv +
                            "\" --from multi_sync --output \"" + res_with_aux + "\"",
                        cmd_out) == 0);
        muon::io::EdmInspectSummary ei_aux;
        REQUIRE(muon::io::InspectEdmFile(res_with_aux, ei_aux, err30));
        REQUIRE(!ei_aux.provenance_json.empty());
        const auto pj = nlohmann::json::parse(ei_aux.provenance_json);
        const auto& segs = pj["layers"]["L0_acquisition"]["segment_files"];
        REQUIRE(segs.is_array());
        bool found_primary = false;
        bool found_aux = false;
        for (const auto& item : segs) {
          const std::string p =
              item.is_object() ? item.value("path", std::string{}) : item.get<std::string>();
          if (p == dat_path) found_primary = true;
          if (p == aux_csv) {
            found_aux = true;
            REQUIRE(item.is_object());
            REQUIRE(item.value("sha256", std::string{}).size() == 64U);
          }
        }
        REQUIRE(found_primary);
        REQUIRE(found_aux);
      }

      // R30-P2-3: `T5_hybrid_planar_tpc.toml` resuming an incomplete checkpoint (missing
      // `spacepoints.planar` from pruned `planar_sp`) at `--from sp_merge` must fail fast.
      {
        const std::string hy_toml =
            (fs::path(MUON_CORE_TOPOLOGIES_DIR) / "T5_hybrid_planar_tpc.toml").string();
        muon::pipeline::PipelineConfig hy_cfg;
        REQUIRE(muon::pipeline::LoadPipelineConfigFromToml(hy_toml, hy_cfg, err30));

        const std::string incomplete_ckpt =
            (fs::path(scratch) / "r30_hy_incomplete_tpc_only.edm").string();
        {
          muon::edm::RegisterBuiltinEdmColumns();
          muon::edm::BatchSchema ckpt_schema;
          const auto ev_slot = ckpt_schema.DeclareColumn(
              "events", muon::edm::EventHeader::kTypeName, "tpc_ckpt", &err30);
          const auto tpc_slot = ckpt_schema.DeclareColumn(
              "hits.tpc", muon::edm::TpcHit3D::kTypeName, "tpc_ckpt", &err30);
          REQUIRE(ev_slot != muon::edm::kInvalidSlotId);
          REQUIRE(tpc_slot != muon::edm::kInvalidSlotId);
          muon::io::EdmBinarySink sink(incomplete_ckpt);
          REQUIRE(sink.Open(ckpt_schema, err30));
          muon::edm::BatchFrame bf(ckpt_schema);
          bf.set_batch_id(1U);
          bf.set_seq_no(1U);
          bf.MarkSlotWritten(ev_slot);
          bf.MarkSlotWritten(tpc_slot);
          REQUIRE(sink.Consume(bf, err30));
          REQUIRE(sink.Close(err30));
        }

        muon::pipeline::CompileOptions copts;
        copts.from_stage = "sp_merge";
        copts.resume_source = std::make_shared<muon::io::EdmFileSource>(incomplete_ckpt);
        std::unique_ptr<muon::pipeline::CompiledPipeline> bad_pipe;
        std::string comp_err;
        REQUIRE(!muon::pipeline::PipelineCompiler::Compile(hy_cfg, copts, bad_pipe, comp_err));
        INFO("R30-P2-3 compile error: " << comp_err);
        REQUIRE(comp_err.find("spacepoints.planar") != std::string::npos);
        REQUIRE(comp_err.find("missing from upstream schema") != std::string::npos);
      }
    }
  }

  std::error_code ec;
  fs::remove_all(scratch, ec);
}

TEST_CASE("muon-pipe sweep parameter grid & relocatable $ORIGIN/../share/muon_core discovery",
          "[v3][cli][sweep][relocatable]") {
  RegisterAll();
  const std::string scratch = MakeScratchDir("sweep_reloc");
  const std::string dat_path = std::string(MUON_CORE_FIXTURES_DIR) + "/f2_cosmic_t0.dat";
  const std::string topo_dir = std::string(MUON_CORE_TOPOLOGIES_DIR);
  const std::string cond_dir = std::string(MUON_CORE_CONDITIONS_DIR);
  const fs::path qc_dir = fs::path(topo_dir).parent_path() / "qc";
  const fs::path contracts_dir = fs::path(topo_dir).parent_path().parent_path() / "contracts";

  auto run_cmd = [](const std::string& cmd, std::string& stdout_str) -> int {
    stdout_str.clear();
    FILE* pipe = ::popen(cmd.c_str(), "r");
    if (!pipe) return -1;
    char buf[4096];
    while (std::fgets(buf, sizeof(buf), pipe) != nullptr) {
      stdout_str += buf;
    }
    const int rc = ::pclose(pipe);
    return WIFEXITED(rc) ? WEXITSTATUS(rc) : -1;
  };

  // 1. `muon-pipe sweep` with bare topology stem `T1_standard_muon` + real 2x2 Cartesian grid
  //    producing real measurable differences across grid points, plus CSV/table/--output/fail-fast.
  {
    const std::string sweep_json_out = scratch + "/sweep_report.json";
    std::string out_json;
    const std::string cmd_sweep =
        std::string(MUON_PIPE_BIN) + " sweep --input \"" + dat_path +
        "\" --config T1_standard_muon"
        " --set zero_suppress.min_signal_adc=20,5000"
        " --set spacepoint_builder.emit_single_axis_points=true,false"
        " --json --output \"" + sweep_json_out + "\"";
    const int rc = run_cmd(cmd_sweep, out_json);
    INFO("sweep --json stdout:\n" << out_json);
    REQUIRE(rc == 0);
    REQUIRE(fs::exists(sweep_json_out));

    const auto sj = nlohmann::json::parse(out_json);
    REQUIRE(sj.value("schema", "") == "muon.pipe.sweep.v1");
    REQUIRE(sj.value("input", "") == dat_path);
    REQUIRE(sj.value("topology", "").find("T1_standard_muon.toml") != std::string::npos);
    REQUIRE(sj.contains("points"));
    REQUIRE(sj["points"].is_array());
    REQUIRE(sj["points"].size() == 4U);

    const auto& p0 = sj["points"][0];
    const auto& p2 = sj["points"][2];
    CHECK(p0["grid_index"].get<std::size_t>() == 0U);
    CHECK(p0["overrides"]["zero_suppress.min_signal_adc"].get<std::int64_t>() == 20);
    CHECK(p0["overrides"]["spacepoint_builder.emit_single_axis_points"].get<bool>() == true);
    CHECK(p0["batches_processed"].get<std::uint64_t>() >= 1U);
    CHECK(p0["events_processed"].get<std::uint64_t>() >= 7U);
    CHECK(p0["hits_total"].get<std::uint64_t>() > 0U);
    CHECK(p0["clusters_total"].get<std::uint64_t>() > 0U);
    CHECK(p0["spacepoints_total"].get<std::uint64_t>() > 0U);
    CHECK(p0["tracks_total"].get<std::uint64_t>() >= 7U);
    CHECK(p0["tracks_per_event"].get<double>() > 0.0);
    CHECK(p0["mean_chi2_ndf"].get<double>() > 0.0);
    CHECK(p0["mean_rmse_mm"].get<double>() > 0.0);
    CHECK(p0["elapsed_ms"].get<double>() > 0.0);

    // High ADC threshold (5000) produces measurably fewer hits and tracks than nominal (20).
    CHECK(p2["grid_index"].get<std::size_t>() == 2U);
    CHECK(p2["overrides"]["zero_suppress.min_signal_adc"].get<std::int64_t>() == 5000);
    CHECK(p2["hits_total"].get<std::uint64_t>() < p0["hits_total"].get<std::uint64_t>());
    CHECK(p2["tracks_total"].get<std::uint64_t>() < p0["tracks_total"].get<std::uint64_t>());

    // Verify table and CSV formatters and fail-fast on unknown stage_id.
    std::string out_csv;
    REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " sweep --input \"" + dat_path +
                        "\" --config T1_standard_muon.toml"
                        " --set zero_suppress.min_signal_adc=20,5000 --format csv",
                    out_csv) == 0);
    CHECK(out_csv.find("grid_index,zero_suppress.min_signal_adc,overrides,batches_processed") !=
          std::string::npos);

    std::string out_tbl;
    REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " sweep --input \"" + dat_path +
                        "\" --set zero_suppress.min_signal_adc=20,5000 --max-batches 1",
                    out_tbl) == 0);
    CHECK(out_tbl.find("muon-pipe sweep") != std::string::npos);
    CHECK(out_tbl.find("mean_chi2_ndf") != std::string::npos);

    std::string out_bad_stage;
    REQUIRE(run_cmd(std::string(MUON_PIPE_BIN) + " sweep --input \"" + dat_path +
                        "\" --set nonexistent_stage.foo=1,2 --json 2>&1",
                    out_bad_stage) != 0);
    CHECK(out_bad_stage.find("unknown stage_id 'nonexistent_stage'") != std::string::npos);
  }

  // 2. Relocated `cmake --install` prefix (`$ORIGIN/../lib` + `$ORIGIN/../share/muon_core/...`)
  //    outside `core/` invoked with working directory `/tmp` (`cd /tmp`).
  {
    const fs::path reloc_prefix = fs::path(scratch) / "relocated_oem_prefix";
    const fs::path core_bdir = fs::path(MUON_PIPE_BIN).parent_path().parent_path();
    std::string inst_out;
    const int rc_inst = run_cmd(
        "cmake --install \"" + core_bdir.string() + "\" --prefix \"" + reloc_prefix.string() + "\"",
        inst_out);
    INFO("cmake --install stdout:\n" << inst_out);
    REQUIRE(rc_inst == 0);

    const fs::path reloc_exe = reloc_prefix / "bin" / "muon-pipe";
    const fs::path reloc_share = reloc_prefix / "share" / "muon_core";
    REQUIRE(fs::exists(reloc_exe));
    REQUIRE(fs::is_directory(reloc_share / "topologies"));

    // Also add a relocated-only topology & QC profile that do NOT exist anywhere in the workspace
    // source tree to prove `$ORIGIN/../share/muon_core` takes strict precedence with zero source fallback.
    fs::copy_file(reloc_share / "topologies" / "T1_standard_muon.toml",
                  reloc_share / "topologies" / "T_reloc_only_oem.toml",
                  fs::copy_options::overwrite_existing);
    {
      std::ofstream qcf(reloc_share / "qc" / "reloc_only_bench.toml");
      qcf << "profile_id = \"reloc_only_bench\"\n"
          << "description = \"Relocated share/muon_core/qc profile test\"\n"
          << "min_events_qc = 5\n"
          << "min_tracks_qc = 3\n"
          << "enable_angular_tvd_check = false\n";
    }

    const std::string expected_reloc_t1 =
        fs::weakly_canonical(reloc_share / "topologies" / "T1_standard_muon.toml").string();
    const std::string expected_reloc_custom =
        fs::weakly_canonical(reloc_share / "topologies" / "T_reloc_only_oem.toml").string();
    const std::string expected_reloc_shentie =
        fs::weakly_canonical(reloc_share / "conditions" / "shentie").string();

    // (a) Invoke relocated muon-pipe from `/tmp` with bare `--config T1_standard_muon`.
    std::string out_reloc;
    const int rc_reloc = run_cmd(
        "cd /tmp && \"" + reloc_exe.string() + "\" sweep --input \"" + dat_path +
            "\" --config T1_standard_muon --set zero_suppress.min_signal_adc=20,5000 --json",
        out_reloc);
    INFO("relocated sweep stdout:\n" << out_reloc);
    REQUIRE(rc_reloc == 0);
    const auto rj = nlohmann::json::parse(out_reloc);
    CHECK(rj.value("schema", "") == "muon.pipe.sweep.v1");
    CHECK(fs::weakly_canonical(rj.at("topology").get<std::string>()).string() == expected_reloc_t1);
    REQUIRE(rj["points"].size() == 2U);
    CHECK(rj["points"][0]["tracks_total"].get<std::uint64_t>() >= 7U);
    CHECK(rj["points"][1]["tracks_total"].get<std::uint64_t>() <
          rj["points"][0]["tracks_total"].get<std::uint64_t>());

    // (b) Invoke relocated muon-pipe from `/tmp` with relocated-only topology stem & `--detector shentie`
    //     plus relocated-only QC profile, verifying `$ORIGIN/../share/muon_core/{topologies,conditions,qc}`.
    std::string out_custom;
    const int rc_custom = run_cmd(
        "cd /tmp && \"" + reloc_exe.string() + "\" sweep --input \"" + dat_path +
            "\" --config T_reloc_only_oem --detector shentie"
            " --set track_fitter.max_rmse_mm=3.0,0.02 --json",
        out_custom);
    INFO("relocated custom topology stdout:\n" << out_custom);
    REQUIRE(rc_custom == 0);
    const auto cj = nlohmann::json::parse(out_custom);
    CHECK(fs::weakly_canonical(cj.at("topology").get<std::string>()).string() ==
          expected_reloc_custom);
    REQUIRE(cj["points"].size() == 2U);
    CHECK(cj["points"][0]["tracks_total"].get<std::uint64_t>() >= 7U);

    std::string out_qc;
    const int rc_qc = run_cmd(
        "cd /tmp && \"" + reloc_exe.string() + "\" qc -r \"" + dat_path +
            "\" --profile reloc_only_bench",
        out_qc);
    INFO("relocated qc stdout:\n" << out_qc);
    REQUIRE(rc_qc == 0);
    const auto qj = nlohmann::json::parse(out_qc);
    CHECK(qj.value("profile_id", "") == "reloc_only_bench");
    REQUIRE(qj.contains("conditions_receipt"));
    bool saw_reloc_conditions_target = false;
    for (const auto& e : qj["conditions_receipt"]["entries"]) {
      const std::string st = e.value("source_target", "");
      if (!st.empty() && fs::exists(st) &&
          fs::weakly_canonical(st).string() == expected_reloc_shentie) {
        saw_reloc_conditions_target = true;
      }
    }
    CHECK(saw_reloc_conditions_target);
  }

  std::error_code ec;
  fs::remove_all(scratch, ec);
}
#endif

TEST_CASE("McapFileSource & McapChunkSource O(1) bounded-memory lazy streaming",
          "[v3][mcap][streaming]") {
  RegisterAll();
  const std::string scratch = MakeScratchDir("streaming");
  const std::string f2_dat = std::string(MUON_CORE_FIXTURES_DIR) + "/f2_cosmic_t0.dat";
  const std::string mcap_path = scratch + "/streamed_multi_batch.mcap";

  std::string err;
  // Write small 4-frame MCAP messages so the file spans many MCAP messages and batches.
  REQUIRE(ConvertDatToMcap(f2_dat, mcap_path, "stream-bounded-test", /*frames_per_message=*/4U, err,
                           1781409600000000000ULL));

  McapInspectSummary summary{};
  REQUIRE(InspectMcapFile(mcap_path, summary, err));
  REQUIRE(summary.raw_frame_messages > 4U);

  BatchSchema schema;
  McapFileSource src(mcap_path, /*frames_per_batch=*/4U);
  REQUIRE(src.DeclareOutputColumns(schema, "mcap_src", err));
  REQUIRE(src.Open(schema, err));

  // Verify Open() did NOT pre-buffer raw-frame batches in memory!
  CHECK(src.BufferedBatchesCount() == 0U);
  CHECK(src.TotalBatchesRead() == 0U);

  std::uint64_t total_frames_streamed = 0U;
  std::size_t max_buffered = 0U;
  while (true) {
    BatchFrame frame(schema);
    std::uint64_t bid = 0, seq = 0, ek = 0;
    bool eof = false;
    REQUIRE(src.NextBatch(frame, bid, seq, ek, eof, err));
    max_buffered = std::max(max_buffered, src.BufferedBatchesCount());
    if (eof) break;
    const SlotId sid = schema.FindSlot("raw.bytes");
    REQUIRE(sid != kInvalidSlotId);
    for (const auto& s : frame.ConstColumn<RawBytesSlice>(sid).rows()) {
      total_frames_streamed += s.frame_count;
    }
  }
  CHECK(max_buffered <= 2U);
  CHECK(total_frames_streamed == summary.fx3_frames);
  CHECK(src.TotalBatchesRead() >= 4U);
  src.Close();

  // Also verify McapChunkSource streams every raw message lazily with identical byte count.
  McapChunkSource chunk_src(mcap_path);
  REQUIRE(chunk_src.Open());
  std::uint64_t chunk_msgs = 0U;
  std::uint64_t chunk_bytes = 0U;
  while (true) {
    muon::preprocess::RawStreamChunk ck{};
    const auto st = chunk_src.Read(ck, 0);
    if (st == muon::preprocess::RawReadStatus::kEndOfStream) break;
    REQUIRE(st == muon::preprocess::RawReadStatus::kOk);
    ++chunk_msgs;
    chunk_bytes += ck.bytes.size();
  }
  CHECK(chunk_msgs == summary.raw_frame_messages);
  CHECK(chunk_bytes == summary.raw_bytes_total);
  chunk_src.Close();

  std::error_code ec;
  fs::remove_all(scratch, ec);
}

TEST_CASE("Muon::Io ExportDatasetToFile capability contract and native ROOT/Parquet readback",
          "[v3][io][export]") {
  RegisterAll();
  const std::string scratch = MakeScratchDir("export_parity");

  DatasetExportRequest base_req{};
  base_req.run_id = "run_export_verify";
  base_req.coordinate_frame = "detector";
  base_req.pose_source = "conditions.v3";
  base_req.provenance_json = R"({"schema":"muon.provenance.v1","run_id":"run_export_verify"})";

  for (std::uint32_t i = 0U; i < 4U; ++i) {
    ArrowExportTrackRow row{};
    row.track.event_key = static_cast<std::uint64_t>(100U + i);
    row.track.trigger_id = 1000U + i;
    row.track.t0_ns = 1781409600000000000ULL + static_cast<std::uint64_t>(i) * 1000ULL;
    row.track.ref_z_mm = 0.0;
    row.track.x0_mm = 5.0 * static_cast<double>(i);
    row.track.y0_mm = -3.0 * static_cast<double>(i);
    row.track.kx = 0.1 * static_cast<double>(i + 1U);
    row.track.ky = -0.05 * static_cast<double>(i + 1U);
    row.track.theta_deg = 12.5 + 4.0 * static_cast<double>(i);
    row.track.phi_deg = 30.0 * static_cast<double>(i);
    row.track.rmse_x_mm = 0.12;
    row.track.rmse_y_mm = 0.09;
    row.track.chi2 = 1.4;
    row.track.ndf = 2U;
    row.track.n_layers_x = 3U;
    row.track.n_layers_y = 3U;
    row.track.quality_flags = 1U;
    row.file_index = 0U;
    row.source_file = "f2_cosmic_t0.dat";
    row.utc_timestamp_ns = row.track.t0_ns;
    row.timestamp_quality = "SYNCED";
    base_req.track_rows.push_back(row);
    base_req.track_charges_fc.push_back(42.5 + static_cast<double>(i));
  }

  for (const char* always_fmt : {"csv", "arrow", "json", "svg"}) {
    REQUIRE(IsExportFormatCompiled(always_fmt));
    DatasetExportRequest req = base_req;
    req.format = always_fmt;
    req.output_path = scratch + "/tracks_out." + always_fmt;
    const auto res = ExportDatasetToFile(req);
    INFO("format=" << always_fmt << " err=" << res.error);
    REQUIRE(res.ok);
    CHECK(res.bytes_written > 0U);
  }

  // Native CERN ROOT backend (`-DMUON_WITH_ROOT=ON`) vs honest disabled reporting (`OFF`).
  {
    DatasetExportRequest rreq = base_req;
    rreq.format = "root";
    rreq.output_path = scratch + "/tracks_out.root";
    const auto rres = ExportDatasetToFile(rreq);
#if defined(MUON_WITH_ROOT) && MUON_WITH_ROOT
    REQUIRE(IsExportFormatCompiled("root"));
    INFO("root err=" << rres.error);
    REQUIRE(rres.ok);
    REQUIRE(rres.bytes_written > 0U);

    TFile rf(rreq.output_path.c_str(), "READ");
    REQUIRE(!rf.IsZombie());
    REQUIRE(rf.IsOpen());
    auto* tree = dynamic_cast<TTree*>(rf.Get("tracks"));
    auto* hz = dynamic_cast<TH1D*>(rf.Get("h_zenith"));
    auto* hc = dynamic_cast<TH1D*>(rf.Get("h_charge"));
    auto* hr = dynamic_cast<TH1D*>(rf.Get("h_residual"));
    auto* prov = dynamic_cast<TNamed*>(rf.Get("muon_provenance_v1"));
    REQUIRE(tree != nullptr);
    REQUIRE(hz != nullptr);
    REQUIRE(hc != nullptr);
    REQUIRE(hr != nullptr);
    REQUIRE(prov != nullptr);
    CHECK(tree->GetEntries() == 4);
    CHECK(tree->GetListOfBranches()->GetEntries() == 16);
    CHECK(std::string(prov->GetTitle()) == base_req.provenance_json);
    rf.Close();
#else
    CHECK_FALSE(IsExportFormatCompiled("root"));
    CHECK_FALSE(rres.ok);
    CHECK(rres.error.find("-DMUON_WITH_ROOT") != std::string::npos);
#endif
  }

  // Native Apache Parquet backend (`-DMUON_WITH_ARROW=ON`) vs honest disabled reporting (`OFF`).
  {
    DatasetExportRequest preq = base_req;
    preq.format = "parquet";
    preq.output_path = scratch + "/tracks_out.parquet";
    const auto pres = ExportDatasetToFile(preq);
#if defined(MUON_WITH_ARROW) && MUON_WITH_ARROW
    REQUIRE(IsExportFormatCompiled("parquet"));
    INFO("parquet err=" << pres.error);
    REQUIRE(pres.ok);
    REQUIRE(pres.bytes_written > 0U);

    auto infile_res = arrow::io::ReadableFile::Open(preq.output_path);
    REQUIRE(infile_res.ok());
    auto reader_res = parquet::arrow::OpenFile(*infile_res, arrow::default_memory_pool());
    REQUIRE(reader_res.ok());
    std::shared_ptr<arrow::Table> table;
    REQUIRE((*reader_res)->ReadTable(&table).ok());
    REQUIRE(table != nullptr);
    CHECK(table->num_rows() == 4);
    CHECK(table->num_columns() == 21);
    const auto meta = table->schema()->metadata();
    REQUIRE(meta != nullptr);
    auto prov_res = meta->Get("muon.provenance.v1");
    REQUIRE(prov_res.ok());
    CHECK(*prov_res == base_req.provenance_json);
    auto frame_res = meta->Get("muon.coordinate_frame");
    REQUIRE(frame_res.ok());
    CHECK(*frame_res == "detector");
#else
    CHECK_FALSE(IsExportFormatCompiled("parquet"));
    CHECK_FALSE(pres.ok);
    CHECK(pres.error.find("-DMUON_WITH_ARROW") != std::string::npos);
#endif
  }

  std::error_code ec;
  fs::remove_all(scratch, ec);
}

TEST_CASE("BENCH-QUAL-05: muon-pipe build-thresholds rejects invalid --policy and non-positive --k-sigma with rc=2",
          "[core][cli][build-thresholds]") {
  const std::string scratch = MakeScratchDir("muon_core_build_th_cli_neg");
  const std::string ped_csv = scratch + "/ped.csv";
  {
    std::ofstream ofs(ped_csv);
    ofs << "adm,chip,ch,n_samples,mean_adc,sigma_adc,quality_flag\n"
        << "0,0,0,1000,16384.0,50.0,good\n";
  }
  const std::string out_th = scratch + "/th.cond.ecsv";

  auto run_status = [](const std::string& cmd) -> int {
    const int st = std::system(cmd.c_str());
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
  };

  const int rc_bad_policy = run_status(
      std::string(MUON_PIPE_BIN) + " build-thresholds --pedestal \"" + ped_csv +
      "\" --policy invalid_policy_xyz -o \"" + out_th + "\" >/dev/null 2>&1");
  CHECK(rc_bad_policy == 2);
  CHECK_FALSE(fs::exists(out_th));

  const int rc_neg_ksigma = run_status(
      std::string(MUON_PIPE_BIN) + " build-thresholds --pedestal \"" + ped_csv +
      "\" --k-sigma -4.0 -o \"" + out_th + "\" >/dev/null 2>&1");
  CHECK(rc_neg_ksigma == 2);
  CHECK_FALSE(fs::exists(out_th));

  const int rc_zero_ksigma = run_status(
      std::string(MUON_PIPE_BIN) + " build-thresholds --pedestal \"" + ped_csv +
      "\" --k-sigma 0.0 -o \"" + out_th + "\" >/dev/null 2>&1");
  CHECK(rc_zero_ksigma == 2);
  CHECK_FALSE(fs::exists(out_th));

  std::error_code ec;
  fs::remove_all(scratch, ec);
}
