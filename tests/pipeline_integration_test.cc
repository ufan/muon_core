#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "muon/calibration/calibration_stages.hh"
#include "muon/conditions/campaign_config.hh"
#include "muon/conditions/detector_geometry.hh"
#include "muon/edm/batch_frame.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/column_schema.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/io/data_sinks.hh"
#include "muon/io/data_sources.hh"
#include "muon/io/edm_io.hh"
#include "muon/io/mcap_io.hh"
#include "muon/monitoring/monitoring_stages.hh"
#include "muon/pipeline/node_metrics.hh"
#include "muon/pipeline/node_tap.hh"
#include "muon/pipeline/pipeline_compiler.hh"
#include "muon/pipeline/stage_registry.hh"
#include "muon/preprocess/preprocess_runner.hh"
#include "muon/preprocess/preprocess_stages.hh"
#include "muon/preprocess/raw_chunk_source.hh"
#include "muon/recon/recon_stages.hh"

namespace {

namespace fs = std::filesystem;
using namespace muon::edm;
using namespace muon::pipeline;
using namespace muon::io;

void RegisterAll() {
  RegisterBuiltinEdmColumns();
  muon::preprocess::RegisterPreprocessStages();
  muon::recon::RegisterReconStages();
  muon::calibration::RegisterCalibrationStages();
  muon::monitoring::RegisterMonitoringStages();
}

std::string ScratchDir(const char* tag) {
  const auto p = fs::temp_directory_path() /
                 ("muon_core_pipe_test_" + std::string(tag) + "_" +
                  std::to_string(static_cast<long>(::getpid())));
  fs::create_directories(p);
  return p.string();
}

// Memory IDataSink collecting cloned Track/Cluster/FusedEvent/VoxelCell rows for assertions.
struct CollectedOutputs final : public IDataSink {
  const BatchSchema* schema{nullptr};
  std::mutex mu;
  std::vector<Track> tracks;
  std::vector<Cluster1D> clusters;
  std::vector<EventHeader> events;
  std::vector<FusedEvent> fused_events;
  std::vector<VoxelCell> voxels;
  std::vector<RunExposure> exposures;
  std::uint64_t frames_consumed{0};

  std::string_view Name() const noexcept override { return "CollectedOutputs"; }
  bool Open(const BatchSchema& s, std::string&) override {
    schema = &s;
    return true;
  }
  bool Consume(const BatchFrame& frame, std::string&) override {
    std::lock_guard<std::mutex> lock(mu);
    ++frames_consumed;
    auto collect_type = [&](std::string_view tag, auto fn) {
      const auto slot = schema->FindSlot(tag);
      if (slot != kInvalidSlotId && frame.SlotWritten(slot)) {
        fn(slot);
      }
    };
    collect_type("tracks.world", [&](SlotId s) {
      const auto& col = frame.ConstColumn<Track>(s);
      tracks.insert(tracks.end(), col.rows().begin(), col.rows().end());
    });
    if (schema->FindSlot("tracks.world") == kInvalidSlotId) {
      collect_type("tracks", [&](SlotId s) {
        const auto& col = frame.ConstColumn<Track>(s);
        tracks.insert(tracks.end(), col.rows().begin(), col.rows().end());
      });
    }
    collect_type("clusters", [&](SlotId s) {
      const auto& col = frame.ConstColumn<Cluster1D>(s);
      clusters.insert(clusters.end(), col.rows().begin(), col.rows().end());
    });
    collect_type("events", [&](SlotId s) {
      const auto& col = frame.ConstColumn<EventHeader>(s);
      events.insert(events.end(), col.rows().begin(), col.rows().end());
    });
    collect_type("events.fused", [&](SlotId s) {
      const auto& col = frame.ConstColumn<FusedEvent>(s);
      fused_events.insert(fused_events.end(), col.rows().begin(), col.rows().end());
    });
    collect_type("voxels.grid", [&](SlotId s) {
      const auto& col = frame.ConstColumn<VoxelCell>(s);
      voxels.insert(voxels.end(), col.rows().begin(), col.rows().end());
    });
    collect_type("calib.summary", [&](SlotId s) {
      const auto& col = frame.ConstColumn<RunExposure>(s);
      exposures.insert(exposures.end(), col.rows().begin(), col.rows().end());
    });
    return true;
  }
  bool Close(std::string&) override { return true; }
};

TEST_CASE("PIPE-001: T1, T2, M:1 EOF flush, MCAP parity, and --until/--keep/--from resume",
          "[pipeline][PIPE-001]") {
  RegisterAll();
  const std::string scratch = ScratchDir("pipe001");
  const std::string f2_dat = std::string(MUON_CORE_FIXTURES_DIR) + "/f2_cosmic_t0.dat";
  const std::string f1_dat = std::string(MUON_CORE_FIXTURES_DIR) + "/f1_baseline_t0.dat";
  const std::string t1_toml = std::string(MUON_CORE_TOPOLOGIES_DIR) + "/T1_standard_muon.toml";
  const std::string t2_toml = std::string(MUON_CORE_TOPOLOGIES_DIR) + "/T2_calib_partial.toml";
  std::string err;

  // 1. Verify .dat -> .mcap conversion & PreprocessRunner parity.
  const std::string f2_mcap = scratch + "/f2_cosmic.mcap";
  REQUIRE(ConvertDatToMcap(f2_dat, f2_mcap, "pipe001-f2", 32U, err));
  McapChunkSource mcap_chunk(f2_mcap);
  muon::preprocess::RawDatChunkSource dat_chunk(f2_dat);
  muon::preprocess::PreprocessRunner runner;
  const auto mcap_sum = runner.Run(mcap_chunk);
  const auto dat_sum = runner.Run(dat_chunk);
  REQUIRE(mcap_sum.canonical_sha256 == dat_sum.canonical_sha256);
  REQUIRE(mcap_sum.decoded_frames == 330U);

  // 2. Run T1_standard_muon on .dat vs .mcap -> M:1 TriggerEventBuilder flushes all triggers.
  auto run_t1 = [&](const std::string& path, bool is_mcap, CollectedOutputs& out_sink) {
    PipelineConfig cfg;
    REQUIRE(LoadPipelineConfigFromToml(t1_toml, cfg, err));
    cfg.conditions.site_config_dir = MUON_LEGACY_SHENTIE_DIR;
    cfg.workers = 2U;
    std::unique_ptr<CompiledPipeline> pipe;
    REQUIRE(PipelineCompiler::Compile(cfg, {}, pipe, err));
    std::shared_ptr<IDataSource> src =
        is_mcap ? std::static_pointer_cast<IDataSource>(std::make_shared<McapFileSource>(path, 16U))
                : std::static_pointer_cast<IDataSource>(
                      std::make_shared<RawDatFileSource>(path, 16U));
    REQUIRE(pipe->AttachSource("primary", src, err));
    auto sink = std::shared_ptr<CollectedOutputs>(&out_sink, [](CollectedOutputs*) {});
    REQUIRE(pipe->AttachSink("default", sink, err));
    REQUIRE(pipe->Run(err));
    REQUIRE(pipe->DepotStats().readout_active == 0U);
    REQUIRE(pipe->DepotStats().event_active == 0U);
  };

  CollectedOutputs dat_out;
  CollectedOutputs mcap_out;
  run_t1(f2_dat, false, dat_out);
  run_t1(f2_mcap, true, mcap_out);
  REQUIRE(dat_out.events.size() == 110U);  // 330 frames / 3 ADMs = 110 exact triggers flushed!
  REQUIRE(mcap_out.events.size() == 110U);
  REQUIRE(!dat_out.tracks.empty());
  REQUIRE(dat_out.tracks.size() == mcap_out.tracks.size());

  // 3. Test --until + --keep + --from resume parity!
  const std::string edm_ckpt = scratch + "/until_centroid.edm";
  {
    PipelineConfig cfg;
    REQUIRE(LoadPipelineConfigFromToml(t1_toml, cfg, err));
    cfg.conditions.site_config_dir = MUON_LEGACY_SHENTIE_DIR;
    CompileOptions opts;
    opts.until_stage = "centroid_fitter";
    opts.keep_stages = {"centroid_fitter"};
    std::unique_ptr<CompiledPipeline> pipe;
    REQUIRE(PipelineCompiler::Compile(cfg, opts, pipe, err));
    REQUIRE(pipe->AttachSource("primary", std::make_shared<RawDatFileSource>(f2_dat, 16U), err));
    REQUIRE(pipe->AttachSink(
        "default", std::make_shared<EdmBinarySink>(edm_ckpt, std::vector<std::string>{"clusters"}),
        err));
    REQUIRE(pipe->Run(err));
    REQUIRE(pipe->DepotStats().readout_active == 0U);
  }

  CollectedOutputs resumed_out;
  {
    PipelineConfig cfg;
    REQUIRE(LoadPipelineConfigFromToml(t1_toml, cfg, err));
    cfg.conditions.site_config_dir = MUON_LEGACY_SHENTIE_DIR;
    CompileOptions opts;
    opts.from_stage = "event_builder";
    opts.resume_source = std::make_shared<EdmFileSource>(edm_ckpt);
    std::unique_ptr<CompiledPipeline> pipe;
    REQUIRE(PipelineCompiler::Compile(cfg, opts, pipe, err));
    auto sink = std::shared_ptr<CollectedOutputs>(&resumed_out, [](CollectedOutputs*) {});
    REQUIRE(pipe->AttachSink("default", sink, err));
    REQUIRE(pipe->Run(err));
    REQUIRE(pipe->DepotStats().readout_active == 0U);
    REQUIRE(pipe->DepotStats().event_active == 0U);
  }
  REQUIRE(resumed_out.events.size() == dat_out.events.size());
  REQUIRE(resumed_out.tracks.size() == dat_out.tracks.size());

  // 4. Test T2_calib_partial with PedestalCalibrator reducer on baseline f1_baseline_t0.dat.
  {
    PipelineConfig cfg;
    REQUIRE(LoadPipelineConfigFromToml(t2_toml, cfg, err));
    cfg.conditions.site_config_dir = MUON_LEGACY_SHENTIE_DIR;
    const std::string ped_out = scratch + "/t2_pedestals.csv";
    for (auto& st : cfg.stages) {
      if (st.id == "pedestal_calibrator") {
        st.params.Set("output_csv", ped_out);
      }
    }
    std::unique_ptr<CompiledPipeline> pipe;
    REQUIRE(PipelineCompiler::Compile(cfg, {}, pipe, err));
    REQUIRE(pipe->AttachSource("primary", std::make_shared<RawDatFileSource>(f1_dat, 32U), err));
    CollectedOutputs t2_out;
    auto sink = std::shared_ptr<CollectedOutputs>(&t2_out, [](CollectedOutputs*) {});
    REQUIRE(pipe->AttachSink("default", sink, err));
    REQUIRE(pipe->Run(err));
    REQUIRE(t2_out.exposures.size() == 1U);
    REQUIRE(t2_out.exposures[0].total_frames > 0U);
    REQUIRE(fs::exists(ped_out));
  }

  fs::remove_all(scratch);
}

TEST_CASE("PIPE-002: Parallel branches (T3 == T1) and out-of-order 2-stream key_matching fusion",
          "[pipeline][PIPE-002]") {
  RegisterAll();
  const std::string f2_dat = std::string(MUON_CORE_FIXTURES_DIR) + "/f2_cosmic_t0.dat";
  const std::string t1_toml = std::string(MUON_CORE_TOPOLOGIES_DIR) + "/T1_standard_muon.toml";
  const std::string t3_toml =
      std::string(MUON_CORE_TOPOLOGIES_DIR) + "/T3_parallel_branches_mux.toml";
  std::string err;

  // 1. Verify T3 (DirectChannelMapper chips 0..2 + MuxStripResolver chips 3..5 -> HitCombiner join)
  // produces exact cluster & event parity with T1 up to LinearTrackFitter!
  CollectedOutputs out_t1;
  {
    PipelineConfig cfg;
    REQUIRE(LoadPipelineConfigFromToml(t1_toml, cfg, err));
    cfg.conditions.site_config_dir = MUON_LEGACY_SHENTIE_DIR;
    CompileOptions opts;
    opts.until_stage = "track_fitter";
    std::unique_ptr<CompiledPipeline> pipe;
    REQUIRE(PipelineCompiler::Compile(cfg, opts, pipe, err));
    REQUIRE(pipe->AttachSource("primary", std::make_shared<RawDatFileSource>(f2_dat, 32U), err));
    auto sink = std::shared_ptr<CollectedOutputs>(&out_t1, [](CollectedOutputs*) {});
    REQUIRE(pipe->AttachSink("default", sink, err));
    REQUIRE(pipe->Run(err));
  }

  CollectedOutputs out_t3;
  {
    PipelineConfig cfg;
    REQUIRE(LoadPipelineConfigFromToml(t3_toml, cfg, err));
    cfg.conditions.site_config_dir = MUON_LEGACY_SHENTIE_DIR;
    std::unique_ptr<CompiledPipeline> pipe;
    REQUIRE(PipelineCompiler::Compile(cfg, {}, pipe, err));
    REQUIRE(pipe->AttachSource("primary", std::make_shared<RawDatFileSource>(f2_dat, 32U), err));
    auto sink = std::shared_ptr<CollectedOutputs>(&out_t3, [](CollectedOutputs*) {});
    REQUIRE(pipe->AttachSink("default", sink, err));
    REQUIRE(pipe->Run(err));
    REQUIRE(pipe->DepotStats().readout_active == 0U);
    REQUIRE(pipe->DepotStats().event_active == 0U);
  }

  REQUIRE(out_t3.events.size() == out_t1.events.size());
  REQUIRE(out_t3.tracks.size() == out_t1.tracks.size());
  REQUIRE(!out_t3.tracks.empty());

  // 2. Out-of-order 2-stream key_matching fusion test:
  // Stream A emits event_keys [3, 1, 2, 0]; Stream B emits [0, 2, 1, 3].
  class ScriptedTrackSource final : public IDataSource {
   public:
    explicit ScriptedTrackSource(std::vector<std::uint64_t> keys) : keys_(std::move(keys)) {}
    std::string_view Name() const noexcept override { return "ScriptedTrackSource"; }
    bool DeclareOutputColumns(BatchSchema& schema,
                              std::string_view owner,
                              std::string& err) const override {
      return schema.DeclareColumn("tracks.world", Track::kTypeName, owner, &err) != kInvalidSlotId;
    }
    bool Open(const BatchSchema& s, std::string&) override {
      slot_ = s.FindSlot("tracks.world");
      idx_ = 0U;
      return slot_ != kInvalidSlotId;
    }
    bool NextBatch(BatchFrame& f,
                   std::uint64_t& bid,
                   std::uint64_t& seq,
                   std::uint64_t& ekey,
                   bool& eof,
                   std::string&) override {
      if (idx_ >= keys_.size()) {
        eof = true;
        return true;
      }
      const std::uint64_t k = keys_[idx_];
      auto& col = f.MutableColumn<Track>(slot_);
      col.clear_keep_capacity();
      Track tr;
      tr.event_key = k;
      tr.trigger_id = static_cast<std::uint32_t>(k);
      tr.x0_mm = static_cast<double>(k) * 10.0;
      tr.y0_mm = -static_cast<double>(k) * 5.0;
      tr.n_spacepoints = 3;
      col.push_back(tr);
      bid = seq = idx_++;
      ekey = k;
      eof = false;
      return true;
    }
    void Close() noexcept override {}
    std::uint64_t TotalBatchesRead() const noexcept override { return idx_; }

   private:
    std::vector<std::uint64_t> keys_;
    SlotId slot_{kInvalidSlotId};
    std::size_t idx_{0};
  };

  class ScriptedAuxSource final : public IDataSource {
   public:
    explicit ScriptedAuxSource(std::vector<std::uint64_t> keys) : keys_(std::move(keys)) {}
    std::string_view Name() const noexcept override { return "ScriptedAuxSource"; }
    bool DeclareOutputColumns(BatchSchema& schema,
                              std::string_view owner,
                              std::string& err) const override {
      return schema.DeclareColumn("aux.samples", AuxSensorSample::kTypeName, owner, &err) !=
             kInvalidSlotId;
    }
    bool Open(const BatchSchema& s, std::string&) override {
      slot_ = s.FindSlot("aux.samples");
      idx_ = 0U;
      return slot_ != kInvalidSlotId;
    }
    bool NextBatch(BatchFrame& f,
                   std::uint64_t& bid,
                   std::uint64_t& seq,
                   std::uint64_t& ekey,
                   bool& eof,
                   std::string&) override {
      if (idx_ >= keys_.size()) {
        eof = true;
        return true;
      }
      const std::uint64_t k = keys_[idx_];
      auto& col = f.MutableColumn<AuxSensorSample>(slot_);
      col.clear_keep_capacity();
      AuxSensorSample ax;
      ax.sync_key = k;
      ax.temp_c = 20.0 + static_cast<double>(k);
      ax.pos_x_mm = static_cast<double>(k) * 100.0;
      col.push_back(ax);
      bid = seq = idx_++;
      ekey = k;
      eof = false;
      return true;
    }
    void Close() noexcept override {}
    std::uint64_t TotalBatchesRead() const noexcept override { return idx_; }

   private:
    std::vector<std::uint64_t> keys_;
    SlotId slot_{kInvalidSlotId};
    std::size_t idx_{0};
  };

  PipelineConfig join_cfg;
  join_cfg.name = "key_match_test";
  join_cfg.workers = 2U;
  join_cfg.readout_depot_capacity = 8U;
  join_cfg.event_depot_capacity = 8U;
  join_cfg.max_inflight = 4U;
  join_cfg.sources = {
      SourceSpec{"primary", "custom", "", 1, false, "tracks.world", Track::kTypeName},
      SourceSpec{"aux", "custom", "", 1, false, "aux.samples", AuxSensorSample::kTypeName},
  };
  StageConfig sync_st;
  sync_st.id = "sync";
  sync_st.type = "MultiSourceSynchronizer";
  sync_st.from = {"primary", "aux"};
  sync_st.params.Set("join_on", "event_key");
  join_cfg.stages = {sync_st};
  join_cfg.outputs = {OutputSpec{"default", "memory", "sync", "", {}}};

  std::unique_ptr<CompiledPipeline> pipe;
  REQUIRE(PipelineCompiler::Compile(join_cfg, {}, pipe, err));
  REQUIRE(pipe->AttachSource("primary",
                             std::make_shared<ScriptedTrackSource>(std::vector<std::uint64_t>{3, 1, 2, 0}),
                             err));
  REQUIRE(pipe->AttachSource("aux",
                             std::make_shared<ScriptedAuxSource>(std::vector<std::uint64_t>{0, 2, 1, 3}),
                             err));
  CollectedOutputs fused_out;
  REQUIRE(pipe->AttachSink(
      "default", std::shared_ptr<CollectedOutputs>(&fused_out, [](CollectedOutputs*) {}), err));
  REQUIRE(pipe->Run(err));
  REQUIRE(fused_out.fused_events.size() == 4U);
  for (const auto& fe : fused_out.fused_events) {
    // Track x0 = 10*k, Aux pos_x = 100*k -> fused world_x0 = 110*k and temp = 20 + k.
    REQUIRE(fe.world_x0_mm == Catch::Approx(110.0 * static_cast<double>(fe.event_key)));
    REQUIRE(fe.sensor_temp_c == Catch::Approx(20.0 + static_cast<double>(fe.event_key)));
  }
  REQUIRE(pipe->DepotStats().readout_active == 0U);
  REQUIRE(pipe->DepotStats().event_active == 0U);
}

TEST_CASE("PIPE-003: Deterministic multi-worker parity (workers=1 vs workers=4)",
          "[pipeline][PIPE-003]") {
  RegisterAll();
  const std::string f2_dat = std::string(MUON_CORE_FIXTURES_DIR) + "/f2_cosmic_t0.dat";
  const std::string t1_toml = std::string(MUON_CORE_TOPOLOGIES_DIR) + "/T1_standard_muon.toml";
  std::string err;

  auto run_with_workers = [&](std::uint32_t w, CollectedOutputs& out) {
    PipelineConfig cfg;
    REQUIRE(LoadPipelineConfigFromToml(t1_toml, cfg, err));
    cfg.conditions.site_config_dir = MUON_LEGACY_SHENTIE_DIR;
    CompileOptions opts;
    opts.override_workers = w;
    std::unique_ptr<CompiledPipeline> pipe;
    REQUIRE(PipelineCompiler::Compile(cfg, opts, pipe, err));
    REQUIRE(pipe->AttachSource("primary", std::make_shared<RawDatFileSource>(f2_dat, 16U), err));
    REQUIRE(pipe->AttachSink("default",
                             std::shared_ptr<CollectedOutputs>(&out, [](CollectedOutputs*) {}), err));
    REQUIRE(pipe->Run(err));
    REQUIRE(pipe->DepotStats().readout_active == 0U);
    REQUIRE(pipe->DepotStats().event_active == 0U);
  };

  CollectedOutputs w1, w4;
  run_with_workers(1U, w1);
  run_with_workers(4U, w4);
  REQUIRE(w1.events.size() == w4.events.size());
  REQUIRE(w1.tracks.size() == w4.tracks.size());
  for (std::size_t i = 0; i < w1.tracks.size(); ++i) {
    REQUIRE(w1.tracks[i].event_key == w4.tracks[i].event_key);
    REQUIRE(w1.tracks[i].kx == Catch::Approx(w4.tracks[i].kx));
    REQUIRE(w1.tracks[i].ky == Catch::Approx(w4.tracks[i].ky));
    REQUIRE(w1.tracks[i].theta_deg == Catch::Approx(w4.tracks[i].theta_deg));
  }
}

TEST_CASE("PIPE-004: 30 Hz slow intermediate NodeTap with LatestSlotMailbox drop & 0-leak",
          "[pipeline][PIPE-004]") {
  RegisterAll();
  const std::string f2_dat = std::string(MUON_CORE_FIXTURES_DIR) + "/f2_cosmic_t0.dat";
  const std::string t4_toml = std::string(MUON_CORE_TOPOLOGIES_DIR) + "/T4_intermediate_taps.toml";
  std::string err;

  PipelineConfig cfg;
  REQUIRE(LoadPipelineConfigFromToml(t4_toml, cfg, err));
  cfg.conditions.site_config_dir = MUON_LEGACY_SHENTIE_DIR;
  // Use 4-frame batches (~83 batches on f2_cosmic_t0.dat) so producer vastly outruns a slow tap!
  cfg.sources[0].batch_frames = 4U;

  std::unique_ptr<CompiledPipeline> pipe;
  REQUIRE(PipelineCompiler::Compile(cfg, {}, pipe, err));
  REQUIRE(pipe->AttachSource("primary", std::make_shared<RawDatFileSource>(f2_dat, 4U), err));
  CollectedOutputs out;
  REQUIRE(pipe->AttachSink("default",
                           std::shared_ptr<CollectedOutputs>(&out, [](CollectedOutputs*) {}), err));

  std::atomic<std::uint64_t> slow_tap_calls{0};
  REQUIRE(pipe->EnableTap(
      "cm_filter", 30.0,
      [&](std::string_view, const FrameLease& lease) {
        REQUIRE(lease.valid());
        slow_tap_calls.fetch_add(1U, std::memory_order_relaxed);
        std::this_thread::sleep_for(std::chrono::milliseconds(33));  // 30 Hz slow UI sink!
      },
      err));

  REQUIRE(pipe->Run(err));
  const auto tap_stats = pipe->TapStats("cm_filter");
  REQUIRE(tap_stats.received > 10U);
  REQUIRE(tap_stats.delivered >= 1U);
  REQUIRE(tap_stats.dropped > 0U);  // LatestSlotMailbox overwrote/dropped stale fast frames!
  REQUIRE(pipe->DepotStats().readout_active == 0U);
  REQUIRE(pipe->DepotStats().event_active == 0U);
  REQUIRE(pipe->DepotStats().readout_acquired == pipe->DepotStats().readout_recycled);
  REQUIRE(pipe->DepotStats().event_acquired == pipe->DepotStats().event_recycled);

  // Verify physics_hist metrics populated cleanly.
  bool saw_hist = false;
  for (const auto& ms : pipe->MetricsSnapshots()) {
    if (!ms.physics_hists.empty()) {
      saw_hist = true;
    }
  }
  REQUIRE(saw_hist);
}

TEST_CASE("PIPE-005: External plugin loading and T5 multi-source voxel pipeline",
          "[pipeline][PIPE-005]") {
  RegisterAll();
  const std::string scratch = ScratchDir("pipe005");
  const std::string f2_dat = std::string(MUON_CORE_FIXTURES_DIR) + "/f2_cosmic_t0.dat";
  const std::string t5_toml =
      std::string(MUON_CORE_TOPOLOGIES_DIR) + "/T5_multi_source_fusion.toml";
  const std::string aux_csv = scratch + "/aux.csv";
  {
    std::ofstream ofs(aux_csv);
    ofs << "sync_key,timestamp_ns,sensor_id,pos_x_mm,pos_y_mm,pos_z_mm,pitch_deg,roll_deg,yaw_deg,temp_c,pressure_kpa\n";
    for (int i = 0; i < 6; ++i) {
      ofs << i << "," << (1000000 + i * 1000) << ",1,0.0,0.0,0.0,0.0,0.0,0.0,"
          << (24.0 + i * 0.2) << ",101.3\n";
    }
  }

  std::string err;
  PipelineConfig cfg;
  REQUIRE(LoadPipelineConfigFromToml(t5_toml, cfg, err));
  cfg.conditions.site_config_dir = MUON_LEGACY_SHENTIE_DIR;
  cfg.sources[0].path = f2_dat;
  cfg.sources[1].path = aux_csv;

  CompileOptions opts;
  opts.extra_plugins = {MUON_DEMO_VOXEL_PLUGIN_PATH};
  std::unique_ptr<CompiledPipeline> pipe;
  REQUIRE(PipelineCompiler::Compile(cfg, opts, pipe, err));
  REQUIRE(StageRegistry::Instance().HasStage("DemoVoxelFusionStage"));

  REQUIRE(pipe->AttachSource("primary", std::make_shared<RawDatFileSource>(f2_dat, 64U), err));
  REQUIRE(pipe->AttachSource("aux", std::make_shared<AuxCsvSource>(aux_csv, true), err));

  CollectedOutputs out;
  REQUIRE(pipe->AttachSink("default",
                           std::shared_ptr<CollectedOutputs>(&out, [](CollectedOutputs*) {}), err));
  REQUIRE(pipe->Run(err));
  REQUIRE(!out.voxels.empty());
  REQUIRE(pipe->DepotStats().readout_active == 0U);
  REQUIRE(pipe->DepotStats().event_active == 0U);

  fs::remove_all(scratch);
}

TEST_CASE("PIPE-006: Post-Phase-5 audit fixes (40-bin p99, per-stage rows_out, live DepotStats, TapDispatcher lifecycle, campaign_json, DemoVoxel Track)",
          "[pipeline][PIPE-006]") {
  RegisterAll();
  const std::string scratch = ScratchDir("pipe006");
  const std::string f2_dat = std::string(MUON_CORE_FIXTURES_DIR) + "/f2_cosmic_t0.dat";
  const std::string t1_toml = std::string(MUON_CORE_TOPOLOGIES_DIR) + "/T1_standard_muon.toml";
  const std::string t2_toml = std::string(MUON_CORE_TOPOLOGIES_DIR) + "/T2_calib_partial.toml";
  std::string err;

  // 1. P1-1: NodeMetrics 40-bin histogram tracks >1 ms latencies (e.g. 4075 us) without 65.5 us clamp.
  {
    NodeMetrics nm("decoder", "Adas1128Decoder", MetricsMode::kBasic);
    REQUIRE(nm.PercentileExecUs() == Catch::Approx(0.0));
    for (int i = 0; i < 98; ++i) {
      nm.RecordCall(10U, 100U, 50'000ULL, true);  // 50 us
    }
    nm.RecordCall(10U, 100U, 4'075'000ULL, true);   // 4075 us (bin 21: [2^21, 2^22))
    nm.RecordCall(10U, 100U, 4'075'000ULL, true);

    const auto snap = nm.Snapshot();
    REQUIRE(snap.latency_log2_ns_bins.size() == 40U);
    REQUIRE(snap.latency_log2_ns_bins[21] == 2U);
    REQUIRE(snap.PercentileExecUs(0.99) > 1000.0);
    REQUIRE(snap.PercentileExecUs(0.99) == Catch::Approx(4075.0).margin(5.0));
    REQUIRE(nm.PercentileExecUs(0.99) == Catch::Approx(4075.0).margin(5.0));

    // Also verify high-bin stability (~600 s = 6e11 ns in bin 39).
    NodeMetrics slow("slow_stage", "SlowStage", MetricsMode::kBasic);
    slow.RecordCall(1U, 1U, 600'000'000'000ULL, true);
    const auto slow_snap = slow.Snapshot();
    REQUIRE(slow_snap.latency_log2_ns_bins[39] == 1U);
    REQUIRE(slow.PercentileExecUs(0.99) == Catch::Approx(600'000'000.0).epsilon(0.01));
  }

  // 2. P1-2: Per-stage rows_out counts ONLY that stage's output slot(s), and EOF flushes do not
  //    pollute frames_in or latency_ns_sum / latency_log2_ns_bins with 0-ns calls.
  {
    PipelineConfig cfg;
    REQUIRE(LoadPipelineConfigFromToml(t1_toml, cfg, err));
    cfg.conditions.site_config_dir = MUON_LEGACY_SHENTIE_DIR;
    cfg.workers = 2U;
    std::unique_ptr<CompiledPipeline> pipe;
    REQUIRE(PipelineCompiler::Compile(cfg, {}, pipe, err));
    REQUIRE(pipe->AttachSource("primary", std::make_shared<RawDatFileSource>(f2_dat, 64U), err));
    CollectedOutputs sink_out;
    REQUIRE(pipe->AttachSink(
        "default", std::shared_ptr<CollectedOutputs>(&sink_out, [](CollectedOutputs*) {}), err));
    REQUIRE(pipe->Run(err));

    std::unordered_map<std::string, StageMetricsSnapshot> by_id;
    for (const auto& s : pipe->MetricsSnapshots()) {
      by_id[s.stage_id] = s;
    }
    REQUIRE(by_id.at("fx3_framer").rows_out == 330U);
    REQUIRE(by_id.at("track_fitter").rows_out == sink_out.tracks.size());
    REQUIRE(by_id.at("track_fitter").rows_out < by_id.at("decoder").rows_out);
    // 330 frames at batch_frames=64 -> 6 batches in Phase 1; FlushWindowed must not inflate frames_in!
    REQUIRE(by_id.at("event_builder").frames_in == 6U);
    REQUIRE(by_id.at("event_builder").flush_calls == 1U);
    REQUIRE(by_id.at("event_builder").rows_out > 110U);  // events + event.clusters across both phases
    REQUIRE(by_id.at("event_builder").latency_log2_ns_bins[0] == 0U);
  }

  // Also check kRunReducer (T2 PedestalCalibrator) flush accounting and 0-output-slot stage.
  {
    PipelineConfig cfg;
    REQUIRE(LoadPipelineConfigFromToml(t2_toml, cfg, err));
    cfg.conditions.site_config_dir = MUON_LEGACY_SHENTIE_DIR;
    const std::string ped_out = scratch + "/pipe006_t2_ped.csv";
    for (auto& st : cfg.stages) {
      if (st.id == "pedestal_calibrator") {
        st.params.Set("output_csv", ped_out);
      }
    }
    std::unique_ptr<CompiledPipeline> pipe;
    REQUIRE(PipelineCompiler::Compile(cfg, {}, pipe, err));
    REQUIRE(pipe->AttachSource("primary", std::make_shared<RawDatFileSource>(f2_dat, 64U), err));
    CollectedOutputs t2_out;
    REQUIRE(pipe->AttachSink(
        "default", std::shared_ptr<CollectedOutputs>(&t2_out, [](CollectedOutputs*) {}), err));
    REQUIRE(pipe->Run(err));

    for (const auto& s : pipe->MetricsSnapshots()) {
      if (s.stage_id == "pedestal_calibrator") {
        REQUIRE(s.frames_in == 6U);
        REQUIRE(s.flush_calls == 1U);
        REQUIRE(s.rows_out == 1U);
        REQUIRE(s.latency_log2_ns_bins[0] == 0U);
      }
    }
  }

  // Also check a 0-output-slot kRunReducer counts rows_out == 0 without claiming upstream rows.
  {
    class ZeroOutputReducer final : public IStage {
     public:
      StageDescriptor Describe() const override {
        return {"TestZeroOutputReducer",
                NodeKind::kRunReducer,
                StageConcurrency::kSerial,
                "Test reducer with zero output slots",
                {{"tracks", "tracks.world", Track::kTypeName, true, false}}};
      }
      bool Configure(const StageConfig& cfg,
                     const ConditionsBundle&,
                     const BatchSchema& schema,
                     std::string& err_out) override {
        slot_ = ResolveConfiguredSlot(cfg, Describe(), "tracks", schema, true, err_out);
        return slot_ != kInvalidSlotId;
      }
      bool Accumulate(const BatchFrame& frame, StageExecContext&, std::string&) override {
        if (frame.SlotWritten(slot_)) {
          seen_ += frame.ConstColumn<Track>(slot_).RowCount();
        }
        return true;
      }
      bool FinalizeRun(FrameLease&, StageExecContext&, std::string&) override { return true; }

     private:
      SlotId slot_{kInvalidSlotId};
      std::uint64_t seen_{0};
    };
    StageRegistry::Instance().RegisterType<ZeroOutputReducer>();

    PipelineConfig cfg;
    REQUIRE(LoadPipelineConfigFromToml(t1_toml, cfg, err));
    cfg.conditions.site_config_dir = MUON_LEGACY_SHENTIE_DIR;
    StageConfig zst;
    zst.id = "zero_out_reducer";
    zst.type = "TestZeroOutputReducer";
    zst.from = {"site_transform"};
    cfg.stages.push_back(zst);
    cfg.outputs = {OutputSpec{"default", "memory", "zero_out_reducer", "", {}}};
    std::unique_ptr<CompiledPipeline> pipe;
    REQUIRE(PipelineCompiler::Compile(cfg, {}, pipe, err));
    REQUIRE(pipe->AttachSource("primary", std::make_shared<RawDatFileSource>(f2_dat, 64U), err));
    CollectedOutputs empty_sink;
    REQUIRE(pipe->AttachSink(
        "default", std::shared_ptr<CollectedOutputs>(&empty_sink, [](CollectedOutputs*) {}), err));
    REQUIRE(pipe->Run(err));
    bool checked_zero = false;
    for (const auto& s : pipe->MetricsSnapshots()) {
      if (s.stage_id == "zero_out_reducer") {
        REQUIRE(s.rows_out == 0U);
        REQUIRE(s.rows_in > 0U);
        REQUIRE(s.flush_calls == 1U);
        checked_zero = true;
      }
    }
    REQUIRE(checked_zero);
  }

  // 3. P1-3: Live DepotStats() returns non-zero readout_active / readout_acquired mid-run safely.
  {
    PipelineConfig cfg;
    REQUIRE(LoadPipelineConfigFromToml(t1_toml, cfg, err));
    cfg.conditions.site_config_dir = MUON_LEGACY_SHENTIE_DIR;
    cfg.sources[0].batch_frames = 16U;
    cfg.workers = 2U;

    std::unique_ptr<CompiledPipeline> pipe;
    REQUIRE(PipelineCompiler::Compile(cfg, {}, pipe, err));
    REQUIRE(pipe->AttachSource("primary", std::make_shared<RawDatFileSource>(f2_dat, 16U), err));

    struct SlowSink final : public IDataSink {
      std::atomic<bool> saw_first_batch{false};
      std::string_view Name() const noexcept override { return "SlowSink"; }
      bool Open(const BatchSchema&, std::string&) override { return true; }
      bool Consume(const BatchFrame&, std::string&) override {
        saw_first_batch.store(true, std::memory_order_release);
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        return true;
      }
      bool Close(std::string&) override { return true; }
    };
    auto slow_sink = std::make_shared<SlowSink>();
    REQUIRE(pipe->AttachSink("default", slow_sink, err));

    std::atomic<bool> stop_poll{false};
    std::atomic<std::size_t> observed_cap{0};
    std::atomic<std::uint64_t> observed_acq{0};
    std::atomic<std::size_t> observed_active{0};

    std::thread poller([&]() {
      while (!stop_poll.load(std::memory_order_acquire)) {
        const auto ds = pipe->DepotStats();
        if (ds.readout_capacity > 0U) {
          observed_cap.store(ds.readout_capacity, std::memory_order_relaxed);
        }
        if (ds.readout_acquired > 0U) {
          observed_acq.store(ds.readout_acquired, std::memory_order_relaxed);
        }
        if (ds.readout_active > 0U) {
          observed_active.store(ds.readout_active, std::memory_order_relaxed);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
      }
    });

    REQUIRE(pipe->Run(err));
    stop_poll.store(true, std::memory_order_release);
    poller.join();

    REQUIRE(observed_cap.load() > 0U);
    REQUIRE(observed_acq.load() > 0U);
    REQUIRE(observed_active.load() > 0U);
    REQUIRE(pipe->DepotStats().readout_active == 0U);
    REQUIRE(pipe->DepotStats().event_active == 0U);
    REQUIRE(pipe->DepotStats().readout_acquired == pipe->DepotStats().readout_recycled);
  }

  // 4. P1-5: TapDispatcher concurrent Enable / Disable lifecycle safety.
  {
    TapDispatcher disp("stress_stage");
    std::atomic<bool> stop_stress{false};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
      threads.emplace_back([&, t]() {
        for (int i = 0; i < 40 && !stop_stress.load(std::memory_order_relaxed); ++i) {
          if ((i + t) % 2 == 0) {
            disp.Enable(100.0, [](std::string_view, const FrameLease&) {});
          } else {
            disp.Disable();
          }
          (void)disp.Stats();
        }
      });
    }
    for (auto& th : threads) {
      th.join();
    }
    disp.Disable();
    REQUIRE(!disp.enabled());
  }

  // 5. P2-4a: ResolveConditions actually parses JSON fields from campaign_json_path.
  {
    muon::conditions::CampaignConfig camp = muon::conditions::MakeDefaultFieldTbm4SigmaConfig();
    camp.campaign_name = "pipe006_custom_campaign";
    camp.thresholds.k_sigma = 4.75;
    camp.canonical_json = muon::conditions::SerializeCampaignConfigToCanonicalJson(camp);

    const std::string camp_path = scratch + "/campaign.json";
    {
      std::ofstream ofs(camp_path);
      ofs << camp.canonical_json;
    }

    PipelineConfig cfg;
    REQUIRE(LoadPipelineConfigFromToml(t1_toml, cfg, err));
    cfg.conditions.site_config_dir = MUON_LEGACY_SHENTIE_DIR;
    cfg.conditions.campaign_json_path = camp_path;
    std::unique_ptr<CompiledPipeline> pipe;
    REQUIRE(PipelineCompiler::Compile(cfg, {}, pipe, err));
    REQUIRE(pipe->resolved_conditions().campaign != nullptr);
    REQUIRE(pipe->resolved_conditions().campaign->campaign_name == "pipe006_custom_campaign");
    REQUIRE(pipe->resolved_conditions().campaign->thresholds.k_sigma == Catch::Approx(4.75));
    REQUIRE(pipe->resolved_conditions().campaign->deployment_profile ==
            muon::conditions::DeploymentProfile::kFieldTbm);

    // Invalid campaign_json fails compilation cleanly instead of silently using default.
    const std::string bad_camp_path = scratch + "/bad_campaign.json";
    {
      std::ofstream ofs(bad_camp_path);
      ofs << "{ not valid json";
    }
    cfg.conditions.campaign_json_path = bad_camp_path;
    std::unique_ptr<CompiledPipeline> bad_pipe;
    REQUIRE(!PipelineCompiler::Compile(cfg, {}, bad_pipe, err));
    REQUIRE(!err.empty());
  }

  // 6. P2-4b: DemoVoxelFusionStage accepts Track inputs directly (without MultiSourceSynchronizer)
  //    and rejects incompatible column types cleanly.
  {
    PipelineConfig cfg;
    REQUIRE(LoadPipelineConfigFromToml(t1_toml, cfg, err));
    cfg.conditions.site_config_dir = MUON_LEGACY_SHENTIE_DIR;
    StageConfig voxel_st;
    voxel_st.id = "voxel_from_tracks";
    voxel_st.type = "DemoVoxelFusionStage";
    voxel_st.from = {"site_transform"};
    voxel_st.port_tags["events_fused"] = "tracks.world";
    cfg.stages.push_back(voxel_st);
    cfg.outputs = {OutputSpec{"default", "memory", "voxel_from_tracks", "", {}}};

    CompileOptions opts;
    opts.extra_plugins = {MUON_DEMO_VOXEL_PLUGIN_PATH};
    std::unique_ptr<CompiledPipeline> pipe;
    REQUIRE(PipelineCompiler::Compile(cfg, opts, pipe, err));
    REQUIRE(pipe->AttachSource("primary", std::make_shared<RawDatFileSource>(f2_dat, 64U), err));
    CollectedOutputs voxel_out;
    REQUIRE(pipe->AttachSink(
        "default", std::shared_ptr<CollectedOutputs>(&voxel_out, [](CollectedOutputs*) {}), err));
    REQUIRE(pipe->Run(err));
    REQUIRE(!voxel_out.voxels.empty());

    // Incompatible type (RawDigi) must be rejected cleanly at Compile/Configure.
    PipelineConfig bad_cfg = cfg;
    bad_cfg.stages.clear();
    for (const auto& s : cfg.stages) {
      if (s.id == "fx3_framer" || s.id == "decoder") {
        bad_cfg.stages.push_back(s);
      }
    }
    StageConfig bad_voxel = voxel_st;
    bad_voxel.from = {"decoder"};
    bad_voxel.port_tags["events_fused"] = "digis.raw";
    bad_cfg.stages.push_back(bad_voxel);
    bad_cfg.outputs = {OutputSpec{"default", "memory", "voxel_from_tracks", "", {}}};
    std::unique_ptr<CompiledPipeline> bad_pipe;
    REQUIRE(!PipelineCompiler::Compile(bad_cfg, opts, bad_pipe, err));
    REQUIRE(err.find("unsupported input type") != std::string::npos);
  }

  fs::remove_all(scratch);
}

TEST_CASE("PIPE-009: Concurrent NodeMetrics Snapshot during worker thread initialization",
          "[pipeline][metrics][PIPE-009]") {
  constexpr int kRounds = 64;
  constexpr int kThreadsPerRound = 4;
  constexpr int kCallsPerThread = 25;

  for (int round = 0; round < kRounds; ++round) {
    muon::pipeline::NodeMetrics metrics("st", "TestStage", muon::pipeline::MetricsMode::kPhysicsHist);
    std::atomic<bool> start{false};
    std::atomic<bool> stop_reader{false};

    std::thread reader([&]() {
      while (!stop_reader.load(std::memory_order_acquire)) {
        const auto snap = metrics.Snapshot();
        (void)snap.frames_in;
        (void)metrics.PercentileExecUs(0.95);
      }
    });

    std::vector<std::thread> workers;
    workers.reserve(kThreadsPerRound);
    for (int t = 0; t < kThreadsPerRound; ++t) {
      workers.emplace_back([&, t]() {
        while (!start.load(std::memory_order_acquire)) {
        }
        for (int c = 0; c < kCallsPerThread; ++c) {
          metrics.RecordCall(1U, 1U, static_cast<std::uint64_t>(100 + t + c), true);
          metrics.ObservePhysics("charge", 12.5 + static_cast<double>(c), 0.0, 100.0, 20U);
          if ((c % 5) == 0) {
            metrics.RecordFlush(1U, 1U, 50U, true);
          }
        }
      });
    }

    start.store(true, std::memory_order_release);
    for (auto& w : workers) {
      w.join();
    }
    stop_reader.store(true, std::memory_order_release);
    reader.join();

    const auto final_snap = metrics.Snapshot();
    REQUIRE(final_snap.frames_in == static_cast<std::uint64_t>(kThreadsPerRound * kCallsPerThread));
    REQUIRE(final_snap.physics_hists.size() == 1U);
    REQUIRE(final_snap.physics_hists[0].entries ==
            static_cast<std::uint64_t>(kThreadsPerRound * kCallsPerThread));
  }
}

}  // namespace
