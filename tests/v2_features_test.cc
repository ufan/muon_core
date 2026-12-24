#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "muon/calibration/calibration_stages.hh"
#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/provider.hh"
#include "muon/conditions/v3/registry.hh"
#include "muon/edm/batch_frame.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/column_schema.hh"
#include "muon/edm/ids.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/edm/readout_edm.hh"
#include "muon/edm/tpc_edm.hh"
#include "muon/io/data_sinks.hh"
#include "muon/io/data_sources.hh"
#include "muon/pipeline/node_metrics.hh"
#include "muon/pipeline/stage_registry.hh"
#include "muon/recon/cosmic_track_aligner.hh"
#include "muon/io/edm_io.hh"
#include "muon/io/mcap_io.hh"
#include "muon/monitoring/monitoring_stages.hh"
#include "muon/pipeline/pipeline_compiler.hh"
#include "muon/pipeline/stage_registry.hh"
#include "muon/preprocess/preprocess_stages.hh"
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

std::string MakeScratchDir(const char* name) {
  const auto p = fs::temp_directory_path() /
                 ("muon_core_v2_" + std::string(name) + "_" +
                  std::to_string(static_cast<long>(::getpid())));
  fs::create_directories(p);
  return p.string();
}

struct ProcessResult {
  int exit_code{-1};
  std::string stdout_str{};
  std::string stderr_str{};
};

ProcessResult RunProcessCapture(
    const std::string& exe,
    const std::vector<std::string>& args,
    const std::vector<std::pair<std::string, std::string>>& envs = {}) {
  int out_pipe[2]{-1, -1};
  int err_pipe[2]{-1, -1};
  REQUIRE(::pipe(out_pipe) == 0);
  REQUIRE(::pipe(err_pipe) == 0);

  const pid_t pid = ::fork();
  REQUIRE(pid >= 0);
  if (pid == 0) {
    ::close(out_pipe[0]);
    ::close(err_pipe[0]);
    ::dup2(out_pipe[1], STDOUT_FILENO);
    ::dup2(err_pipe[1], STDERR_FILENO);
    ::close(out_pipe[1]);
    ::close(err_pipe[1]);
    for (const auto& kv : envs) {
      ::setenv(kv.first.c_str(), kv.second.c_str(), 1);
    }
    std::vector<char*> c_args;
    c_args.reserve(args.size() + 2U);
    c_args.push_back(const_cast<char*>(exe.c_str()));
    for (const auto& a : args) {
      c_args.push_back(const_cast<char*>(a.c_str()));
    }
    c_args.push_back(nullptr);
    ::execv(exe.c_str(), c_args.data());
    ::_exit(127);
  }

  ::close(out_pipe[1]);
  ::close(err_pipe[1]);
  std::array<struct pollfd, 2> fds{{
      {out_pipe[0], POLLIN, 0},
      {err_pipe[0], POLLIN, 0},
  }};
  ProcessResult res;
  int open_cnt = 2;
  char buf[4096];
  while (open_cnt > 0) {
    const int prc = ::poll(fds.data(), fds.size(), -1);
    if (prc < 0) {
      if (errno == EINTR) continue;
      break;
    }
    for (std::size_t i = 0U; i < fds.size(); ++i) {
      if (fds[i].fd < 0) continue;
      if ((fds[i].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) != 0) {
        const ssize_t n = ::read(fds[i].fd, buf, sizeof(buf));
        if (n > 0) {
          if (i == 0U) {
            res.stdout_str.append(buf, static_cast<std::size_t>(n));
          } else {
            res.stderr_str.append(buf, static_cast<std::size_t>(n));
          }
        } else if (n == 0 || (n < 0 && errno != EINTR)) {
          ::close(fds[i].fd);
          fds[i].fd = -1;
          --open_cnt;
        }
      }
    }
  }
  for (auto& pfd : fds) {
    if (pfd.fd >= 0) ::close(pfd.fd);
  }
  int status = 0;
  REQUIRE(::waitpid(pid, &status, 0) == pid);
  res.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
  return res;
}

class MemoryTrackCollector final : public IDataSink {
 public:
  explicit MemoryTrackCollector(std::string track_tag = "tracks")
      : track_tag_(std::move(track_tag)) {}
  std::string_view Name() const noexcept override { return "MemoryTrackCollector"; }
  bool Open(const BatchSchema& s, std::string&) override {
    schema_ = &s;
    track_slot_ = s.FindSlot(track_tag_);
    sp_slot_ = s.FindSlot("spacepoints");
    exp_slot_ = s.FindSlot("dqm.summary");
    return true;
  }
  bool Consume(const BatchFrame& frame, std::string&) override {
    if (track_slot_ != kInvalidSlotId && frame.SlotWritten(track_slot_)) {
      const auto& tbl = frame.ConstColumn<Track>(track_slot_);
      tracks.insert(tracks.end(), tbl.rows().begin(), tbl.rows().end());
    }
    if (sp_slot_ != kInvalidSlotId && frame.SlotWritten(sp_slot_)) {
      const auto& tbl = frame.ConstColumn<SpacePoint>(sp_slot_);
      spacepoints.insert(spacepoints.end(), tbl.rows().begin(), tbl.rows().end());
    }
    if (exp_slot_ != kInvalidSlotId && frame.SlotWritten(exp_slot_)) {
      const auto& tbl = frame.ConstColumn<RunExposure>(exp_slot_);
      exposures.insert(exposures.end(), tbl.rows().begin(), tbl.rows().end());
    }
    return true;
  }
  bool Close(std::string&) override { return true; }

  std::string track_tag_;
  const BatchSchema* schema_{nullptr};
  SlotId track_slot_{kInvalidSlotId};
  SlotId sp_slot_{kInvalidSlotId};
  SlotId exp_slot_{kInvalidSlotId};
  std::vector<Track> tracks;
  std::vector<SpacePoint> spacepoints;
  std::vector<RunExposure> exposures;
};

}  // namespace

TEST_CASE("MuxStripResolver disambiguates mux candidates using neighbor & cross-plane evidence",
          "[v2][mux][issue7b]") {
  RegisterAll();
  using namespace muon::conditions::v3;
  RegisterBuiltinConditionTypes();

  auto cmap = std::make_shared<PlanarChannelMap>();
  cmap->adm_count = 1U;
  cmap->chips_per_adm_list = {1U};
  cmap->channels_per_chip = 128U;
  cmap->entries.reserve(129U);
  for (std::uint8_t c = 0U; c < 128U; ++c) {
    if (c == 10U) {
      cmap->entries.push_back(PlanarChannelMapEntry{0U, 0U, c, 0U, true, 0, "X", 10});
    } else if (c == 11U) {
      cmap->entries.push_back(PlanarChannelMapEntry{0U, 0U, c, 0U, true, 0, "Y", 30});
    } else if (c == 20U) {
      cmap->entries.push_back(PlanarChannelMapEntry{0U, 0U, c, 0U, true, 0, "X", 95});
      cmap->entries.push_back(PlanarChannelMapEntry{0U, 0U, c, 1U, true, 0, "X", 11});
    } else {
      cmap->entries.push_back(PlanarChannelMapEntry{0U, 0U, c, 0U, false, -1, "-", -1});
    }
  }

  std::string err;
  BatchSchema schema;
  const SlotId in_slot = schema.DeclareColumn("digis.zs", CalibDigi::kTypeName, "zs", &err);
  const SlotId out_slot = schema.DeclareColumn("hits.mux", StripHit::kTypeName, "mux", &err);
  REQUIRE(in_slot != kInvalidSlotId);
  REQUIRE(out_slot != kInvalidSlotId);

  auto stage = StageRegistry::Instance().Create("MuxStripResolver");
  REQUIRE(stage != nullptr);
  StageConfig sc;
  sc.id = "mux";
  sc.type = "MuxStripResolver";
  ConditionsBundle conds;
  REQUIRE(stage->Configure(sc, conds, schema, err));

  ConditionsSlice slice;
  slice.SetSlotPayload(ConditionTypeRegistry::Instance().SlotForType(PlanarChannelMap::kTypeId),
                       cmap);
  auto geom = std::make_shared<PlanarEffectiveGeometry>();
  PlanarEffectiveChamber ec{};
  ec.chamber_id = 0;
  ec.enabled = true;
  ec.z_center_mm = 0.0;
  ec.views = {
      PlanarEffectiveView{"X", "strip", 0.0, 0.0, 1.0, 0.0, 128U, 1.6, 0.0, 1.0, 0.0},
      PlanarEffectiveView{"Y", "strip", 2.0, 1.57079632679, 0.0, 1.0, 128U, 1.6, 0.0, 1.0, 0.0},
  };
  geom->chambers.push_back(std::move(ec));
  slice.SetDerivedPayload(PlanarEffectiveGeometry::kDerivationId, geom);

  BatchFrame frame(schema);
  auto& in = frame.MutableColumn<CalibDigi>(in_slot);
  CalibDigi d_anchor;
  d_anchor.event_key = 55U;
  d_anchor.adm = 0U;
  d_anchor.chip = 0U;
  d_anchor.ch = 10U;
  d_anchor.elec_id32 = MakeFx3ElecId(0U, 0U, 10U);
  d_anchor.sn_ratio = 8.0f;
  d_anchor.charge_fc = 20.0f;

  CalibDigi d_y;
  d_y.event_key = 55U;
  d_y.adm = 0U;
  d_y.chip = 0U;
  d_y.ch = 11U;
  d_y.elec_id32 = MakeFx3ElecId(0U, 0U, 11U);
  d_y.sn_ratio = 7.0f;
  d_y.charge_fc = 18.0f;

  CalibDigi d_mux;
  d_mux.event_key = 55U;
  d_mux.adm = 0U;
  d_mux.chip = 0U;
  d_mux.ch = 20U;
  d_mux.elec_id32 = MakeFx3ElecId(0U, 0U, 20U);
  d_mux.sn_ratio = 9.0f;
  d_mux.charge_fc = 25.0f;

  in.push_back(d_anchor);
  in.push_back(d_y);
  in.push_back(d_mux);
  frame.CommitSlotWritten(in_slot);
  frame.FreezeHeader();

  StageExecContext ctx{};
  ctx.slice = &slice;
  REQUIRE(stage->Process(frame, ctx, err));
  frame.CommitSlotWritten(out_slot);
  const auto& hits = frame.ConstColumn<StripHit>(out_slot);
  REQUIRE(hits.size() == 3U);
  bool saw_resolved_strip11 = false;
  for (const auto& h : hits.rows()) {
    if (h.ch == 20U) {
      REQUIRE(h.strip == 11);  // Selected strip 11 next to strip 10 anchor, not decoy strip 95!
      saw_resolved_strip11 = true;
    }
  }
  REQUIRE(saw_resolved_strip11);
}

TEST_CASE("LinearTrackFitter 5-of-6 single-missing-plane rescue & (N-1) outlier fallback",
          "[v2][track_rescue][issue7b]") {
  RegisterAll();
  std::string err;
  BatchSchema schema;
  const SlotId ev_slot = schema.DeclareColumn("events", EventHeader::kTypeName, "eb", &err);
  const SlotId sp_slot = schema.DeclareColumn("spacepoints", SpacePoint::kTypeName, "sp", &err);
  const SlotId tr_slot = schema.DeclareColumn("tracks", Track::kTypeName, "tf", &err);
  REQUIRE(tr_slot != kInvalidSlotId);

  auto stage = StageRegistry::Instance().Create("LinearTrackFitter");
  REQUIRE(stage != nullptr);
  StageConfig sc;
  sc.id = "tf";
  sc.type = "LinearTrackFitter";
  sc.params.Set("min_layers", "3");
  sc.params.Set("max_rmse_mm", "2.0");
  sc.params.Set("allow_single_missing_plane", "true");
  ConditionsBundle conds;
  REQUIRE(stage->Configure(sc, conds, schema, err));

  BatchFrame frame(schema);
  auto& evs = frame.MutableColumn<EventHeader>(ev_slot);
  auto& sps = frame.MutableColumn<SpacePoint>(sp_slot);

  // Event 0: 3 X + 2 Y (layer 1 missing Y -> single-axis X spacepoint), plus decoy.
  {
    EventHeader eh;
    eh.event_key = 10U;
    eh.trigger_id = 10U;
    eh.t0_ns = 1000U;
    evs.push_back(eh);
    sps.begin_event();
    auto push_sp = [&](std::int8_t l, double z, double x, double y, std::uint16_t flags) {
      SpacePoint sp;
      sp.event_key = 10U;
      sp.trigger_id = 10U;
      sp.layer = l;
      sp.z_mm = z;
      sp.x_mm = x;
      sp.y_mm = y;
      sp.cov_xx = (flags & kSpacePointSingleAxisY) ? 1e6f : 0.25f;
      sp.cov_yy = (flags & kSpacePointSingleAxisX) ? 1e6f : 0.25f;
      sp.cov_zz = 1.0f;
      sp.quality_flags = flags;
      sps.push_back(sp);
    };
    // True trajectory: x = 10 + 0.2*z, y = -5 - 0.1*z.
    push_sp(2, 240.0, 58.0, -29.0, 0U);
    push_sp(1, 120.0, 34.0, 0.0, kSpacePointSingleAxisX);
    push_sp(0, 0.0, 10.0, -5.0, 0U);
    sps.end_event();
  }

  // Event 1: 4 layers total where layer 1 is pure outlier (N-1 subset rescue across layers 3,2,0).
  {
    EventHeader eh;
    eh.event_key = 11U;
    eh.trigger_id = 11U;
    eh.t0_ns = 2000U;
    evs.push_back(eh);
    sps.begin_event();
    auto push_full = [&](std::int8_t l, double z, double x, double y) {
      SpacePoint sp;
      sp.event_key = 11U;
      sp.trigger_id = 11U;
      sp.layer = l;
      sp.z_mm = z;
      sp.x_mm = x;
      sp.y_mm = y;
      sp.cov_xx = 0.25f;
      sp.cov_yy = 0.25f;
      sp.cov_zz = 1.0f;
      sps.push_back(sp);
    };
    push_full(3, 360.0, 82.0, -41.0);
    push_full(2, 240.0, 58.0, -29.0);
    push_full(1, 120.0, 180.0, 140.0);  // bad noise hit only on layer 1
    push_full(0, 0.0, 10.0, -5.0);
    sps.end_event();
  }

  frame.CommitSlotWritten(ev_slot);
  frame.CommitSlotWritten(sp_slot);
  frame.FreezeHeader();
  StageExecContext ctx{};
  REQUIRE(stage->Process(frame, ctx, err));
  frame.CommitSlotWritten(tr_slot);

  const auto& trs = frame.ConstColumn<Track>(tr_slot);
  REQUIRE(trs.size() == 2U);
  REQUIRE(trs[0].n_layers_x == 3U);
  REQUIRE(trs[0].n_layers_y == 2U);
  REQUIRE(trs[0].x0_mm == Catch::Approx(10.0).margin(0.5));
  REQUIRE(trs[0].kx == Catch::Approx(0.2).margin(0.01));
  REQUIRE(trs[1].n_layers_x == 3U);
  REQUIRE(trs[1].n_layers_y == 3U);
  REQUIRE(trs[1].x0_mm == Catch::Approx(10.0).margin(0.5));
  REQUIRE(trs[1].rmse_x_mm < 0.1);
}

TEST_CASE("Hybrid Planar + TPC reconstruction via T5_hybrid_planar_tpc.toml", "[v2][tpc][hybrid]") {
  RegisterAll();
  const std::string scratch = MakeScratchDir("hybrid_tpc");
  const std::string t5_toml =
      std::string(MUON_CORE_TOPOLOGIES_DIR) + "/T5_hybrid_planar_tpc.toml";

  // Build synthetic paired .edm files for sources `planar` and `tpc`.
  const std::string planar_edm = scratch + "/planar.edm";
  const std::string tpc_edm = scratch + "/tpc.edm";
  std::string err;

  muon::conditions::v3::ConditionsBindingConfig cbind{};
  cbind.package_dir = std::string(MUON_CORE_CONDITIONS_DIR) + "/shentie";
  cbind.spec.defaults.missing_policy = muon::conditions::v3::MissingPolicy::kAllowSyntheticDefaults;
  std::unique_ptr<muon::conditions::v3::ConditionsProvider> cprov;
  REQUIRE(muon::conditions::v3::ConditionsProvider::Open(cbind, cprov, err));
  std::shared_ptr<const muon::conditions::v3::ConditionsSlice> cslice;
  REQUIRE(cprov->AcquireSlice(5000000ULL, cslice, err));
  const auto geom = cslice->GetDerived<muon::conditions::v3::PlanarEffectiveGeometry>();
  REQUIRE(geom != nullptr);

  // True cosmic track: x(z) = 17.0 + 0.1*z, y(z) = -8.0 + 0.05*z.
  {
    BatchSchema p_schema;
    const SlotId ev_slot = p_schema.DeclareColumn("events", EventHeader::kTypeName, "planar", &err);
    const SlotId cl_slot = p_schema.DeclareColumn("event.clusters", Cluster1D::kTypeName, "planar", &err);
    REQUIRE(ev_slot != kInvalidSlotId);
    REQUIRE(cl_slot != kInvalidSlotId);

    EdmBinarySink sink(planar_edm);
    REQUIRE(sink.Open(p_schema, err));
    for (std::uint64_t b = 0U; b < 3U; ++b) {
      BatchFrame f(p_schema);
      f.set_batch_id(b);
      f.set_seq_no(b);
      f.set_event_key(b);
      f.set_timestamp_ns(5000000ULL + b * 10000ULL);
      auto& evs = f.MutableColumn<EventHeader>(ev_slot);
      EventHeader eh;
      eh.event_key = b;
      eh.trigger_id = static_cast<std::uint32_t>(b);
      eh.t0_ns = f.timestamp_ns();
      evs.push_back(eh);

      auto& cls = f.MutableColumn<Cluster1D>(cl_slot);
      cls.begin_event();
      for (int l = 0; l < 3; ++l) {
        const auto* ch = geom->FindChamber(l);
        REQUIRE(ch != nullptr);
        const double lz = ch->z_center_mm + ch->dz_mm;
        const double wx = 17.0 + 0.1 * lz;
        const double wy = -8.0 + 0.05 * lz;
        const double c = std::cos(-ch->dphi_z_rad);
        const double s = std::sin(-ch->dphi_z_rad);
        const double tx = wx - ch->dx_mm;
        const double ty = wy - ch->dy_mm;
        const double lx = c * tx - s * ty;
        const double ly = s * tx + c * ty;
        Cluster1D cx, cy;
        cx.event_key = b;
        cx.layer = static_cast<std::int8_t>(l);
        cx.axis = 'X';
        cx.pos_local_mm = static_cast<float>(lx);
        cx.pos_sigma_mm = 0.5f;
        cx.total_charge_fc = 40.0f;
        cy.event_key = b;
        cy.layer = static_cast<std::int8_t>(l);
        cy.axis = 'Y';
        cy.pos_local_mm = static_cast<float>(ly);
        cy.pos_sigma_mm = 0.5f;
        cy.total_charge_fc = 42.0f;
        cls.push_back(cx);
        cls.push_back(cy);
      }
      cls.end_event();
      f.CommitSlotWritten(ev_slot);
      f.CommitSlotWritten(cl_slot);
      f.FreezeHeader();
      REQUIRE(sink.Consume(f, err));
    }
    REQUIRE(sink.Close(err));
  }
  {
    BatchSchema t_schema;
    const SlotId wf_slot =
        t_schema.DeclareColumn("digis.waveform", WaveformDigi::kTypeName, "tpc", &err);
    REQUIRE(wf_slot != kInvalidSlotId);

    EdmBinarySink sink(tpc_edm);
    REQUIRE(sink.Open(t_schema, err));
    // T5 sets layer=3, v_drift=0.05 mm/ns, t0_ns=0, z_offset_mm=-220.0.
    // Drift 2400 ns => z = -100.0 mm => track gives (x, y) = (7.0, -13.0).
    // 16x16 pad grid centered at (7.5, 7.5) with pitch 2mm => col=11, row=1 => channel=1*16+11=27.
    for (std::uint64_t b = 0U; b < 3U; ++b) {
      BatchFrame f(t_schema);
      f.set_batch_id(b);
      f.set_seq_no(b);
      f.set_event_key(b);
      f.set_timestamp_ns(5000000ULL + b * 10000ULL);
      auto& wfs = f.MutableColumn<WaveformDigi>(wf_slot);
      WaveformDigi w;
      w.event_key = b;
      w.timestamp_ns = f.timestamp_ns();
      w.elec_id = MakeElecId32(4U, 0U, 27U);
      w.t0_ns = 2400.0f;
      w.dt_ns = 20.0f;
      w.peak_adc = 900.0f;
      w.integral_adc = 1200.0f;
      w.sample_count = 32U;
      wfs.push_back(w);
      f.CommitSlotWritten(wf_slot);
      f.FreezeHeader();
      REQUIRE(sink.Consume(f, err));
    }
    REQUIRE(sink.Close(err));
  }

  PipelineConfig cfg;
  REQUIRE(LoadPipelineConfigFromToml(t5_toml, cfg, err));
  cfg.conditions.binding.package_dir = std::string(MUON_CORE_CONDITIONS_DIR) + "/shentie";
  cfg.sources[0].path = planar_edm;
  cfg.sources[1].path = tpc_edm;
  cfg.outputs[0].kind = "memory";
  cfg.outputs[0].path.clear();

  std::unique_ptr<CompiledPipeline> pipe;
  REQUIRE(PipelineCompiler::Compile(cfg, {}, pipe, err));
  REQUIRE(pipe->AttachSource("planar", std::make_shared<EdmFileSource>(planar_edm), err));
  REQUIRE(pipe->AttachSource("tpc", std::make_shared<EdmFileSource>(tpc_edm), err));
  auto col = std::make_shared<MemoryTrackCollector>("tracks");
  REQUIRE(pipe->AttachSink("default", col, err));
  REQUIRE(pipe->Run(err));

  bool saw_tpc_sp = false;
  bool saw_planar_sp = false;
  for (const auto& sp : col->spacepoints) {
    if (sp.subdet_kind == static_cast<std::uint8_t>(SubdetKind::kTpcPad)) saw_tpc_sp = true;
    if (sp.subdet_kind == static_cast<std::uint8_t>(SubdetKind::kPlanarStrip)) saw_planar_sp = true;
  }
  REQUIRE(saw_tpc_sp);
  REQUIRE(saw_planar_sp);
  REQUIRE(col->tracks.size() == 3U);

  fs::remove_all(scratch);
}

TEST_CASE("MultiSourceSynchronizer timestamp_ns window join matches jittered auxiliary timestamps",
          "[v2][sync][timestamp_ns]") {
  RegisterAll();
  const std::string scratch = MakeScratchDir("ts_join");
  const std::string tracks_edm = scratch + "/tracks.edm";
  const std::string aux_edm = scratch + "/aux.edm";
  std::string err;

  // Notice event_keys are deliberately DISTINCT (1..3 vs 901..903) so ONLY timestamp_ns joins them!
  {
    BatchSchema s;
    const SlotId sl = s.DeclareColumn("tracks.world", Track::kTypeName, "t", &err);
    EdmBinarySink sink(tracks_edm);
    REQUIRE(sink.Open(s, err));
    const std::uint64_t ts_list[3] = {100000000ULL, 100050000ULL, 100120000ULL};
    for (std::uint64_t i = 0; i < 3U; ++i) {
      BatchFrame f(s);
      f.set_batch_id(i);
      f.set_seq_no(i);
      f.set_event_key(i + 1U);
      f.set_timestamp_ns(ts_list[i]);
      Track tr;
      tr.event_key = i + 1U;
      tr.t0_ns = ts_list[i];
      tr.x0_mm = static_cast<double>(i);
      f.MutableColumn<Track>(sl).push_back(tr);
      f.CommitSlotWritten(sl);
      f.FreezeHeader();
      REQUIRE(sink.Consume(f, err));
    }
    REQUIRE(sink.Close(err));
  }
  {
    BatchSchema s;
    const SlotId sl = s.DeclareColumn("aux.samples", AuxSensorSample::kTypeName, "aux", &err);
    EdmBinarySink sink(aux_edm);
    REQUIRE(sink.Open(s, err));
    // First sample matches +4000ns, second is shifted out of window (+30000ns), third matches -2000ns!
    const std::uint64_t ts_list[3] = {100004000ULL, 100080000ULL, 100118000ULL};
    for (std::uint64_t i = 0; i < 3U; ++i) {
      BatchFrame f(s);
      f.set_batch_id(i);
      f.set_seq_no(i);
      f.set_event_key(900U + i);
      f.set_timestamp_ns(ts_list[i]);
      AuxSensorSample ax;
      ax.timestamp_ns = ts_list[i];
      ax.temp_c = 25.0f + static_cast<float>(i);
      f.MutableColumn<AuxSensorSample>(sl).push_back(ax);
      f.CommitSlotWritten(sl);
      f.FreezeHeader();
      REQUIRE(sink.Consume(f, err));
    }
    REQUIRE(sink.Close(err));
  }

  PipelineConfig cfg;
  cfg.name = "timestamp_join_test";
  cfg.sources = {
      SourceSpec{"tr_src", "edm", tracks_edm, 1U, false},
      SourceSpec{"aux_src", "edm", aux_edm, 1U, false},
  };
  StageConfig join_st;
  join_st.id = "sync";
  join_st.type = "MultiSourceSynchronizer";
  join_st.from = {"tr_src", "aux_src"};
  join_st.params.Set("join_mode", "timestamp_ns");
  join_st.params.Set("window_ns", "10000");
  cfg.stages = {join_st};
  cfg.outputs = {OutputSpec{"default", "memory", "sync", "", {}}};

  struct FusedCollector final : public IDataSink {
    SlotId slot{kInvalidSlotId};
    std::vector<FusedEvent> fused;
    std::string_view Name() const noexcept override { return "FusedCollector"; }
    bool Open(const BatchSchema& s, std::string&) override {
      slot = s.FindSlot("events.fused");
      return slot != kInvalidSlotId;
    }
    bool Consume(const BatchFrame& frame, std::string&) override {
      if (frame.SlotWritten(slot)) {
        const auto& tbl = frame.ConstColumn<FusedEvent>(slot);
        fused.insert(fused.end(), tbl.rows().begin(), tbl.rows().end());
      }
      return true;
    }
    bool Close(std::string&) override { return true; }
  };

  std::unique_ptr<CompiledPipeline> pipe;
  REQUIRE(PipelineCompiler::Compile(cfg, {}, pipe, err));
  REQUIRE(pipe->AttachSource("tr_src", std::make_shared<EdmFileSource>(tracks_edm), err));
  REQUIRE(pipe->AttachSource("aux_src", std::make_shared<EdmFileSource>(aux_edm), err));
  auto col = std::make_shared<FusedCollector>();
  REQUIRE(pipe->AttachSink("default", col, err));
  REQUIRE(pipe->Run(err));

  // Pairs 0 (100000000 vs 100004000) and 2 (100120000 vs 100118000) fuse; middle pair is outside 10us window!
  REQUIRE(col->fused.size() == 2U);
  REQUIRE(col->fused[0].sensor_temp_c == Catch::Approx(25.0));
  REQUIRE(col->fused[1].sensor_temp_c == Catch::Approx(27.0));

  fs::remove_all(scratch);
}

TEST_CASE("EdmBinarySink gap flush forward, ConvertDatToMcap timestamps, DqmMonitorStage & fail-fast",
          "[v2][io][dqm][compiler]") {
  RegisterAll();
  const std::string scratch = MakeScratchDir("io_dqm");
  const std::string f2_dat = std::string(MUON_CORE_FIXTURES_DIR) + "/f2_cosmic_t0.dat";
  std::string err;

  // 1. EdmBinarySink bounded gap flush forward when seq_no=1 is skipped forever (0, 2..70).
  {
    const std::string gap_edm = scratch + "/gapped.edm";
    BatchSchema schema;
    const SlotId sl = schema.DeclareColumn("events", EventHeader::kTypeName, "src", &err);
    EdmBinarySink sink(gap_edm);
    REQUIRE(sink.Open(schema, err));
    for (std::uint64_t s = 0U; s <= 70U; ++s) {
      if (s == 1U) continue;
      BatchFrame f(schema);
      f.set_seq_no(s);
      f.set_batch_id(s);
      f.set_event_key(s);
      EventHeader eh;
      eh.event_key = s;
      f.MutableColumn<EventHeader>(sl).push_back(eh);
      f.CommitSlotWritten(sl);
      f.FreezeHeader();
      REQUIRE(sink.Consume(f, err));
    }
    REQUIRE(sink.Close(err));

    EdmInspectSummary info;
    REQUIRE(InspectEdmFile(gap_edm, info, err));
    REQUIRE(info.frame_count == 70U);
  }

  // 2. ConvertDatToMcap uses real device timestamps + optional YYYYMMDD_HHMM dir UTC anchor.
  {
    const std::string dated_dir = scratch + "/20260715_1430";
    fs::create_directories(dated_dir);
    const std::string dated_dat = dated_dir + "/f2_cosmic_t0.dat";
    fs::copy_file(f2_dat, dated_dat, fs::copy_options::overwrite_existing);
    const std::string dated_mcap = scratch + "/dated.mcap";
    REQUIRE(ConvertDatToMcap(dated_dat, dated_mcap, "dated-run", 32U, err));

    BatchSchema ms;
    McapFileSource msrc(dated_mcap, 32U);
    REQUIRE(msrc.DeclareOutputColumns(ms, "primary", err));
    REQUIRE(msrc.Open(ms, err));
    BatchFrame mf(ms);
    std::uint64_t bid = 0, seq = 0, ek = 0;
    bool eof = false;
    REQUIRE(msrc.NextBatch(mf, bid, seq, ek, eof, err));
    REQUIRE(!eof);
    // 2026-07-15 UTC epoch is > 1.78e18 ns (not fake 1700000000ULL!).
    REQUIRE(mf.timestamp_ns() > 1750000000000000000ULL);
    msrc.Close();
  }

  // 3. DqmMonitorStage computes real counters & OpenMetrics gauges in full pipeline.
  {
    PipelineConfig cfg;
    const std::string t1_toml = std::string(MUON_CORE_TOPOLOGIES_DIR) + "/T1_standard_muon.toml";
    REQUIRE(LoadPipelineConfigFromToml(t1_toml, cfg, err));
    cfg.conditions.binding.package_dir = std::string(MUON_CORE_CONDITIONS_DIR) + "/shentie";
    const std::string prom_path = scratch + "/dqm.prom";
    StageConfig dqm_st;
    dqm_st.id = "dqm_mon";
    dqm_st.type = "DqmMonitorStage";
    dqm_st.from = {"site_transform"};
    dqm_st.params.Set("openmetrics_path", prom_path);
    cfg.stages.push_back(dqm_st);
    cfg.outputs = {OutputSpec{"default", "memory", "dqm_mon", "", {}}};

    std::unique_ptr<CompiledPipeline> pipe;
    REQUIRE(PipelineCompiler::Compile(cfg, {}, pipe, err));
    REQUIRE(pipe->AttachSource("primary", std::make_shared<RawDatFileSource>(f2_dat, 32U), err));
    auto col = std::make_shared<MemoryTrackCollector>("tracks.world");
    REQUIRE(pipe->AttachSink("default", col, err));
    REQUIRE(pipe->Run(err));
    REQUIRE(col->exposures.size() == 1U);
    REQUIRE(col->exposures[0].total_tracks > 0U);

    std::ifstream pfs(prom_path);
    REQUIRE(pfs.is_open());
    const std::string prom((std::istreambuf_iterator<char>(pfs)), std::istreambuf_iterator<char>());
    REQUIRE(prom.find("dqm_pipeline_hits") != std::string::npos);
    REQUIRE(prom.find("dqm_pipeline_tracks") != std::string::npos);
    REQUIRE(prom.find("dqm_pipeline_max_plane_occupancy") != std::string::npos);
  }

  // 4. Fail-fast on nonexistent or pruned OutputSpec::from.
  {
    const std::string t6_toml =
        std::string(MUON_CORE_TOPOLOGIES_DIR) + "/T6_ab_compare_same_type.toml";
    PipelineConfig bad_cfg;
    REQUIRE(LoadPipelineConfigFromToml(t6_toml, bad_cfg, err));
    bad_cfg.conditions.binding.package_dir = std::string(MUON_CORE_CONDITIONS_DIR) + "/shentie";
    bad_cfg.outputs[0].from = "nonexistent_stage";
    std::unique_ptr<CompiledPipeline> pipe;
    REQUIRE(!PipelineCompiler::Compile(bad_cfg, {}, pipe, err));
    REQUIRE(err.find("nonexistent") != std::string::npos);

    PipelineConfig pruned_cfg;
    REQUIRE(LoadPipelineConfigFromToml(t6_toml, pruned_cfg, err));
    pruned_cfg.conditions.binding.package_dir = std::string(MUON_CORE_CONDITIONS_DIR) + "/shentie";
    CompileOptions opts;
    opts.until_stage = "event_builder";
    REQUIRE(!PipelineCompiler::Compile(pruned_cfg, opts, pipe, err));
    REQUIRE(err.find("pruned") != std::string::npos);
  }

  fs::remove_all(scratch);
}

TEST_CASE("CLI11 apps: muon-pipe unified v3 calibration/pose candidate staging, conditions verbs & --output-dir",
          "[v2][cli]") {
  const std::string scratch = MakeScratchDir("cli");
  const std::string f2_dat = std::string(MUON_CORE_FIXTURES_DIR) + "/f2_cosmic_t0.dat";
  const std::string shentie_pkg = std::string(MUON_CORE_CONDITIONS_DIR) + "/shentie";

  // 1. muon-pipe unified calibration subcommands: invalid threads rejected + publish-pose stages
  //    candidate .cond.toml / --out-candidate honoring explicit --valid-from-utc-ns 0 literally.
  {
    const auto r = RunProcessCapture(
        MUON_PIPE_BIN, {"extract", "--input", f2_dat, "--output", scratch + "/p.cond.ecsv", "--threads", "0"});
    REQUIRE(r.exit_code != 0);

    const std::string pose_cand = scratch + "/pose_cand.cond.db";
    const std::string pose_toml = scratch + "/station.extrinsics.cond.toml";
    const auto r_pose = RunProcessCapture(
        MUON_PIPE_BIN,
        {"publish-pose", "--output", pose_toml, "--out-candidate", pose_cand,
         "--mount-rotation", "0,15,0", "--valid-from-utc-ns", "0"});
    REQUIRE(r_pose.exit_code == 0);
    const auto j_pose = nlohmann::json::parse(r_pose.stdout_str);
    REQUIRE(j_pose.value("ok", false) == true);
    REQUIRE(fs::exists(pose_toml));
    REQUIRE(fs::exists(pose_cand));

    const auto r_env_bad = RunProcessCapture(
        MUON_PIPE_BIN, {"inspect-calib", "--input", scratch + "/any.csv"},
        {{"MUON_PIPE_CLI_CONFIG", scratch + "/nonexistent_pipe_cli.ini"}});
    REQUIRE(r_env_bad.exit_code != 0);
  }

  // 2. muon-pipe conditions init & inspect work read-only on v3 SQLite store.
  {
    const std::string cond_db = scratch + "/v3.cond.db";
    const auto r_init = RunProcessCapture(
        MUON_PIPE_BIN,
        {"conditions", "init", "--db", cond_db, "--conditions-package", shentie_pkg,
         "--station-id", "v2-feat-station"});
    REQUIRE(r_init.exit_code == 0);
    const auto r_insp = RunProcessCapture(
        MUON_PIPE_BIN, {"conditions", "inspect", "--db", cond_db, "--explain"});
    REQUIRE(r_insp.exit_code == 0);
    const auto j_insp = nlohmann::json::parse(r_insp.stdout_str);
    REQUIRE(j_insp.value("ok", false) == true);
  }

  // 3. muon-pipe run T6 --output-dir emits non-colliding A/B JSONL outputs.
  {
    const std::string t6_toml =
        std::string(MUON_CORE_TOPOLOGIES_DIR) + "/T6_ab_compare_same_type.toml";
    const std::string out_dir = scratch + "/t6_out";
    const auto r = RunProcessCapture(
        MUON_PIPE_BIN,
        {"run", "--config", t6_toml, "--input", f2_dat, "--conditions-package", shentie_pkg,
         "--output-dir", out_dir});
    REQUIRE(r.exit_code == 0);
    REQUIRE(fs::exists(out_dir + "/tracks_ols.jsonl"));
    REQUIRE(fs::exists(out_dir + "/tracks_ransac.jsonl"));
    const auto j = nlohmann::json::parse(r.stdout_str);
    REQUIRE(j["pipeline"] == "T6_ab_compare_same_type");
    bool saw_ols = false;
    bool saw_ransac = false;
    for (const auto& m : j["metrics"]) {
      if (m["stage_id"] == "track_ols") {
        REQUIRE(m["output_columns"][0]["tag"] == "tracks.ols");
        REQUIRE(m["output_columns"][0]["rows"].get<std::uint64_t>() >= 8U);
        saw_ols = true;
      }
      if (m["stage_id"] == "track_ransac") {
        REQUIRE(m["output_columns"][0]["tag"] == "tracks.ransac");
        REQUIRE(m["output_columns"][0]["rows"].get<std::uint64_t>() >= 7U);
        saw_ransac = true;
      }
    }
    REQUIRE(saw_ols);
    REQUIRE(saw_ransac);

    // 5. MUON_PIPE_CLI_CONFIG env var honors both missing-file error and real INI option loading.
    const auto r_pipe_env_bad = RunProcessCapture(
        MUON_PIPE_BIN, {"list-stages"},
        {{"MUON_PIPE_CLI_CONFIG", scratch + "/missing_pipe_cli.ini"}});
    REQUIRE(r_pipe_env_bad.exit_code != 0);

    const std::string ini_path = scratch + "/pipe_cli.ini";
    {
      std::ofstream ini(ini_path);
      ini << "[run]\nconfig = \"" << t6_toml << "\"\n"
          << "input = \"" << f2_dat << "\"\n"
          << "conditions-package = \"" << shentie_pkg << "\"\n"
          << "output-dir = \"" << scratch << "/t6_env_out\"\n";
    }
    const auto r_pipe_env_ok =
        RunProcessCapture(MUON_PIPE_BIN, {"run"}, {{"MUON_PIPE_CLI_CONFIG", ini_path}});
    REQUIRE(r_pipe_env_ok.exit_code == 0);
    REQUIRE(fs::exists(scratch + "/t6_env_out/tracks_ols.jsonl"));
    REQUIRE(fs::exists(scratch + "/t6_env_out/tracks_ransac.jsonl"));
  }

  fs::remove_all(scratch);
}

TEST_CASE("TriggerEventBuilder FlushWindowed streams without deadlock under bounded event_depot_capacity",
          "[v2][pipeline][window_emit][regression]") {
  RegisterAll();
  const std::string t1_toml =
      std::string(MUON_CORE_TOPOLOGIES_DIR) + "/T1_standard_muon.toml";
  const std::string f2_dat =
      std::string(MUON_CORE_FIXTURES_DIR) + "/f2_cosmic_t0.dat";
  std::string err;

  auto run_with_limits = [&](std::size_t depot_cap, std::uint32_t workers,
                             const char* window_triggers,
                             const char* events_per_frame) {
    PipelineConfig cfg;
    REQUIRE(LoadPipelineConfigFromToml(t1_toml, cfg, err));
    cfg.conditions.binding.package_dir = std::string(MUON_CORE_CONDITIONS_DIR) + "/shentie";
    cfg.event_depot_capacity = depot_cap;
    cfg.workers = workers;
    for (auto& st : cfg.stages) {
      if (st.type == "TriggerEventBuilder") {
        st.params.Set("window_triggers", window_triggers);
        st.params.Set("events_per_frame", events_per_frame);
      }
    }
    cfg.outputs = {OutputSpec{"default", "memory", "site_transform", "", {}}};

    std::unique_ptr<CompiledPipeline> pipe;
    REQUIRE(PipelineCompiler::Compile(cfg, {}, pipe, err));
    REQUIRE(pipe->AttachSource("primary", std::make_shared<RawDatFileSource>(f2_dat, 64U), err));
    auto col = std::make_shared<MemoryTrackCollector>("tracks.world");
    REQUIRE(pipe->AttachSink("default", col, err));
    REQUIRE(pipe->Run(err));
    return col;
  };

  const auto unbounded_col = run_with_limits(64U, 0U, "64", "2");
  const auto bounded_col = run_with_limits(2U, 1U, "64", "2");

  REQUIRE(bounded_col->tracks.size() > 2U);
  REQUIRE(bounded_col->tracks.size() == unbounded_col->tracks.size());
  for (std::size_t i = 0; i < bounded_col->tracks.size(); ++i) {
    REQUIRE(bounded_col->tracks[i].x0_mm == Catch::Approx(unbounded_col->tracks[i].x0_mm));
    REQUIRE(bounded_col->tracks[i].y0_mm == Catch::Approx(unbounded_col->tracks[i].y0_mm));
    REQUIRE(bounded_col->tracks[i].kx == Catch::Approx(unbounded_col->tracks[i].kx));
    REQUIRE(bounded_col->tracks[i].ky == Catch::Approx(unbounded_col->tracks[i].ky));
    REQUIRE(bounded_col->tracks[i].rmse_x_mm == Catch::Approx(unbounded_col->tracks[i].rmse_x_mm));
    REQUIRE(bounded_col->tracks[i].rmse_y_mm == Catch::Approx(unbounded_col->tracks[i].rmse_y_mm));
  }
}

TEST_CASE("P1 promotions: CosmicTrackAligner, online EMA/hot-strip/coherent-burst & MCAP/Arrow CLI",
          "[v2][p1][alignment][nanoarrow]") {
  RegisterAll();
  const std::string scratch = MakeScratchDir("p1_prom");
  const std::string f2_dat = std::string(MUON_CORE_FIXTURES_DIR) + "/f2_cosmic_t0.dat";

  // 1. Eigen3 CosmicTrackAligner recovers injected L1 (dx, dy) + twist (dphi) accurately.
  {
    std::vector<muon::recon::AlignmentHitTriplet> trips;
    const double true_dx1 = 1.50;
    const double true_dy1 = -0.80;
    const double true_dphi1 = 0.004;
    for (int i = 0; i < 120; ++i) {
      const double x0 = -120.0 + (i % 11) * 24.0;
      const double y0 = -100.0 + ((i / 11) % 10) * 22.0;
      const double kx = -0.35 + ((i % 7) - 3) * 0.12;
      const double ky = 0.28 - (((i * 3) % 7) - 3) * 0.10;
      muon::recon::AlignmentHitTriplet tr{};
      tr.z_mm = {-150.0, 0.0, 150.0};
      for (int l = 0; l < 3; ++l) {
        const double xt = x0 + kx * tr.z_mm[l];
        const double yt = y0 + ky * tr.z_mm[l];
        if (l == 1) {
          const double c = std::cos(-true_dphi1);
          const double s = std::sin(-true_dphi1);
          const double sx = xt - true_dx1;
          const double sy = yt - true_dy1;
          tr.x_mm[l] = c * sx - s * sy;
          tr.y_mm[l] = s * sx + c * sy;
        } else {
          tr.x_mm[l] = xt;
          tr.y_mm[l] = yt;
        }
      }
      trips.push_back(tr);
    }
    const auto ares = muon::recon::SolveThreeLayerCosmicAlignment(trips, 8U, 10.0);
    REQUIRE(ares.tracks_used == 120U);
    REQUIRE(ares.rms_residual_before_mm > 0.5);
    REQUIRE(ares.rms_residual_after_mm < 0.02);
    REQUIRE(ares.dx_mm[1] == Catch::Approx(true_dx1).margin(0.02));
    REQUIRE(ares.dy_mm[1] == Catch::Approx(true_dy1).margin(0.02));
    REQUIRE(ares.dphi_rad[1] == Catch::Approx(true_dphi1).margin(5e-4));
  }

  // 2. Coherent burst detector triggers ONLY on dense >=48-ch burst frames, never sparse cosmic.
  {
    std::string err;
    BatchSchema schema;
    const SlotId in_slot = schema.DeclareColumn("digis.ped", CalibDigi::kTypeName, "ped", &err);
    const SlotId out_slot = schema.DeclareColumn("digis.cm", CalibDigi::kTypeName, "cm", &err);
    REQUIRE(out_slot != kInvalidSlotId);

    auto cm = StageRegistry::Instance().Create("CommonModeFilter");
    StageConfig sc;
    sc.id = "cm";
    sc.type = "CommonModeFilter";
    ConditionsBundle conds;
    REQUIRE(cm->Configure(sc, conds, schema, err));

    NodeMetrics metrics("cm", "CommonModeFilter", MetricsMode::kBasic);
    StageExecContext ctx;
    ctx.metrics = &metrics;

    BatchFrame sparse(schema);
    auto& sin = sparse.MutableColumn<CalibDigi>(in_slot);
    for (int ch = 0; ch < 4; ++ch) {
      CalibDigi d{};
      d.event_key = 1U;
      d.elec_id32 = MakeFx3ElecId(0U, 0U, static_cast<std::uint8_t>(ch));
      d.signal_adc = 250.0f;
      d.pedestal_sigma = 12.0f;
      d.sn_ratio = 20.0f;
      sin.push_back(d);
    }
    REQUIRE(cm->Process(sparse, ctx, err));
    REQUIRE(metrics.Snapshot().custom_gauges.empty());

    BatchFrame burst(schema);
    auto& bin = burst.MutableColumn<CalibDigi>(in_slot);
    for (int ch = 0; ch < 64; ++ch) {
      CalibDigi d{};
      d.event_key = 2U;
      d.elec_id32 = MakeFx3ElecId(0U, 0U, static_cast<std::uint8_t>(ch));
      d.signal_adc = 300.0f;
      d.pedestal_sigma = 10.0f;
      d.sn_ratio = 30.0f;
      bin.push_back(d);
    }
    REQUIRE(cm->Process(burst, ctx, err));
    const auto msnap = metrics.Snapshot();
    bool saw_burst = false;
    for (const auto& g : msnap.custom_gauges) {
      if (g.name == "coherent_burst_count" && g.value == Catch::Approx(1.0)) saw_burst = true;
    }
    REQUIRE(saw_burst);
  }

  // 3. MCAP conversion, muon-pipe inspect (--input + positional), Arrow export, muon_dqm on .mcap,
  //    and 4-col DAQ wire threshold CSV inspection.
  {
    const std::string shentie_pkg = std::string(MUON_CORE_CONDITIONS_DIR) + "/shentie";
    const std::string mcap_path = scratch + "/f2.mcap";
    const auto r_conv = RunProcessCapture(
        MUON_PIPE_BIN, {"convert", "--input", f2_dat, "--output", mcap_path, "--run-id", "test-mcap"});
    REQUIRE(r_conv.exit_code == 0);
    REQUIRE(fs::exists(mcap_path));

    const auto r_insp_opt = RunProcessCapture(MUON_PIPE_BIN, {"inspect", "--input", mcap_path});
    REQUIRE(r_insp_opt.exit_code == 0);
    REQUIRE(nlohmann::json::parse(r_insp_opt.stdout_str)["format"] == "mcap");

    const std::string arrow_path = scratch + "/tracks.arrow";
    const auto r_exp = RunProcessCapture(
        MUON_PIPE_BIN, {"export", "-i", mcap_path, "--conditions-package", shentie_pkg,
                        "-o", arrow_path});
    REQUIRE(r_exp.exit_code == 0);
    const auto j_exp = nlohmann::json::parse(r_exp.stdout_str);
    REQUIRE(j_exp["ok"] == true);
    REQUIRE(j_exp["format"] == "arrow");
    REQUIRE(j_exp["rows_exported"].get<std::uint64_t>() > 0U);
    {
      std::ifstream afs(arrow_path, std::ios::binary);
      char hdr[6]{};
      afs.read(hdr, 6);
      REQUIRE(std::string(hdr, 6) == "ARROW1");
    }

    const auto r_qc_mcap = RunProcessCapture(
        MUON_PIPE_BIN,
        {"qc", "--run-dir", mcap_path, "--conditions-package", shentie_pkg,
         "--profile", "canary_fast"});
    REQUIRE(r_qc_mcap.exit_code == 0);
    const auto j_qc = nlohmann::json::parse(r_qc_mcap.stdout_str);
    REQUIRE(j_qc["events"].get<std::uint64_t>() == 110U);
    REQUIRE(j_qc["tracks_total"].get<std::uint64_t>() >= 7U);
    REQUIRE(j_qc["checks"]["plane_balance_ok"] == true);
    REQUIRE(j_qc["checks"]["hot_strip_ok"] == true);
    REQUIRE(j_qc["usability_status"] != "REJECT_UNUSABLE");

    const std::string wire_csv = scratch + "/wire.csv";
    {
      std::ofstream wfs(wire_csv);
      wfs << "adm,chip,ch,wire_threshold\n0,0,0,2100\n0,0,1,16384\n1,0,0,2050\n";
    }
    const auto r_w = RunProcessCapture(MUON_PIPE_BIN, {"inspect-calib", "--input", wire_csv});
    REQUIRE(r_w.exit_code == 0);
    const auto j_w = nlohmann::json::parse(r_w.stdout_str);
    REQUIRE(j_w["kind"] == "daq_wire_thresholds_csv");
    REQUIRE(j_w["masked_count"] == 1);
  }
}
