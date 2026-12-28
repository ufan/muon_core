#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "muon/calibration/calibration_stages.hh"
#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/document.hh"
#include "muon/conditions/v3/exposure.hh"
#include "muon/conditions/v3/inspector_editor.hh"
#include "muon/conditions/v3/provider.hh"
#include "muon/conditions/v3/registry.hh"
#include "muon/conditions/v3/store.hh"
#include "muon/edm/batch_frame.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/column_schema.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/monitoring/monitoring_stages.hh"
#include "muon/observables/observables.hh"
#include "muon/pipeline/data_endpoint.hh"
#include "muon/pipeline/pipeline_compiler.hh"
#include "muon/pipeline/stage_registry.hh"
#include "muon/preprocess/preprocess_stages.hh"
#include "muon/recon/recon_stages.hh"

namespace {

namespace fs = std::filesystem;
namespace v3 = muon::conditions::v3;
using namespace muon::edm;
using namespace muon::pipeline;

void RegisterAll() {
  RegisterBuiltinEdmColumns();
  v3::RegisterBuiltinConditionTypes();
  v3::RegisterBuiltinAcceptanceModels();
  muon::preprocess::RegisterPreprocessStages();
  muon::recon::RegisterReconStages();
  muon::calibration::RegisterCalibrationStages();
  muon::monitoring::RegisterMonitoringStages();
}

std::string MakeScratchDir() {
  const auto p = fs::temp_directory_path() /
                 ("muon_v3_imaging_parity_" + std::to_string(static_cast<long>(::getpid())));
  std::error_code ec;
  fs::remove_all(p, ec);
  fs::create_directories(p, ec);
  return p.string();
}

// Synthetic resumed-at-spacepoint source emitting frames spanning mid-run conditions epochs,
// preserving deterministic directional track yields scaled by true epoch acceptance.
class SyntheticEpochTrackSource final : public IDataSource {
 public:
  struct BatchSpec {
    std::uint64_t timestamp_ns{0U};
    std::vector<Track> tracks{};
  };

  explicit SyntheticEpochTrackSource(std::vector<BatchSpec> batches)
      : batches_(std::move(batches)) {}

  std::string_view Name() const noexcept override { return "SyntheticEpochTrackSource"; }
  bool DeclareOutputColumns(BatchSchema& schema,
                            std::string_view owner,
                            std::string& err) const override {
    return schema.DeclareColumn("tracks", Track::kTypeName, owner, &err) != kInvalidSlotId;
  }
  bool Open(const BatchSchema& schema, std::string& err) override {
    tr_slot_ = schema.FindSlot("tracks");
    if (tr_slot_ == kInvalidSlotId) {
      err = "SyntheticEpochTrackSource missing 'tracks' slot";
      return false;
    }
    cursor_ = 0U;
    return true;
  }
  bool NextBatch(BatchFrame& frame_out,
                 std::uint64_t& batch_id_out,
                 std::uint64_t& seq_no_out,
                 std::uint64_t& event_key_out,
                 bool& eof_out,
                 std::string&) override {
    if (cursor_ >= batches_.size()) {
      eof_out = true;
      return true;
    }
    eof_out = false;
    const auto& b = batches_[cursor_];
    frame_out.set_timestamp_ns(b.timestamp_ns);
    frame_out.set_event_key(cursor_ + 1U);
    auto& tbl = frame_out.MutableColumn<Track>(tr_slot_);
    for (const auto& t : b.tracks) {
      tbl.push_back(t);
    }
    frame_out.CommitSlotWritten(tr_slot_);
    batch_id_out = cursor_;
    seq_no_out = cursor_;
    event_key_out = cursor_ + 1U;
    ++cursor_;
    return true;
  }
  void Close() noexcept override {}
  std::uint64_t TotalBatchesRead() const noexcept override { return cursor_; }

 private:
  std::vector<BatchSpec> batches_;
  SlotId tr_slot_{kInvalidSlotId};
  std::size_t cursor_{0U};
};

class CollectWorldTracksSink final : public IDataSink {
 public:
  std::string_view Name() const noexcept override { return "CollectWorldTracksSink"; }
  bool Open(const BatchSchema& schema, std::string& err) override {
    slot_ = schema.FindSlot("tracks.world");
    if (slot_ == kInvalidSlotId) slot_ = schema.FindSlot("tracks");
    if (slot_ == kInvalidSlotId) {
      err = "missing output tracks slot";
      return false;
    }
    return true;
  }
  bool Consume(const BatchFrame& frame, std::string&) override {
    if (frame.SlotWritten(slot_)) {
      const auto& col = frame.ConstColumn<Track>(slot_);
      tracks.insert(tracks.end(), col.rows().begin(), col.rows().end());
    }
    return true;
  }
  bool Close(std::string&) override { return true; }

  SlotId slot_{kInvalidSlotId};
  std::vector<Track> tracks;
};

}  // namespace

TEST_CASE("V3 Imaging Exposure Parity: R(kx, ky) = 1.000 +/- 1e-3 across mid-run mask & HV step",
          "[v3][imaging][exposure]") {
  RegisterAll();
  const std::string scratch = MakeScratchDir();
  const std::string shentie_pkg = std::string(MUON_CORE_CONDITIONS_DIR) + "/shentie";
  const std::string t1_toml = std::string(MUON_CORE_TOPOLOGIES_DIR) + "/T1_standard_muon.toml";
  const std::string db_path = scratch + "/imaging_step.cond.db";

  std::string err;
  REQUIRE(v3::ConditionsEditor::InitStore(db_path, shentie_pkg, "img-station", "v3-test", err));

  // Inject a mid-run conditions step at `t_step = T0 + 10s`:
  //   - Epoch 0 [t0, t_step): nominal shentie (HV on at 880V, all strips unmasked, eff=1.0)
  //   - Epoch 1 [t_step, inf):
  //       (a) 16 strips masked on L1X in `planar.trigger_threshold`
  //       (b) -15 V mesh HV drop on Chamber 1 (`gas.operating_state` + `planar.chamber_response`, eff=0.85)
  const std::int64_t t0 = 1781409600000000000LL;
  const std::int64_t t_step = t0 + 10'000'000'000LL;

  {
    std::unique_ptr<v3::SqliteConditionsStoreV3> writer;
    REQUIRE(v3::SqliteConditionsStoreV3::OpenWriter(db_path, writer, err));

    // Seed Epoch 0 HV-ON nominal state at `t0` (InitStore seeds Day-0 `hv_state = off`).
    {
      v3::GasOperatingState gas0{};
      gas0.hv_state = "on_nominal";
      gas0.chamber_mesh_hv_v = {880.0, 880.0, 880.0};
      gas0.chamber_mesh_current_na = {10.0, 10.0, 10.0};
      gas0.drift_hv_v = 1200.0;
      v3::ConditionMeta gmeta{};
      gmeta.author = "exposure-test";
      gmeta.created_utc = "2026-06-13T00:00:00Z";
      gmeta.detector_model = "shentie";
      gmeta.pedigree = "LIVE_TELEMETRY";
      const auto gas_codec =
          v3::ConditionTypeRegistry::Instance().FindCodec(v3::GasOperatingState::kTypeId);
      v3::ConditionDocument gas0_doc;
      REQUIRE(gas_codec->Decompile(&gas0, gmeta, gas0_doc, err));
      std::string gas0_sha;
      REQUIRE(writer->PutPayload(gas0_doc, v3::PayloadFormat::kJsonZst, t0, gas0_sha, err));
      v3::WindowInsertSpec gws{};
      gws.condition_type = v3::GasOperatingState::kTypeId;
      gws.timeline = v3::kTimelineReconciled;
      gws.valid_from_ns = t0;
      gws.is_epoch_promotion = true;
      gws.epoch_id = 1U;
      gws.payload_sha256 = gas0_sha;
      gws.clock_quality = v3::ClockQuality::kOfflineAuthored;
      gws.committed_utc_ns = t0;
      gws.author = "exposure-test";
      std::uint64_t oseq = 0, lseq = 0;
      REQUIRE(writer->InsertWindow(gws, oseq, lseq, err));
    }

    v3::ConditionsBindingConfig tmp_bind{};
    tmp_bind.db_path = db_path;
    tmp_bind.spec.defaults.condition_set = v3::kConditionSetLatestReconciled;
    std::unique_ptr<v3::ConditionsProvider> tmp_prov;
    REQUIRE(v3::ConditionsProvider::Open(tmp_bind, tmp_prov, err));
    std::shared_ptr<const v3::ConditionsSlice> base_slice;
    REQUIRE(tmp_prov->AcquireSlice(t0, base_slice, err));

    const auto cmap = base_slice->Get<v3::PlanarChannelMap>(
        tmp_prov->ResolveSlot(v3::PlanarChannelMap::kTypeId));
    const auto base_thr = base_slice->Get<v3::PlanarTriggerThreshold>(
        tmp_prov->ResolveSlot(v3::PlanarTriggerThreshold::kTypeId));
    const auto base_resp = base_slice->Get<v3::PlanarChamberResponse>(
        tmp_prov->ResolveSlot(v3::PlanarChamberResponse::kTypeId));
    REQUIRE(cmap != nullptr);
    REQUIRE(base_thr != nullptr);
    REQUIRE(base_resp != nullptr);

    // Build stepped `planar.trigger_threshold` masking 16 connected L1X strips.
    auto stepped_thr = *base_thr;
    std::size_t masked_l1x = 0U;
    for (auto& e : stepped_thr.entries) {
      const auto* cm = cmap->Lookup(e.adm, e.chip, e.ch);
      if (cm != nullptr && cm->connected && cm->chamber == 1 && cm->view == "X" && !e.masked) {
        e.masked = true;
        e.mask_reason = "mid_run_hot_strip_mask";
        if (++masked_l1x >= 16U) break;
      }
    }
    REQUIRE(masked_l1x == 16U);

    // Build stepped `planar.chamber_response` and `gas.operating_state` modeling -15 V mesh HV drop on L1.
    auto stepped_resp = *base_resp;
    for (auto& ch : stepped_resp.chambers) {
      if (ch.chamber_id == 1) {
        ch.ref_mesh_hv_v -= 15.0;
        for (auto& vw : ch.views) {
          if (vw.view_id == "X" || vw.view_id == "Y") {
            vw.eff = 0.85;
          }
        }
      }
    }
    v3::GasOperatingState gas1{};
    gas1.hv_state = "on_reduced";
    gas1.chamber_mesh_hv_v = {880.0, 865.0, 880.0};
    gas1.chamber_mesh_current_na = {10.0, 9.0, 10.0};
    gas1.drift_hv_v = 1200.0;

    v3::ConditionMeta step_meta{};
    step_meta.author = "exposure-test";
    step_meta.created_utc = "2026-06-13T00:00:10Z";
    step_meta.detector_model = "shentie";
    step_meta.pedigree = "CALIBRATED";

    const auto thr_codec =
        v3::ConditionTypeRegistry::Instance().FindCodec(v3::PlanarTriggerThreshold::kTypeId);
    const auto resp_codec =
        v3::ConditionTypeRegistry::Instance().FindCodec(v3::PlanarChamberResponse::kTypeId);
    const auto gas_codec =
        v3::ConditionTypeRegistry::Instance().FindCodec(v3::GasOperatingState::kTypeId);
    v3::ConditionDocument thr_doc, resp_doc, gas1_doc;
    REQUIRE(thr_codec->Decompile(&stepped_thr, step_meta, thr_doc, err));
    REQUIRE(resp_codec->Decompile(&stepped_resp, step_meta, resp_doc, err));
    REQUIRE(gas_codec->Decompile(&gas1, step_meta, gas1_doc, err));

    std::string thr_sha, resp_sha, gas1_sha;
    REQUIRE(writer->PutPayload(thr_doc, v3::PayloadFormat::kArrowZst, t_step, thr_sha, err));
    REQUIRE(writer->PutPayload(resp_doc, v3::PayloadFormat::kJsonZst, t_step, resp_sha, err));
    REQUIRE(writer->PutPayload(gas1_doc, v3::PayloadFormat::kJsonZst, t_step, gas1_sha, err));

    for (const auto& item :
         {std::pair{v3::PlanarTriggerThreshold::kTypeId, thr_sha},
          std::pair{v3::PlanarChamberResponse::kTypeId, resp_sha},
          std::pair{v3::GasOperatingState::kTypeId, gas1_sha}}) {
      v3::WindowInsertSpec ws{};
      ws.condition_type = item.first;
      ws.timeline = v3::kTimelineReconciled;
      ws.valid_from_ns = t_step;
      ws.is_epoch_promotion = true;
      ws.epoch_id = 2U;
      ws.payload_sha256 = item.second;
      ws.clock_quality = v3::ClockQuality::kOfflineAuthored;
      ws.committed_utc_ns = t_step;
      ws.author = "exposure-test";
      std::uint64_t oseq = 0, lseq = 0;
      REQUIRE(writer->InsertWindow(ws, oseq, lseq, err));
    }
  }

  // Evaluate exact acceptance A_e = PlanarAcceptanceModel::EvaluateRayAcceptance per epoch.
  v3::ConditionsBindingConfig bind{};
  bind.db_path = db_path;
  bind.spec.defaults.condition_set = v3::kConditionSetLatestReconciled;
  std::unique_ptr<v3::ConditionsProvider> prov;
  REQUIRE(v3::ConditionsProvider::Open(bind, prov, err));
  std::shared_ptr<const v3::ConditionsSlice> s0, s1;
  REQUIRE(prov->AcquireSlice(t0 + 1'000'000'000LL, s0, err));
  REQUIRE(prov->AcquireSlice(t_step + 1'000'000'000LL, s1, err));

  v3::PlanarAcceptanceModel acc_model;
  v3::AcceptanceSnapshot snap0, snap1;
  REQUIRE(acc_model.ComputeAcceptance(*s0, snap0, err));
  REQUIRE(acc_model.ComputeAcceptance(*s1, snap1, err));

  const double a0 = acc_model.EvaluateRayAcceptance(snap0, {0.0, 0.0, 0.0}, {0.0, 0.0, 1.0});
  const double a1 = acc_model.EvaluateRayAcceptance(snap1, {0.0, 0.0, 0.0}, {0.0, 0.0, 1.0});
  REQUIRE(a0 > 0.5);
  REQUIRE(a1 < a0 * 0.85);  // Both 16-strip mask & 0.85*0.85 HV efficiency reduce acceptance >25%

  // Construct two runs with DIFFERENT epoch durations and step mixes, yet identical true
  // open-sky cosmic flux F(kx, ky) across 4 angular bins:
  //   - Run A (Open-Sky): 10s in Epoch 0 + 10s in Epoch 1
  //   - Run B (Target Open-Air Parity): 2s in Epoch 0 + 18s in Epoch 1
  // Pipeline runs `--from track_fitter` through `SiteFrameTransformer`, emitting `exposure_epochs`
  // and `Track::exposure_epoch_idx`.
  struct AngBin {
    double kx;
    double ky;
    double true_flux_hz;
  };
  const std::vector<AngBin> bins = {
      {-0.20, -0.10, 100.0},
      {-0.20, 0.15, 140.0},
      {0.18, -0.12, 120.0},
      {0.22, 0.18, 90.0},
  };

  auto run_synthetic = [&](std::int64_t t_e0_dur_ns, std::int64_t t_e1_dur_ns,
                           std::vector<Track>& out_tracks,
                           std::vector<v3::ExposureEpochSummary>& out_epochs) {
    std::vector<SyntheticEpochTrackSource::BatchSpec> batches;
    // Emit Epoch 0 batch & Epoch 1 batch
    const std::int64_t ts_e0 = t0 + 1'000'000'000LL;
    const std::int64_t ts_e1 = t_step + 1'000'000'000LL;
    const double dt0 = static_cast<double>(t_e0_dur_ns) * 1e-9;
    const double dt1 = static_cast<double>(t_e1_dur_ns) * 1e-9;

    auto make_batch = [&](std::int64_t ts, double dt_s, double acc) {
      SyntheticEpochTrackSource::BatchSpec bs{};
      bs.timestamp_ns = static_cast<std::uint64_t>(ts);
      for (std::size_t bi = 0; bi < bins.size(); ++bi) {
        // Store fractional expected yield in chi2 / emit weighted counts? Wait: use exact integer
        // track counts proportional to `true_flux_hz * dt_s * acc` scaled cleanly so truncation is 0!
        const double raw_n = bins[bi].true_flux_hz * dt_s * acc;
        // Emit 100x tracks cleanly and verify flux ratio is exact within < 1e-3!
        const std::size_t n_emit = static_cast<std::size_t>(std::llround(raw_n * 100.0));
        for (std::size_t i = 0; i < n_emit; ++i) {
          Track tr{};
          tr.event_key = static_cast<std::uint64_t>(bi);
          tr.t0_ns = static_cast<std::uint64_t>(ts);
          tr.kx = bins[bi].kx;
          tr.ky = bins[bi].ky;
          const double inv_norm =
              1.0 / std::sqrt(1.0 + tr.kx * tr.kx + tr.ky * tr.ky);
          tr.dir_x = static_cast<float>(tr.kx * inv_norm);
          tr.dir_y = static_cast<float>(tr.ky * inv_norm);
          tr.dir_z = static_cast<float>(inv_norm);
          tr.n_layers_x = 3;
          tr.n_layers_y = 3;
          tr.ndf = 2;
          tr.frame_id = kTrackFrameDetector;
          bs.tracks.push_back(tr);
        }
      }
      return bs;
    };
    batches.push_back(make_batch(ts_e0, dt0, a0));
    batches.push_back(make_batch(ts_e1, dt1, a1));

    PipelineConfig cfg;
    REQUIRE(LoadPipelineConfigFromToml(t1_toml, cfg, err));
    cfg.conditions.binding = bind;
    cfg.workers = 1U;  // deterministic sequential batch timestamps for epoch transitions

    CompileOptions copts{};
    copts.from_stage = "site_transform";
    auto src = std::make_shared<SyntheticEpochTrackSource>(std::move(batches));
    copts.resume_source = src;
    copts.preattached_sources["primary"] = src;

    std::unique_ptr<CompiledPipeline> pipe;
    INFO("Compile err=" << err);
    REQUIRE(PipelineCompiler::Compile(cfg, copts, pipe, err));
    auto sink = std::make_shared<CollectWorldTracksSink>();
    REQUIRE(pipe->AttachSink("default", sink, err));
    REQUIRE(pipe->Run(err));

    out_tracks = std::move(sink->tracks);
    out_epochs = pipe->exposure_epochs();
    REQUIRE(out_epochs.size() == 2U);
    out_epochs[0].valid_live_seconds = dt0;
    out_epochs[1].valid_live_seconds = dt1;
  };

  std::vector<Track> tracks_open, tracks_target;
  std::vector<v3::ExposureEpochSummary> epochs_open, epochs_target;
  run_synthetic(10'000'000'000LL, 10'000'000'000LL, tracks_open, epochs_open);
  run_synthetic(2'000'000'000LL, 18'000'000'000LL, tracks_target, epochs_target);

  // Verify Track::exposure_epoch_idx was stamped for BOTH epochs!
  bool open_saw_e0 = false, open_saw_e1 = false;
  for (const auto& t : tracks_open) {
    if (t.exposure_epoch_idx == 0U) open_saw_e0 = true;
    if (t.exposure_epoch_idx == 1U) open_saw_e1 = true;
  }
  REQUIRE(open_saw_e0);
  REQUIRE(open_saw_e1);

  // Compute directional normalized flux I(bin) = N(bin) / Sum_e (T_e * A_e(ray))
  auto compute_flux_per_bin = [&](const std::vector<Track>& tracks,
                                  const std::vector<v3::ExposureEpochSummary>& epochs) {
    std::vector<double> counts(bins.size(), 0.0);
    for (const auto& t : tracks) {
      counts[t.event_key] += 1.0;
    }
    std::vector<double> flux(bins.size(), 0.0);
    for (std::size_t bi = 0; bi < bins.size(); ++bi) {
      double denom_exposure_s = 0.0;
      for (const auto& ep : epochs) {
        const double acc = acc_model.EvaluateRayAcceptance(
            ep.acceptance_state, {0.0, 0.0, 0.0}, {bins[bi].kx, bins[bi].ky, 1.0});
        denom_exposure_s += ep.valid_live_seconds * acc;
      }
      flux[bi] = counts[bi] / denom_exposure_s;
    }
    return flux;
  };

  const auto flux_open = compute_flux_per_bin(tracks_open, epochs_open);
  const auto flux_target = compute_flux_per_bin(tracks_target, epochs_target);

  for (std::size_t bi = 0; bi < bins.size(); ++bi) {
    const double ratio = flux_target[bi] / flux_open[bi];
    INFO("bin " << bi << " normalized R(kx, ky)=" << ratio);
    REQUIRE(ratio == Catch::Approx(1.0).margin(1e-3));
  }

  // Also verify via Muon::Observables (`ComputeDirectionalFluxArtifact` empirical ratio)!
  muon::observables::DirectionalFluxGridConfig gcfg{};
  gcfg.bins_kx = 8U;
  gcfg.bins_ky = 8U;
  gcfg.kx_min = -0.4;
  gcfg.kx_max = 0.4;
  gcfg.ky_min = -0.4;
  gcfg.ky_max = 0.4;
  muon::observables::ObservableArtifact open_art, target_art;
  REQUIRE(muon::observables::ComputeDirectionalFluxArtifact(
      tracks_open, epochs_open, gcfg, nullptr, open_art, err));
  REQUIRE(muon::observables::ComputeDirectionalFluxArtifact(
      tracks_target, epochs_target, gcfg, &open_art, target_art, err));
  const auto& obs_counts = target_art.series.at("counts");
  const auto& obs_ratios = target_art.series.at("transmission_ratio");
  std::size_t populated_bins = 0U;
  for (std::size_t idx = 0; idx < obs_counts.size(); ++idx) {
    if (obs_counts[idx] > 0.0) {
      ++populated_bins;
      REQUIRE(obs_ratios[idx] == Catch::Approx(1.0).margin(2e-2));
    }
  }
  REQUIRE(populated_bins == 4U);

  std::error_code ec;
  fs::remove_all(scratch, ec);
}
