#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#define MCAP_IMPLEMENTATION
#include <mcap/mcap.hpp>

#include <nlohmann/json.hpp>

#include "muon/calibration/alignment_calibrator.hh"
#include "muon/calibration/calibration_stages.hh"
#include "muon/calibration/chamber_response_tuner.hh"
#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/document.hh"
#include "muon/conditions/v3/inspector_editor.hh"
#include "muon/conditions/v3/provider.hh"
#include "muon/conditions/v3/registry.hh"
#include "muon/conditions/v3/store.hh"
#include "muon/edm/batch_frame.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/column_schema.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/ids.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/edm/readout_edm.hh"
#include "muon/io/data_sinks.hh"
#include "muon/io/data_sources.hh"
#include "muon/io/edm_io.hh"
#include "muon/io/mcap_io.hh"
#include "muon/monitoring/monitoring_stages.hh"
#include "muon/pipeline/node_metrics.hh"
#include "muon/pipeline/pipeline_compiler.hh"
#include "muon/pipeline/stage_registry.hh"
#include "muon/preprocess/preprocess_stages.hh"
#include "muon/qc/qc_engine.hh"
#include "muon/qc/qc_types.hh"
#include "muon/recon/recon_stages.hh"

namespace {

namespace fs = std::filesystem;
namespace v3 = muon::conditions::v3;
using Catch::Approx;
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

struct ScratchGuard {
  fs::path path{};

  explicit ScratchGuard(const char* tag) {
    path = fs::temp_directory_path() /
           (std::string("muon_wave1_") + tag + "_" +
            std::to_string(static_cast<long>(::getpid())));
    std::error_code ec;
    fs::remove_all(path, ec);
    fs::create_directories(path, ec);
  }

  ~ScratchGuard() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }

  [[nodiscard]] std::string str() const { return path.string(); }
};

struct ProcessResult {
  int exit_code{-1};
  std::string stdout_str{};
  std::string stderr_str{};
};

ProcessResult RunMuonPipe(const std::vector<std::string>& args) {
  int out_pipe[2]{-1, -1};
  int err_pipe[2]{-1, -1};
  REQUIRE(::pipe(out_pipe) == 0);
  REQUIRE(::pipe(err_pipe) == 0);

  const std::string exe(MUON_PIPE_BIN);
  const pid_t pid = ::fork();
  REQUIRE(pid >= 0);
  if (pid == 0) {
    ::close(out_pipe[0]);
    ::close(err_pipe[0]);
    ::dup2(out_pipe[1], STDOUT_FILENO);
    ::dup2(err_pipe[1], STDERR_FILENO);
    ::close(out_pipe[1]);
    ::close(err_pipe[1]);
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
  ProcessResult res{};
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

std::unique_ptr<v3::ConditionsProvider> OpenPackageProvider(const std::string& pkg_dir) {
  v3::ConditionsBindingConfig bind{};
  bind.package_dir = pkg_dir;
  std::unique_ptr<v3::ConditionsProvider> prov;
  std::string err;
  REQUIRE(v3::ConditionsProvider::Open(bind, prov, err));
  REQUIRE(prov != nullptr);
  return prov;
}

std::vector<v3::EffectiveWindow> ListStoreWindows(const v3::SqliteConditionsStoreV3& ro,
                                                  std::string_view timeline,
                                                  std::string_view ctype) {
  std::vector<v3::EffectiveWindow> wins;
  std::string err;
  REQUIRE(ro.ListWindowsInRange(ctype, timeline, 0, v3::kOpenEndedValidToNs, nullptr, wins, err));
  return wins;
}

double FindCustomGauge(const StageMetricsSnapshot& snap, std::string_view name) {
  for (const auto& g : snap.custom_gauges) {
    if (g.name == name) return g.value;
  }
  return -1.0;
}

}  // namespace

TEST_CASE("TD-QUAL-14: Auto-derive & cross-check adc_fc_per_lsb from WireFx3 0x82 ChipDiag REG0[7:0]",
          "[TD-QUAL-14]") {
  RegisterAll();
  const std::string shentie_pkg = std::string(MUON_CORE_CONDITIONS_DIR) + "/shentie";

  // 1. Validate ADAS1128 REG0[7:0] hardware gain extractor against Table 7 & Table 9 rules.
  {
    ChipDiag cd{};
    cd.crc_ok = true;
    cd.error_flags = 0U;
    cd.has_cr0 = true;
    cd.cr0_raw = 0x000101U;  // Word Mode REG0[8]=1, F=1
    CHECK(ExtractValidAdas1128Reg0GainCode(cd) == 1U);

    cd.cr0_raw = 0x000001U;  // Byte Mode REG0[8]=0, F=1
    CHECK(ExtractValidAdas1128Reg0GainCode(cd) == 1U);

    cd.cr0_raw = 0x00010FU;  // Word Mode, F=15
    CHECK(ExtractValidAdas1128Reg0GainCode(cd) == 15U);

    cd.cr0_raw = 0x0001FFU;  // Word Mode, F=255
    CHECK(ExtractValidAdas1128Reg0GainCode(cd) == 255U);

    // Reject F=0, RESET bit[22]=1, ADDR bit[21]=1, !has_cr0, error_flags != 0, !crc_ok.
    cd.cr0_raw = 0x000100U;
    CHECK(ExtractValidAdas1128Reg0GainCode(cd) == 0U);

    cd.cr0_raw = 0x400101U;  // bit[22] RESET = 1
    CHECK(ExtractValidAdas1128Reg0GainCode(cd) == 0U);

    cd.cr0_raw = 0x200101U;  // bit[21] ADDR = 1 (REG1, not REG0)
    CHECK(ExtractValidAdas1128Reg0GainCode(cd) == 0U);

    cd.cr0_raw = 0x000101U;
    cd.has_cr0 = false;
    CHECK(ExtractValidAdas1128Reg0GainCode(cd) == 0U);

    cd.has_cr0 = true;
    cd.error_flags = 1U;
    CHECK(ExtractValidAdas1128Reg0GainCode(cd) == 0U);

    cd.error_flags = 0U;
    cd.crc_ok = false;
    CHECK(ExtractValidAdas1128Reg0GainCode(cd) == 0U);
  }

  auto prov = OpenPackageProvider(shentie_pkg);
  std::string err;
  std::shared_ptr<const v3::ConditionsSlice> slice;
  REQUIRE(prov->AcquireSlice(0, slice, err));
  REQUIRE(slice != nullptr);

  const auto cmap_slot =
      v3::ConditionTypeRegistry::Instance().SlotForType(v3::PlanarChannelMap::kTypeId);
  const auto cmap = slice->Get<v3::PlanarChannelMap>(cmap_slot);
  REQUIRE(cmap != nullptr);
  REQUIRE(!cmap->adc_fc_per_lsb.empty());
  const double nominal_fc = cmap->adc_fc_per_lsb[0];  // 0.00475914 (F=15)
  REQUIRE(nominal_fc == Approx(15.0 * kAdas1128FcCoeffPerGainCode).epsilon(1e-4));

  ConditionsBundle conds{};
  conds.binding.package_dir = shentie_pkg;
  conds.initial_slice = slice;

  // 2. GasGainNormalizer:
  //    (a) Compiles cleanly when optional `chips.diag` slot is absent from BatchSchema.
  {
    auto stage = StageRegistry::Instance().Create("GasGainNormalizer");
    REQUIRE(stage != nullptr);
    BatchSchema schema_no_diag;
    const SlotId in_s =
        schema_no_diag.DeclareColumn("digis.cm", CalibDigi::kTypeName, "cm_filter", &err);
    const SlotId out_s =
        schema_no_diag.DeclareColumn("digis.gain", CalibDigi::kTypeName, "gain_norm", &err);
    REQUIRE(in_s != kInvalidSlotId);
    REQUIRE(out_s != kInvalidSlotId);

    StageConfig scfg{};
    scfg.id = "gain_norm";
    scfg.type = "GasGainNormalizer";
    scfg.params.Set("apply_townsend_correction", "false");
    REQUIRE(stage->Configure(scfg, conds, schema_no_diag, err));

    BatchFrame frame(schema_no_diag);
    frame.SetConditionsSliceOpaque(slice);
    CalibDigi d{};
    d.adm = 0U;
    d.chip = 0U;
    d.ch = 5U;
    d.elec_id32 = MakeFx3ElecId(0U, 0U, 5U);
    d.signal_adc = 1000.0f;
    frame.MutableColumn<CalibDigi>(in_s).push_back(d);
    frame.MarkSlotWritten(in_s);

    NodeMetrics metrics("gain_norm", "GasGainNormalizer", MetricsMode::kBasic);
    StageExecContext ctx{};
    ctx.conditions = &conds;
    ctx.slice = slice.get();
    ctx.metrics = &metrics;
    REQUIRE(stage->Process(frame, ctx, err));
    REQUIRE(frame.SlotWritten(out_s));
    const auto& out_rows = frame.ConstColumn<CalibDigi>(out_s).rows();
    REQUIRE(out_rows.size() == 1U);
    CHECK(out_rows[0].charge_fc == Approx(1000.0 * nominal_fc).epsilon(1e-4));
  }

  //    (b) With `chips.diag` bound: falls back when hw_f==0; auto-scales with F=1 (0x000101)
  //        and exports observed_adc_gain_code_f + reg0_gain_mismatch_digis; respects
  //        `auto_scale_reg0_gain = false`.
  {
    BatchSchema schema;
    const SlotId in_s = schema.DeclareColumn("digis.cm", CalibDigi::kTypeName, "cm_filter", &err);
    const SlotId diag_s =
        schema.DeclareColumn("chips.diag", ChipDiag::kTypeName, "decoder", &err);
    const SlotId out_s =
        schema.DeclareColumn("digis.gain", CalibDigi::kTypeName, "gain_norm", &err);
    REQUIRE(in_s != kInvalidSlotId);
    REQUIRE(diag_s != kInvalidSlotId);
    REQUIRE(out_s != kInvalidSlotId);

    auto stage = StageRegistry::Instance().Create("GasGainNormalizer");
    StageConfig scfg{};
    scfg.id = "gain_norm";
    scfg.type = "GasGainNormalizer";
    scfg.params.Set("apply_townsend_correction", "false");
    REQUIRE(stage->Configure(scfg, conds, schema, err));

    // Legacy/synthetic frame without 0x82 CR0 -> unchanged nominal_fc.
    {
      BatchFrame f_legacy(schema);
      f_legacy.SetConditionsSliceOpaque(slice);
      CalibDigi d{};
      d.adm = 0U;
      d.chip = 1U;
      d.ch = 10U;
      d.elec_id32 = MakeFx3ElecId(0U, 1U, 10U);
      d.signal_adc = 1000.0f;
      f_legacy.MutableColumn<CalibDigi>(in_s).push_back(d);
      f_legacy.MarkSlotWritten(in_s);

      ChipDiag cd_no_cr0{};
      cd_no_cr0.adm = 0U;
      cd_no_cr0.chip = 1U;
      cd_no_cr0.has_cr0 = false;
      f_legacy.MutableColumn<ChipDiag>(diag_s).push_back(cd_no_cr0);
      f_legacy.MarkSlotWritten(diag_s);

      NodeMetrics metrics("gain_norm", "GasGainNormalizer", MetricsMode::kBasic);
      StageExecContext ctx{};
      ctx.conditions = &conds;
      ctx.slice = slice.get();
      ctx.metrics = &metrics;
      REQUIRE(stage->Process(f_legacy, ctx, err));
      const auto& out_rows = f_legacy.ConstColumn<CalibDigi>(out_s).rows();
      REQUIRE(out_rows.size() == 1U);
      CHECK(out_rows[0].charge_fc == Approx(1000.0 * nominal_fc).epsilon(1e-4));
    }

    // Hardware REG0 F=1 (0x000101) while cmap has F=15 -> auto-derives 0.00031727616 fC/LSB!
    {
      BatchFrame f_hw(schema);
      f_hw.SetConditionsSliceOpaque(slice);
      for (std::uint8_t ch = 0U; ch < 3U; ++ch) {
        CalibDigi d{};
        d.adm = 0U;
        d.chip = 1U;
        d.ch = ch;
        d.elec_id32 = MakeFx3ElecId(0U, 1U, ch);
        d.signal_adc = 1000.0f;
        f_hw.MutableColumn<CalibDigi>(in_s).push_back(d);
      }
      f_hw.MarkSlotWritten(in_s);

      ChipDiag cd_f1{};
      cd_f1.adm = 0U;
      cd_f1.chip = 1U;
      cd_f1.crc_ok = true;
      cd_f1.error_flags = 0U;
      cd_f1.has_cr0 = true;
      cd_f1.cr0_raw = 0x000101U;  // F = 1
      f_hw.MutableColumn<ChipDiag>(diag_s).push_back(cd_f1);
      f_hw.MarkSlotWritten(diag_s);

      NodeMetrics metrics("gain_norm", "GasGainNormalizer", MetricsMode::kBasic);
      StageExecContext ctx{};
      ctx.conditions = &conds;
      ctx.slice = slice.get();
      ctx.metrics = &metrics;
      REQUIRE(stage->Process(f_hw, ctx, err));
      const auto& out_rows = f_hw.ConstColumn<CalibDigi>(out_s).rows();
      REQUIRE(out_rows.size() == 3U);
      for (const auto& r : out_rows) {
        CHECK(r.charge_fc == Approx(1000.0 * kAdas1128FcCoeffPerGainCode).epsilon(1e-5));
      }

      const auto snap = metrics.Snapshot();
      CHECK(FindCustomGauge(snap, "observed_adc_gain_code_f") == Approx(1.0));
      CHECK(FindCustomGauge(snap, "reg0_gain_mismatch_digis") == Approx(3.0));
    }

    // `auto_scale_reg0_gain = false` disables hardware override.
    {
      auto stage_off = StageRegistry::Instance().Create("GasGainNormalizer");
      StageConfig scfg_off = scfg;
      scfg_off.params.Set("auto_scale_reg0_gain", "false");
      REQUIRE(stage_off->Configure(scfg_off, conds, schema, err));

      BatchFrame f_off(schema);
      f_off.SetConditionsSliceOpaque(slice);
      CalibDigi d{};
      d.adm = 0U;
      d.chip = 1U;
      d.ch = 0U;
      d.elec_id32 = MakeFx3ElecId(0U, 1U, 0U);
      d.signal_adc = 1000.0f;
      f_off.MutableColumn<CalibDigi>(in_s).push_back(d);
      f_off.MarkSlotWritten(in_s);

      ChipDiag cd_f1{};
      cd_f1.adm = 0U;
      cd_f1.chip = 1U;
      cd_f1.crc_ok = true;
      cd_f1.has_cr0 = true;
      cd_f1.cr0_raw = 0x000101U;
      f_off.MutableColumn<ChipDiag>(diag_s).push_back(cd_f1);
      f_off.MarkSlotWritten(diag_s);

      NodeMetrics metrics_off("gain_norm", "GasGainNormalizer", MetricsMode::kBasic);
      StageExecContext ctx{};
      ctx.conditions = &conds;
      ctx.slice = slice.get();
      ctx.metrics = &metrics_off;
      REQUIRE(stage_off->Process(f_off, ctx, err));
      CHECK(f_off.ConstColumn<CalibDigi>(out_s).rows()[0].charge_fc ==
            Approx(1000.0 * nominal_fc).epsilon(1e-4));
      const auto snap_off = metrics_off.Snapshot();
      CHECK(FindCustomGauge(snap_off, "observed_adc_gain_code_f") == Approx(1.0));
      CHECK(FindCustomGauge(snap_off, "reg0_gain_mismatch_digis") == Approx(1.0));
    }
  }

  // 3. TriggerEventBuilder forwards `chips.diag` -> `event.chips.diag` as per-event CSR slices
  //    across multi-batch (`>= 3` EventDepot batches) and multi-epoch (`F=15 -> F=30`) boundaries,
  //    and QcEngine / TrackingStatisticalQc prefer `event.chips.diag` over `chips.diag`.
  {
    BatchSchema eb_schema;
    const SlotId cl_in =
        eb_schema.DeclareColumn("clusters", Cluster1D::kTypeName, "centroid_fitter", &err);
    const SlotId dg_in =
        eb_schema.DeclareColumn("chips.diag", ChipDiag::kTypeName, "decoder", &err);
    const SlotId ev_out =
        eb_schema.DeclareColumn("events", EventHeader::kTypeName, "event_builder", &err);
    const SlotId ev_cl_out =
        eb_schema.DeclareColumn("event.clusters", Cluster1D::kTypeName, "event_builder", &err);
    const SlotId ev_dg_out =
        eb_schema.DeclareColumn("event.chips.diag", ChipDiag::kTypeName, "event_builder", &err);
    REQUIRE(cl_in != kInvalidSlotId);
    REQUIRE(dg_in != kInvalidSlotId);
    REQUIRE(ev_out != kInvalidSlotId);
    REQUIRE(ev_cl_out != kInvalidSlotId);
    REQUIRE(ev_dg_out != kInvalidSlotId);

    auto eb = StageRegistry::Instance().Create("TriggerEventBuilder");
    REQUIRE(eb != nullptr);
    const auto eb_desc = eb->Describe();
    bool saw_diags_in_port = false;
    bool saw_ev_diags_out_port = false;
    for (const auto& p : eb_desc.ports) {
      if (p.port == "diags" && p.default_tag == "chips.diag" && !p.required && !p.is_output) {
        saw_diags_in_port = true;
      }
      if (p.port == "event_diags" && p.default_tag == "event.chips.diag" && !p.required &&
          p.is_output) {
        saw_ev_diags_out_port = true;
      }
    }
    CHECK(saw_diags_in_port);
    CHECK(saw_ev_diags_out_port);

    StageConfig eb_cfg{};
    eb_cfg.id = "event_builder";
    eb_cfg.type = "TriggerEventBuilder";
    eb_cfg.params.Set("window_triggers", "4");
    eb_cfg.params.Set("events_per_frame", "2");
    REQUIRE(eb->Configure(eb_cfg, conds, eb_schema, err));

    FrameDepot readout_depot(8U, eb_schema, DepotKind::kReadout);
    FrameDepot event_depot(8U, eb_schema, DepotKind::kEvent);
    std::vector<FrameLease> emitted;
    StageExecContext eb_ctx{};
    eb_ctx.conditions = &conds;
    eb_ctx.slice = slice.get();
    eb_ctx.schema = &eb_schema;
    eb_ctx.event_depot = &event_depot;

    // Push 4 readout frames spanning 8 real events (2 events/frame -> 4 emitted EventDepot frames):
    //   Events 1..4: epoch 0, gain F=15 (cr0_raw = 0x00010F), 2 ADM diags/event
    //   Events 5..8: epoch 1, gain F=30 (cr0_raw = 0x00011E), 3 ADM diags/event
    //   Plus a zero-cluster diag-only trigger (event_key=999) to ensure no phantom event/leakage.
    for (std::uint32_t rf = 0U; rf < 4U; ++rf) {
      auto in_lease = readout_depot.TryAcquire();
      REQUIRE(static_cast<bool>(in_lease));
      const std::uint32_t epoch_idx = (rf < 2U) ? 0U : 1U;
      const std::uint8_t gain_f = (rf < 2U) ? 15U : 30U;
      const std::size_t n_adms = (rf < 2U) ? 2U : 3U;
      in_lease->SetConditionsSliceOpaque(slice);
      in_lease->set_exposure_epoch_idx(epoch_idx);

      for (std::uint32_t off = 0U; off < 2U; ++off) {
        const std::uint64_t ev_key = static_cast<std::uint64_t>(rf * 2U + off + 1U);
        Cluster1D c{};
        c.event_key = ev_key;
        c.trigger_id = static_cast<std::uint32_t>(ev_key);
        c.unwrapped_ticks = ev_key * 1000ULL;
        c.layer = 0;
        c.axis = 'X';
        c.strip_count = 1U;
        c.total_charge_fc = 25.0f;
        c.max_sn = 15.0f;
        in_lease->MutableColumn<Cluster1D>(cl_in).push_back(c);

        for (std::size_t adm = 0U; adm < n_adms; ++adm) {
          ChipDiag cd{};
          cd.event_key = ev_key;
          cd.trigger_id = static_cast<std::uint32_t>(ev_key);
          cd.unwrapped_ticks = c.unwrapped_ticks;
          cd.adm = static_cast<std::uint8_t>(adm);
          cd.chip = 0U;
          cd.crc_ok = true;
          cd.has_cr0 = true;
          cd.cr0_raw = 0x000100U | static_cast<std::uint32_t>(gain_f);
          in_lease->MutableColumn<ChipDiag>(dg_in).push_back(cd);
        }
      }
      if (rf == 1U) {
        ChipDiag empty_trig_cd{};
        empty_trig_cd.event_key = 999U;
        empty_trig_cd.trigger_id = 999U;
        empty_trig_cd.adm = 0U;
        empty_trig_cd.crc_ok = true;
        empty_trig_cd.has_cr0 = true;
        empty_trig_cd.cr0_raw = 0x00017FU;
        in_lease->MutableColumn<ChipDiag>(dg_in).push_back(empty_trig_cd);
      }
      in_lease->MarkSlotWritten(cl_in);
      in_lease->MarkSlotWritten(dg_in);
      REQUIRE(eb->ProcessWindowed(in_lease, emitted, eb_ctx, err));
    }
    REQUIRE(eb->FlushWindowed(emitted, eb_ctx, err));
    REQUIRE(emitted.size() == 4U);

    for (std::size_t b = 0U; b < emitted.size(); ++b) {
      const auto& out_f = *emitted[b];
      REQUIRE(out_f.SlotWritten(ev_out));
      REQUIRE(out_f.SlotWritten(ev_cl_out));
      REQUIRE(out_f.SlotWritten(ev_dg_out));
      CHECK_FALSE(out_f.SlotWritten(dg_in));

      const auto& ev_tbl = out_f.ConstColumn<EventHeader>(ev_out);
      const auto& diag_tbl = out_f.ConstColumn<ChipDiag>(ev_dg_out);
      REQUIRE(ev_tbl.size() == 2U);
      REQUIRE(diag_tbl.EventCount() == ev_tbl.size());

      const std::uint32_t exp_epoch = (b < 2U) ? 0U : 1U;
      const std::uint8_t exp_f = (b < 2U) ? 15U : 30U;
      const std::size_t exp_adms = (b < 2U) ? 2U : 3U;
      CHECK(out_f.exposure_epoch_idx() == exp_epoch);

      for (std::size_t ei = 0U; ei < ev_tbl.size(); ++ei) {
        const std::uint64_t expected_ekey = static_cast<std::uint64_t>(b * 2U + ei + 1U);
        CHECK(ev_tbl[ei].event_key == expected_ekey);
        const auto dslice = diag_tbl.event_slice(ei);
        REQUIRE(dslice.size == exp_adms);
        for (std::size_t di = 0U; di < dslice.size; ++di) {
          CHECK(dslice[di].event_key == expected_ekey);
          CHECK(dslice[di].adm == static_cast<std::uint8_t>(di));
          CHECK(ExtractValidAdas1128Reg0GainCode(dslice[di]) == exp_f);
        }
      }
    }

    // Full QcEngine + TrackingStatisticalQc check preferring `event.chips.diag` over `chips.diag`.
    BatchSchema qc_schema;
    const SlotId s_ev = qc_schema.DeclareColumn("events", EventHeader::kTypeName, "eb", &err);
    const SlotId s_cl = qc_schema.DeclareColumn("clusters", Cluster1D::kTypeName, "eb", &err);
    const SlotId s_sp = qc_schema.DeclareColumn("spacepoints", SpacePoint::kTypeName, "sp", &err);
    const SlotId s_tr = qc_schema.DeclareColumn("tracks", Track::kTypeName, "tf", &err);
    const SlotId s_raw_dg =
        qc_schema.DeclareColumn("chips.diag", ChipDiag::kTypeName, "dec", &err);
    const SlotId s_dg =
        qc_schema.DeclareColumn("event.chips.diag", ChipDiag::kTypeName, "eb", &err);
    REQUIRE(s_ev != kInvalidSlotId);
    REQUIRE(s_cl != kInvalidSlotId);
    REQUIRE(s_sp != kInvalidSlotId);
    REQUIRE(s_tr != kInvalidSlotId);
    REQUIRE(s_raw_dg != kInvalidSlotId);
    REQUIRE(s_dg != kInvalidSlotId);

    muon::qc::QcProfile prof{};
    prof.profile_id = "td_qual_14_test";
    prof.min_events_qc = 10U;
    prof.min_tracks_qc = 10U;
    prof.min_ontrack_charge_mpv_fc = 1.0;
    prof.max_ontrack_charge_mpv_fc = 50.0;
    prof.enable_tag_and_probe = false;
    prof.enable_pull_and_alignment_qc = false;
    prof.enable_angular_tvd_check = false;

    muon::qc::QcEngine engine;
    REQUIRE(engine.Configure(prof, conds, qc_schema, err));

    BatchFrame qf(qc_schema);
    qf.SetConditionsSliceOpaque(slice);
    for (std::uint8_t adm = 0U; adm < 3U; ++adm) {
      ChipDiag drow{};
      drow.adm = adm;
      drow.chip = 0U;
      drow.crc_ok = true;
      drow.has_cr0 = true;
      drow.cr0_raw = 0x000101U;  // F = 1 across all 3 ADMs
      qf.MutableColumn<ChipDiag>(s_dg).push_back(drow);
    }
    qf.MarkSlotWritten(s_dg);

    const auto eff_geom = slice->GetDerived<v3::PlanarEffectiveGeometry>();
    REQUIRE(eff_geom != nullptr);
    REQUIRE(eff_geom->chambers.size() >= 3U);

    for (std::uint64_t ev = 1U; ev <= 12U; ++ev) {
      EventHeader eh{};
      eh.event_key = ev;
      eh.trigger_id = static_cast<std::uint32_t>(ev);
      eh.t0_ns = ev * 1'000'000ULL;
      qf.MutableColumn<EventHeader>(s_ev).push_back(eh);

      for (int l = 0; l < 3; ++l) {
        const double z = eff_geom->chambers[static_cast<std::size_t>(l)].z_center_mm;
        const int strip =
            100 + static_cast<int>((ev * 11U + static_cast<std::uint64_t>(l) * 7U) % 150U);
        for (char ax : {'X', 'Y'}) {
          Cluster1D cl{};
          cl.event_key = ev;
          cl.trigger_id = eh.trigger_id;
          cl.layer = static_cast<std::int8_t>(l);
          cl.axis = ax;
          cl.seed_strip = static_cast<std::int16_t>(strip);
          cl.centroid_strip = static_cast<float>(strip);
          cl.strip_count = 1U;  // single-strip negative-rail saturated hit at F=1 (~5.20 fC)
          cl.total_charge_fc = 5.20f;
          cl.max_sn = 18.0f;
          qf.MutableColumn<Cluster1D>(s_cl).push_back(cl);
        }

        SpacePoint sp{};
        sp.event_key = ev;
        sp.layer = static_cast<std::int8_t>(l);
        sp.subdet_kind = static_cast<std::uint8_t>(SubdetKind::kPlanarStrip);
        sp.x_mm = 0.0;
        sp.y_mm = 0.0;
        sp.z_mm = z;
        sp.cov_xx = 0.04f;
        sp.cov_yy = 0.04f;
        sp.cov_zz = 0.01f;
        sp.x_charge_fc = 5.20f;
        sp.y_charge_fc = 5.20f;
        sp.charge_fc = 10.40f;
        sp.x_cluster_size = 1U;
        sp.y_cluster_size = 1U;
        sp.x_max_sn = 18.0f;
        sp.y_max_sn = 18.0f;
        sp.plane_cluster_mult = 1U;
        qf.MutableColumn<SpacePoint>(s_sp).push_back(sp);
      }

      Track tr{};
      tr.event_key = ev;
      tr.trigger_id = eh.trigger_id;
      tr.t0_ns = eh.t0_ns;
      tr.frame_id = kTrackFrameDetector;
      tr.x0_mm = 0.0;
      tr.y0_mm = 0.0;
      tr.kx = 0.0;
      tr.ky = 0.0;
      tr.rmse_x_mm = 0.05;
      tr.rmse_y_mm = 0.05;
      tr.chi2 = 1.8;
      tr.ndf = 2U;
      tr.n_layers_x = 3U;
      tr.n_layers_y = 3U;
      tr.n_spacepoints = 3U;
      tr.quality_flags = kTrackPassTier1Tight;
      qf.MutableColumn<Track>(s_tr).push_back(tr);
    }
    qf.MarkSlotWritten(s_ev);
    qf.MarkSlotWritten(s_cl);
    qf.MarkSlotWritten(s_sp);
    qf.MarkSlotWritten(s_tr);

    engine.Observe(qf);
    const auto rep = engine.BuildReport();
    CHECK(rep.adc_clip_charge_fc == Approx(16384.0 * kAdas1128FcCoeffPerGainCode).epsilon(1e-4));
    CHECK(rep.observed_adc_gain_code_f == 1U);
    CHECK(rep.reg0_gain_mismatch_digis == 3U);
    CHECK(rep.on_track_adc_clip_entries == 72U);
    CHECK(rep.usability_status == muon::qc::UsabilityStatus::kScienceReady);

    const auto j = nlohmann::json::parse(muon::qc::QcReportToJsonString(rep, false));
    CHECK(j.at("observed_adc_gain_code_f").get<std::uint32_t>() == 1U);
    CHECK(j.at("reg0_gain_mismatch_digis").get<std::uint64_t>() == 3U);
    CHECK(j.at("adc_clip_charge_fc").get<double>() ==
          Approx(16384.0 * kAdas1128FcCoeffPerGainCode).epsilon(1e-4));
    CHECK(j.at("usability_status").get<std::string>() == "SCIENCE_READY");
  }
}

TEST_CASE("TD-QUAL-21: Seamless file-or-directory ResolveConditionsDbFilePath across Conditions & CLI",
          "[TD-QUAL-21]") {
  RegisterAll();
  ScratchGuard scratch("td_qual_21");
  const std::string shentie_pkg = std::string(MUON_CORE_CONDITIONS_DIR) + "/shentie";

  // 1. Direct ResolveConditionsDbFilePath unit behavior.
  CHECK(muon::conditions::ResolveConditionsDbFilePath("").empty());

  const fs::path existing_dir = scratch.path / "station_cond_dir";
  fs::create_directories(existing_dir);
  CHECK(muon::conditions::ResolveConditionsDbFilePath(existing_dir.string(), false) ==
        (existing_dir / "conditions.db").string());

  const fs::path trailing_new_dir = scratch.path / "new_overlay_dir";
  CHECK_FALSE(fs::exists(trailing_new_dir));
  CHECK(muon::conditions::ResolveConditionsDbFilePath(trailing_new_dir.string() + "/", false) ==
        (trailing_new_dir / "conditions.db").string());
  CHECK_FALSE(fs::exists(trailing_new_dir));
  CHECK(muon::conditions::ResolveConditionsDbFilePath(trailing_new_dir.string() + "/", true) ==
        (trailing_new_dir / "conditions.db").string());
  CHECK(fs::is_directory(trailing_new_dir));

  const fs::path explicit_ro_file = scratch.path / "nonexistent_parent" / "custom.db";
  CHECK(muon::conditions::ResolveConditionsDbFilePath(explicit_ro_file.string(), false) ==
        explicit_ro_file.string());
  CHECK_FALSE(fs::exists(explicit_ro_file.parent_path()));
  CHECK(muon::conditions::ResolveConditionsDbFilePath(explicit_ro_file.string(), true) ==
        explicit_ro_file.string());
  CHECK(fs::is_directory(explicit_ro_file.parent_path()));

  // SqliteConditionsStoreV3::OpenWriter on a non-existent path must NOT create stray parent dirs.
  {
    const fs::path missing_writer_file = scratch.path / "no_stray_writer_parent" / "missing.db";
    std::unique_ptr<v3::SqliteConditionsStoreV3> wr_bad;
    std::string wr_err;
    CHECK_FALSE(v3::SqliteConditionsStoreV3::OpenWriter(missing_writer_file.string(), wr_bad, wr_err));
    CHECK_FALSE(fs::exists(missing_writer_file.parent_path()));
  }

  // 2. End-to-end CLI + ConditionsProvider directory resolution:
  //    `conditions init --db <existing_dir>`, `publish-pose --db <existing_dir> --out-candidate <ovl_dir/>`,
  //    `ConditionsProvider::Open`, and `conditions inspect --db <existing_dir> --overlay <ovl_dir>`.
  const auto init_res = RunMuonPipe({
      "conditions",
      "init",
      "--db",
      existing_dir.string(),
      "--conditions-package",
      shentie_pkg,
      "--station-id",
      "st-qual-21",
  });
  INFO("conditions init stderr:\n" << init_res.stderr_str);
  REQUIRE(init_res.exit_code == 0);
  REQUIRE(fs::is_regular_file(existing_dir / "conditions.db"));

  const fs::path cand_dir = scratch.path / "cand_dir_21";
  const fs::path pose_toml = scratch.path / "pose_21.cond.toml";
  const auto pose_res = RunMuonPipe({
      "publish-pose",
      "--mount-rotation",
      "2.5,-1.0,0.0",
      "--db",
      existing_dir.string(),
      "--out-candidate",
      cand_dir.string() + "/",
      "-o",
      pose_toml.string(),
  });
  INFO("publish-pose stderr:\n" << pose_res.stderr_str);
  REQUIRE(pose_res.exit_code == 0);
  REQUIRE(fs::is_regular_file(cand_dir / "conditions.db"));

  v3::ConditionsBindingConfig bind{};
  bind.db_path = existing_dir.string();
  bind.candidate_overlay_paths = {cand_dir.string()};
  std::unique_ptr<v3::ConditionsProvider> prov;
  std::string err;
  REQUIRE(v3::ConditionsProvider::Open(bind, prov, err));
  std::shared_ptr<const v3::ConditionsSlice> slice;
  REQUIRE(prov->AcquireSlice(0, slice, err));
  REQUIRE(slice != nullptr);
  bool saw_overlay_pose = false;
  for (const auto& e : slice->receipt.entries) {
    if (e.condition_type == v3::StationExtrinsics::kTypeId &&
        e.authority_status == v3::AuthorityStatus::kCandidateOverlay) {
      saw_overlay_pose = true;
    }
  }
  CHECK(saw_overlay_pose);

  const auto insp_res = RunMuonPipe({
      "conditions",
      "inspect",
      "--db",
      existing_dir.string(),
      "--overlay",
      cand_dir.string(),
  });
  INFO("conditions inspect stderr:\n" << insp_res.stderr_str);
  REQUIRE(insp_res.exit_code == 0);
}

TEST_CASE("TD-QUAL-19: Multi-segment run directory & repeatable -i,--input in muon-pipe calibrate",
          "[TD-QUAL-19]") {
  RegisterAll();
  ScratchGuard scratch("td_qual_19");
  const std::string f1_dat = std::string(MUON_CORE_FIXTURES_DIR) + "/f1_baseline_t0.dat";

  std::string err;
  const std::string full_mcap = (scratch.path / "full_baseline.mcap").string();
  REQUIRE(ConvertDatToMcap(f1_dat, full_mcap, "orig-run", /*frames_per_message=*/2U, err,
                           1781409600000000000ULL));

  // Split full_baseline.mcap raw frame messages into two segment MCAPs inside a run directory.
  const fs::path run_dir = scratch.path / "baseline_run_dir";
  fs::create_directories(run_dir);
  {
    std::ofstream mf(run_dir / "run_manifest.json");
    mf << R"({"run_id": "manifest-calib-run-19"})" << "\n";
  }

  std::vector<std::vector<std::byte>> raw_msgs;
  {
    McapChunkSource csrc(full_mcap);
    REQUIRE(csrc.Open());
    while (true) {
      muon::preprocess::RawStreamChunk ck{};
      const auto st = csrc.Read(ck, 0);
      if (st == muon::preprocess::RawReadStatus::kEndOfStream) break;
      REQUIRE(st == muon::preprocess::RawReadStatus::kOk);
      raw_msgs.push_back(std::move(ck.bytes));
    }
    csrc.Close();
  }
  REQUIRE(raw_msgs.size() >= 2U);

  auto write_segment_mcap = [&](const fs::path& seg_path,
                                std::size_t begin_idx,
                                std::size_t end_idx,
                                std::uint64_t base_ts) {
    mcap::McapWriter writer;
    mcap::McapWriterOptions wopts("muon.raw.v1");
    wopts.compression = mcap::Compression::Zstd;
    REQUIRE(writer.open(seg_path.string(), wopts).ok());

    mcap::Schema raw_schema("muon.raw_fx3_frames", "raw", "");
    writer.addSchema(raw_schema);
    mcap::Channel raw_ch("/daq/raw_frames", "raw", raw_schema.id);
    writer.addChannel(raw_ch);

    std::uint32_t seq = 0U;
    for (std::size_t i = begin_idx; i < end_idx; ++i) {
      mcap::Message msg{};
      msg.channelId = raw_ch.id;
      msg.sequence = seq++;
      msg.logTime = base_ts + static_cast<std::uint64_t>(seq) * 1'000'000ULL;
      msg.publishTime = msg.logTime;
      msg.data = raw_msgs[i].data();
      msg.dataSize = raw_msgs[i].size();
      REQUIRE(writer.write(msg).ok());
    }
    writer.close();
  };

  const fs::path seg0 = run_dir / "seg_0000.mcap";
  const fs::path seg1 = run_dir / "seg_0001.mcap";
  const std::size_t mid = raw_msgs.size() / 2U;
  write_segment_mcap(seg0, 0U, mid, 1781409600000000000ULL);
  write_segment_mcap(seg1, mid, raw_msgs.size(), 1781409660000000000ULL);

  // 1. Single-file reference extraction.
  const fs::path ped_full = scratch.path / "ped_full.cond.ecsv";
  const auto r_full = RunMuonPipe({
      "calibrate",
      "-i",
      full_mcap,
      "--detector",
      "shentie",
      "-o",
      ped_full.string(),
  });
  INFO("calibrate full stderr:\n" << r_full.stderr_str);
  REQUIRE(r_full.exit_code == 0);
  const auto j_full = nlohmann::json::parse(r_full.stdout_str);

  // 2. Run-directory extraction (`-i <run_dir>`).
  const fs::path ped_dir = scratch.path / "ped_dir.cond.ecsv";
  const auto r_dir = RunMuonPipe({
      "calibrate",
      "-i",
      run_dir.string(),
      "--detector",
      "shentie",
      "-o",
      ped_dir.string(),
  });
  INFO("calibrate dir stderr:\n" << r_dir.stderr_str);
  REQUIRE(r_dir.exit_code == 0);
  const auto j_dir = nlohmann::json::parse(r_dir.stdout_str);
  CHECK(j_dir.at("segments_processed").get<std::size_t>() == 2U);
  CHECK(j_dir.at("source_baseline_run_id").get<std::string>() == "manifest-calib-run-19");
  CHECK(j_dir.at("channel_count").get<std::size_t>() ==
        j_full.at("channel_count").get<std::size_t>());
  CHECK(j_dir.at("good_count").get<std::size_t>() ==
        j_full.at("good_count").get<std::size_t>());
  CHECK(j_dir.at("payload_sha256").get<std::string>() ==
        j_full.at("payload_sha256").get<std::string>());

  // 3. Repeatable `-i seg0 -i seg1`.
  const fs::path ped_rep = scratch.path / "ped_rep.cond.ecsv";
  const auto r_rep = RunMuonPipe({
      "calibrate",
      "-i",
      seg0.string(),
      "-i",
      seg1.string(),
      "--detector",
      "shentie",
      "-o",
      ped_rep.string(),
  });
  INFO("calibrate repeatable stderr:\n" << r_rep.stderr_str);
  REQUIRE(r_rep.exit_code == 0);
  const auto j_rep = nlohmann::json::parse(r_rep.stdout_str);
  CHECK(j_rep.at("segments_processed").get<std::size_t>() == 2U);
  CHECK(j_rep.at("payload_sha256").get<std::string>() ==
        j_full.at("payload_sha256").get<std::string>());

  // 4. Empty directory fails with clear error message.
  const fs::path empty_dir = scratch.path / "empty_run_dir";
  fs::create_directories(empty_dir);
  const auto r_empty = RunMuonPipe({
      "calibrate",
      "-i",
      empty_dir.string(),
      "--detector",
      "shentie",
      "-o",
      (scratch.path / "unused.cond.ecsv").string(),
  });
  CHECK(r_empty.exit_code != 0);
  CHECK((r_empty.stdout_str + r_empty.stderr_str).find(".mcap") != std::string::npos);
}

TEST_CASE("TD-QUAL-09: Out-of-the-box --overlay IOV, dataset-seeded valid_from_ns, unused warning & detector_model inference",
          "[TD-QUAL-09]") {
  RegisterAll();
  ScratchGuard scratch("td_qual_09");
  const std::string shentie_pkg = std::string(MUON_CORE_CONDITIONS_DIR) + "/shentie";
  const std::string f1_dat = std::string(MUON_CORE_FIXTURES_DIR) + "/f1_baseline_t0.dat";
  const std::string f2_dat = std::string(MUON_CORE_FIXTURES_DIR) + "/f2_cosmic_t0.dat";
  const std::string t1_toml = std::string(MUON_CORE_TOPOLOGIES_DIR) + "/T1_standard_muon.toml";

  // Copy `shentie` package to an arbitrary non-canonical folder name `tmp_pkg`.
  const fs::path tmp_pkg = scratch.path / "tmp_pkg";
  fs::copy(shentie_pkg, tmp_pkg, fs::copy_options::recursive);

  // Create dated baseline & cosmic MCAPs at t_start = 1775000000000000000 (2026-04-01 UTC).
  std::string err;
  constexpr std::int64_t kDatasetStartNs = 1'775'000'000'000'000'000LL;
  const fs::path dated_base_mcap = scratch.path / "dated_baseline.mcap";
  const fs::path dated_mcap = scratch.path / "dated_cosmic.mcap";
  REQUIRE(ConvertDatToMcap(f1_dat, dated_base_mcap.string(), "qual09-dated-base", 32U, err,
                           static_cast<std::uint64_t>(kDatasetStartNs)));
  REQUIRE(ConvertDatToMcap(f2_dat, dated_mcap.string(), "qual09-dated", 32U, err,
                           static_cast<std::uint64_t>(kDatasetStartNs)));

  // 1. Dated dataset (`calibrate` without --valid-from-utc-ns or --detector):
  //    - detector_model == "shentie" (NOT "tmp_pkg"!)
  //    - [meta] created_utc is real wall-clock year (>= 2026)
  //    - candidate overlay window valid_from_ns == kDatasetStartNs
  const fs::path dated_cand_db = scratch.path / "dated_ped_cand.db";
  const fs::path dated_ped_ecsv = scratch.path / "dated_ped.cond.ecsv";
  const auto r_dated_cal = RunMuonPipe({
      "calibrate",
      "-i",
      dated_base_mcap.string(),
      "--conditions-package",
      tmp_pkg.string(),
      "--out-candidate",
      dated_cand_db.string(),
      "-o",
      dated_ped_ecsv.string(),
  });
  INFO("dated calibrate stderr:\n" << r_dated_cal.stderr_str);
  REQUIRE(r_dated_cal.exit_code == 0);

  v3::ConditionDocument adoc;
  REQUIRE(v3::ParseCondEcsvFile(dated_ped_ecsv.string(), adoc, err));
  CHECK(adoc.meta().detector_model == "shentie");
  CHECK(adoc.meta().created_utc.rfind("202", 0) == 0U);
  {
    std::unique_ptr<v3::SqliteConditionsStoreV3> ro;
    REQUIRE(v3::SqliteConditionsStoreV3::OpenReadOnly(dated_cand_db.string(), ro, err));
    const auto wins = ListStoreWindows(*ro, "reconciled", v3::PlanarPedestal::kTypeId);
    REQUIRE(!wins.empty());
    CHECK(wins[0].raw_valid_from_ns == kDatasetStartNs);
  }

  // 2. Undated `.dat` dataset (`calibrate` without --valid-from-utc-ns or --detector):
  //    - detector_model == "shentie" (NOT "tmp_pkg"!)
  //    - candidate overlay window valid_from_ns == 0
  const fs::path undated_cand_db = scratch.path / "undated_ped_cand.db";
  const fs::path undated_ped_ecsv = scratch.path / "undated_ped.cond.ecsv";
  const auto r_cal = RunMuonPipe({
      "calibrate",
      "-i",
      f1_dat,
      "--conditions-package",
      tmp_pkg.string(),
      "--out-candidate",
      undated_cand_db.string(),
      "-o",
      undated_ped_ecsv.string(),
  });
  INFO("calibrate stderr:\n" << r_cal.stderr_str);
  REQUIRE(r_cal.exit_code == 0);

  v3::ConditionDocument pdoc;
  REQUIRE(v3::ParseCondEcsvFile(undated_ped_ecsv.string(), pdoc, err));
  CHECK(pdoc.meta().detector_model == "shentie");
  CHECK(pdoc.meta().created_utc.rfind("202", 0) == 0U);
  {
    std::unique_ptr<v3::SqliteConditionsStoreV3> ro;
    REQUIRE(v3::SqliteConditionsStoreV3::OpenReadOnly(undated_cand_db.string(), ro, err));
    const auto wins = ListStoreWindows(*ro, "reconciled", v3::PlanarPedestal::kTypeId);
    REQUIRE(!wins.empty());
    CHECK(wins[0].raw_valid_from_ns == 0);
  }

  // 3. Out-of-the-box `--conditions-package <tmp_pkg> --overlay <dated_cand.db>` WITHOUT
  //    `--condition-set` (T1_standard_muon.toml defaults to LIVE_ONLINE!) on `qc` and `run`.
  const auto r_qc = RunMuonPipe({
      "qc",
      "-i",
      dated_mcap.string(),
      "--conditions-package",
      tmp_pkg.string(),
      "--overlay",
      dated_cand_db.string(),
  });
  INFO("qc stderr:\n" << r_qc.stderr_str);
  REQUIRE(r_qc.exit_code == 0);
  CHECK(r_qc.stderr_str.find("WARN:") == std::string::npos);
  const auto qj = nlohmann::json::parse(r_qc.stdout_str);
  bool saw_ped_overlay = false;
  for (const auto& e : qj.at("conditions_receipt").at("entries")) {
    if (e.value("condition_type", "") == v3::PlanarPedestal::kTypeId &&
        e.value("authority_status", "") == "CANDIDATE_OVERLAY") {
      saw_ped_overlay = true;
    }
  }
  CHECK(saw_ped_overlay);

  const fs::path out_jsonl = scratch.path / "run_with_overlay.jsonl";
  const auto r_run = RunMuonPipe({
      "run",
      "--config",
      t1_toml,
      "-i",
      dated_mcap.string(),
      "--conditions-package",
      tmp_pkg.string(),
      "--overlay",
      dated_cand_db.string(),
      "-o",
      out_jsonl.string(),
  });
  INFO("run stderr:\n" << r_run.stderr_str);
  REQUIRE(r_run.exit_code == 0);
  CHECK(r_run.stderr_str.find("WARN:") == std::string::npos);

  // Also verify LoadV3ChannelMapAndLogic path (`calibrate --conditions-package <tmp_pkg> --overlay <undated_cand.db>`).
  const fs::path ped2_ecsv = scratch.path / "ped2.cond.ecsv";
  const auto r_cal2 = RunMuonPipe({
      "calibrate",
      "-i",
      f1_dat,
      "--conditions-package",
      tmp_pkg.string(),
      "--overlay",
      undated_cand_db.string(),
      "-o",
      ped2_ecsv.string(),
  });
  INFO("calibrate with overlay stderr:\n" << r_cal2.stderr_str);
  REQUIRE(r_cal2.exit_code == 0);

  // 4. Explicit unused-overlay warning when overlay's IOV starts in the future vs undated t=0 data.
  const fs::path future_cand_db = scratch.path / "future_ped_cand.db";
  const fs::path future_ped_ecsv = scratch.path / "future_ped.cond.ecsv";
  const auto r_fped = RunMuonPipe({
      "calibrate",
      "-i",
      f1_dat,
      "--conditions-package",
      tmp_pkg.string(),
      "--valid-from-utc-ns",
      "1999999999000000000",
      "--out-candidate",
      future_cand_db.string(),
      "-o",
      future_ped_ecsv.string(),
  });
  REQUIRE(r_fped.exit_code == 0);

  // Direct ConditionsProvider::AcquireSlice(0) records receipt warning.
  {
    v3::ConditionsBindingConfig fbind{};
    fbind.package_dir = tmp_pkg.string();
    fbind.candidate_overlay_paths = {future_cand_db.string()};
    std::unique_ptr<v3::ConditionsProvider> fprov;
    REQUIRE(v3::ConditionsProvider::Open(fbind, fprov, err));
    std::shared_ptr<const v3::ConditionsSlice> fslice;
    REQUIRE(fprov->AcquireSlice(0, fslice, err));
    REQUIRE(fslice != nullptr);
    REQUIRE(!fslice->receipt.warnings.empty());
  }

  // CLI prints explicit WARN: on stderr when `--overlay` matches 0 conditions.
  const fs::path unused_jsonl = scratch.path / "unused_ovl.jsonl";
  const auto r_unused = RunMuonPipe({
      "run",
      "--config",
      t1_toml,
      "-i",
      f2_dat,
      "--conditions-package",
      tmp_pkg.string(),
      "--overlay",
      future_cand_db.string(),
      "-o",
      unused_jsonl.string(),
  });
  REQUIRE(r_unused.exit_code == 0);
  CHECK(r_unused.stderr_str.find("WARN:") != std::string::npos);
  CHECK(r_unused.stderr_str.find("resolved 0 active") != std::string::npos);
}

TEST_CASE("TD-QUAL-16: muon-pipe -i short flag consistency & build-thresholds --convention",
          "[TD-QUAL-16]") {
  RegisterAll();
  ScratchGuard scratch("td_qual_16");
  const std::string f1_dat = std::string(MUON_CORE_FIXTURES_DIR) + "/f1_baseline_t0.dat";
  const std::string f2_dat = std::string(MUON_CORE_FIXTURES_DIR) + "/f2_cosmic_t0.dat";
  const std::string t1_toml = std::string(MUON_CORE_TOPOLOGIES_DIR) + "/T1_standard_muon.toml";

  // 1. `-i` short flag on `convert`, `run`, and `qc`.
  const fs::path conv_mcap = scratch.path / "conv_16.mcap";
  const auto r_conv = RunMuonPipe({
      "convert",
      "-i",
      f2_dat,
      "-o",
      conv_mcap.string(),
  });
  INFO("convert -i stderr:\n" << r_conv.stderr_str);
  REQUIRE(r_conv.exit_code == 0);
  REQUIRE(fs::is_regular_file(conv_mcap));

  const fs::path run_jsonl = scratch.path / "run_16.jsonl";
  const auto r_run = RunMuonPipe({
      "run",
      "--config",
      t1_toml,
      "-i",
      conv_mcap.string(),
      "-o",
      run_jsonl.string(),
  });
  INFO("run -i stderr:\n" << r_run.stderr_str);
  REQUIRE(r_run.exit_code == 0);
  REQUIRE(fs::is_regular_file(run_jsonl));

  const auto r_qc = RunMuonPipe({
      "qc",
      "-i",
      conv_mcap.string(),
  });
  INFO("qc -i stderr:\n" << r_qc.stderr_str);
  REQUIRE(r_qc.exit_code == 0);
  const auto qj = nlohmann::json::parse(r_qc.stdout_str);
  CHECK(qj.at("events").get<std::uint64_t>() > 0U);

  // 2. `--convention` / `--threshold-convention` on `build-thresholds`.
  const fs::path ped_ecsv = scratch.path / "ped_16.cond.ecsv";
  REQUIRE(RunMuonPipe({
              "calibrate",
              "-i",
              f1_dat,
              "--detector",
              "shentie",
              "-o",
              ped_ecsv.string(),
          }).exit_code == 0);

  const fs::path th_lab = scratch.path / "th_lab.cond.ecsv";
  const auto r_lab = RunMuonPipe({
      "build-thresholds",
      "--pedestal",
      ped_ecsv.string(),
      "--convention",
      "lab_absolute",
      "--k-sigma",
      "3.5",
      "--detector",
      "shentie",
      "-o",
      th_lab.string(),
  });
  INFO("build-thresholds lab stderr:\n" << r_lab.stderr_str);
  REQUIRE(r_lab.exit_code == 0);
  const auto j_lab = nlohmann::json::parse(r_lab.stdout_str);
  CHECK(j_lab.at("firmware_convention").get<std::string>() == "lab_absolute");
  CHECK(j_lab.at("policy").get<std::string>() == "lab_3sigma");
  CHECK(j_lab.at("k_sigma").get<double>() == Approx(3.5));

  const fs::path th_fld = scratch.path / "th_fld.cond.ecsv";
  const auto r_fld = RunMuonPipe({
      "build-thresholds",
      "--pedestal",
      ped_ecsv.string(),
      "--threshold-convention",
      "field_relative",
      "--k-sigma",
      "4.5",
      "--detector",
      "shentie",
      "-o",
      th_fld.string(),
  });
  INFO("build-thresholds field stderr:\n" << r_fld.stderr_str);
  REQUIRE(r_fld.exit_code == 0);
  const auto j_fld = nlohmann::json::parse(r_fld.stdout_str);
  CHECK(j_fld.at("firmware_convention").get<std::string>() == "field_relative");
  CHECK(j_fld.at("policy").get<std::string>() == "field_tbm_4sigma");
  CHECK(j_fld.at("k_sigma").get<double>() == Approx(4.5));

  // Conflicting `--policy` + `--convention` -> rc=2.
  const fs::path th_conflict = scratch.path / "th_conflict.cond.ecsv";
  const auto r_conflict = RunMuonPipe({
      "build-thresholds",
      "--pedestal",
      ped_ecsv.string(),
      "--policy",
      "field_tbm_4sigma",
      "--convention",
      "lab_absolute",
      "--detector",
      "shentie",
      "-o",
      th_conflict.string(),
  });
  CHECK(r_conflict.exit_code == 2);
  CHECK_FALSE(fs::exists(th_conflict));

  // Invalid `--convention` -> rc=2.
  const auto r_bad_conv = RunMuonPipe({
      "build-thresholds",
      "--pedestal",
      ped_ecsv.string(),
      "--convention",
      "invalid_convention",
      "--detector",
      "shentie",
      "-o",
      th_conflict.string(),
  });
  CHECK(r_bad_conv.exit_code == 2);
}

TEST_CASE("TD-QUAL-20: Automatic post-tune alignment polish pass closes pull_mean near 0 in one tune step",
          "[TD-QUAL-20]") {
  RegisterAll();
  ScratchGuard scratch("td_qual_20");
  const std::string shentie_pkg = std::string(MUON_CORE_CONDITIONS_DIR) + "/shentie";

  auto prov = OpenPackageProvider(shentie_pkg);
  std::string err;
  std::shared_ptr<const v3::ConditionsSlice> slice;
  REQUIRE(prov->AcquireSlice(0, slice, err));
  REQUIRE(slice != nullptr);
  const auto geom = slice->GetDerived<v3::PlanarEffectiveGeometry>();
  REQUIRE(geom != nullptr);
  REQUIRE(geom->chambers.size() == 3U);

  // Build a fast hits->recon pipeline TOML starting at `strip_cluster` so both
  // `PlanarChamberResponse` (ClusterCentroidFitter) and `PlanarAlignment` (PlanarSpacePointBuilder)
  // are actively exercised on every pass.
  const fs::path hits_toml = scratch.path / "T_hits_recon.toml";
  {
    std::ofstream tf(hits_toml);
    tf << "[pipeline]\n"
       << "name = \"T_hits_recon\"\n"
       << "workers = 0\n"
       << "readout_depot_capacity = 8\n"
       << "event_depot_capacity = 8\n"
       << "max_inflight = 4\n"
       << "metrics = \"off\"\n\n"
       << "[pipeline.tuning]\n"
       << "max_track_rmse_mm = 4.0\n\n"
       << "[conditions.sources.base]\n"
       << "package = \"shentie\"\n\n"
       << "[conditions.defaults]\n"
       << "source = \"base\"\n"
       << "set = \"LIVE_ONLINE\"\n\n"
       << "[[sources]]\n"
       << "id = \"primary\"\n"
       << "kind = \"edm\"\n\n"
       << "[[stages]]\n"
       << "id = \"strip_cluster\"\n"
       << "type = \"StripClusterFinder\"\n"
       << "from = [\"primary\"]\n\n"
       << "[[stages]]\n"
       << "id = \"centroid_fitter\"\n"
       << "type = \"ClusterCentroidFitter\"\n"
       << "from = [\"strip_cluster\"]\n"
       << "params = { weighting = \"linear\" }\n\n"
       << "[[stages]]\n"
       << "id = \"event_builder\"\n"
       << "type = \"TriggerEventBuilder\"\n"
       << "from = [\"centroid_fitter\"]\n"
       << "params = { window_triggers = 64, events_per_frame = 32 }\n\n"
       << "[[stages]]\n"
       << "id = \"spacepoint_builder\"\n"
       << "type = \"PlanarSpacePointBuilder\"\n"
       << "from = [\"event_builder\"]\n\n"
       << "[[stages]]\n"
       << "id = \"track_fitter\"\n"
       << "type = \"RansacWeightedTrackFitter\"\n"
       << "from = [\"spacepoint_builder\"]\n\n"
       << "[[stages]]\n"
       << "id = \"site_transform\"\n"
       << "type = \"SiteFrameTransformer\"\n"
       << "from = [\"track_fitter\"]\n\n"
       << "[[outputs]]\n"
       << "id = \"default\"\n"
       << "kind = \"jsonl\"\n"
       << "from = \"site_transform\"\n";
  }

  // Synthesize 220 cosmic tracks inside shentie's calib_core where Chamber 1 has a physical
  // misalignment (+0.75 mm in X, -0.60 mm in Y) AND realistic 0.22 mm cluster position jitter
  // (requiring both chamber_response sigma scaling AND post-tune alignment polish).
  const fs::path hits_edm = scratch.path / "misaligned_cosmics.edm";
  {
    BatchSchema hschema;
    const SlotId hs =
        hschema.DeclareColumn("hits.strip", StripHit::kTypeName, "synth_hits", &err);
    REQUIRE(hs != kInvalidSlotId);

    EdmBinarySink sink(hits_edm.string());
    REQUIRE(sink.Open(hschema, err));

    std::mt19937_64 rng(20261229ULL);
    const auto& core0 = geom->chambers[0].apertures.calib_core;
    const double margin = 12.0;
    std::uniform_real_distribution<double> ux(core0.min_x_mm + margin, core0.max_x_mm - margin);
    std::uniform_real_distribution<double> uy(core0.min_y_mm + margin, core0.max_y_mm - margin);
    std::uniform_real_distribution<double> uk(-0.12, 0.12);
    std::normal_distribution<double> jitter(0.0, 0.55);

    constexpr double kShift1X = 1.60;
    constexpr double kShift1Y = -1.35;

    BatchFrame bf(hschema);
    bf.set_batch_id(1U);
    bf.set_seq_no(0U);
    bf.set_timestamp_ns(1'775'100'000'000'000'000LL);
    auto& hcol = bf.MutableColumn<StripHit>(hs);

    for (std::uint32_t ev = 1U; ev <= 220U; ++ev) {
      const double x0 = ux(rng);
      const double y0 = uy(rng);
      const double kx = uk(rng);
      const double ky = uk(rng);

      for (std::size_t l = 0U; l < 3U; ++l) {
        const auto& ch = geom->chambers[l];
        const auto* vx = ch.FindView("X");
        const auto* vy = ch.FindView("Y");
        REQUIRE(vx != nullptr);
        REQUIRE(vy != nullptr);

        double mx = x0 + kx * vx->z_mm + jitter(rng);
        double my = y0 + ky * vy->z_mm + jitter(rng);
        if (l == 1U) {
          mx += kShift1X;
          my += kShift1Y;
        }

        auto emit_two_strip_cluster = [&](const v3::PlanarEffectiveView& vw, char axis,
                                          double pos_mm) {
          const double c_cont = (pos_mm - vw.offset_mm) / vw.pitch_mm - 0.5;
          const int s0 = std::clamp(static_cast<int>(std::floor(c_cont)), 1,
                                    static_cast<int>(vw.n_channels) - 3);
          const double frac = std::clamp(c_cont - static_cast<double>(s0), 0.05, 0.95);
          const float q_tot = 56.0f;
          const std::array<std::pair<int, float>, 2> strips{{
              {s0, static_cast<float>((1.0 - frac) * q_tot)},
              {s0 + 1, static_cast<float>(frac * q_tot)},
          }};
          for (const auto& [st_idx, q_fc] : strips) {
            StripHit sh{};
            sh.event_key = ev;
            sh.unwrapped_ticks = static_cast<std::uint64_t>(ev) * 100ULL;
            sh.trigger_id = ev;
            sh.det_id32 = MakeDetId32(static_cast<std::int32_t>(l), axis, st_idx);
            sh.charge_fc = q_fc;
            sh.signal_adc = q_fc * 210.0f;
            sh.sn_ratio = std::max(4.0f, q_fc * 0.5f);
            sh.strip_pos_mm =
                static_cast<float>(vw.StripToLocalCoordMm(static_cast<double>(st_idx)));
            sh.strip = static_cast<std::int16_t>(st_idx);
            sh.layer = static_cast<std::int8_t>(l);
            sh.axis = axis;
            sh.is_seed = (q_fc >= 15.0f);
            hcol.push_back(sh);
          }
        };

        const double ux_local = vx->cos_alpha * mx + vx->sin_alpha * my;
        const double uy_local = vy->cos_alpha * mx + vy->sin_alpha * my;
        emit_two_strip_cluster(*vx, 'X', ux_local);
        emit_two_strip_cluster(*vy, 'Y', uy_local);
      }
    }
    bf.MarkSlotWritten(hs);
    REQUIRE(sink.Consume(bf, err));
    REQUIRE(sink.Close(err));
  }

  // Helper to evaluate QcEngine pull_mean on Chamber 1 with optional candidate overlay.
  auto eval_chamber1_max_abs_pull_mean = [&](const std::string& overlay_db) -> double {
    PipelineConfig pcfg;
    REQUIRE(LoadPipelineConfigFromToml(hits_toml.string(), pcfg, err));
    pcfg.sources[0].path = hits_edm.string();
    pcfg.sources[0].kind = "edm";
    pcfg.conditions.binding.package_dir = shentie_pkg;
    if (!overlay_db.empty()) {
      pcfg.conditions.binding.candidate_overlay_paths = {overlay_db};
    }

    CompileOptions copts{};
    copts.preattached_sources["primary"] = std::make_shared<EdmFileSource>(hits_edm.string());
    std::unique_ptr<CompiledPipeline> pipe;
    REQUIRE(PipelineCompiler::Compile(pcfg, copts, pipe, err));

    muon::qc::QcProfile qprof{};
    qprof.min_events_qc = 50U;
    qprof.min_tracks_qc = 50U;
    qprof.enable_angular_tvd_check = false;

    auto qeng = std::make_shared<muon::qc::QcEngine>();
    auto qsink = std::make_shared<muon::qc::QcCollectorSink>(
        qeng, qprof, pipe->resolved_conditions());
    REQUIRE(pipe->AttachSink("default", qsink, err));
    REQUIRE(pipe->Run(err));

    const auto qrep = qeng->BuildReport();
    double max_abs_mean = 0.0;
    for (const auto& ps : qrep.layer_pulls) {
      if (ps.layer == 1) {
        max_abs_mean = std::max(max_abs_mean, std::fabs(ps.pull_mean_x));
        max_abs_mean = std::max(max_abs_mean, std::fabs(ps.pull_mean_y));
      }
    }
    return max_abs_mean;
  };

  // Before tune: Chamber 1 pull_mean is strongly biased (> 0.8 sigma).
  const double pre_pull_mean = eval_chamber1_max_abs_pull_mean("");
  INFO("pre-tune Chamber 1 max |pull_mean| = " << pre_pull_mean);
  REQUIRE(pre_pull_mean > 0.8);

  // 1. Run `muon-pipe tune --no-align-polish`: tunes chamber_response only (no alignment staged).
  const fs::path nopol_cand_db = scratch.path / "nopol_cand.db";
  const fs::path nopol_resp_toml = scratch.path / "nopol_resp.cond.toml";
  const auto r_nopol = RunMuonPipe({
      "tune",
      "--config",
      hits_toml.string(),
      "-i",
      hits_edm.string(),
      "--conditions-package",
      shentie_pkg,
      "--no-align-polish",
      "--force",
      "--out-candidate",
      nopol_cand_db.string(),
      "-o",
      nopol_resp_toml.string(),
  });
  INFO("tune --no-align-polish stderr:\n" << r_nopol.stderr_str);
  REQUIRE(r_nopol.exit_code == 0);
  v3::ConditionDocument nopol_doc;
  REQUIRE(v3::ParseCondToml(r_nopol.stdout_str, nopol_doc, err));
  CHECK(nopol_doc.condition_type() == v3::PlanarChamberResponse::kTypeId);
  {
    std::unique_ptr<v3::SqliteConditionsStoreV3> ro;
    REQUIRE(v3::SqliteConditionsStoreV3::OpenReadOnly(nopol_cand_db.string(), ro, err));
    CHECK(!ListStoreWindows(*ro, "reconciled", v3::PlanarChamberResponse::kTypeId).empty());
    CHECK(ListStoreWindows(*ro, "reconciled", v3::PlanarAlignment::kTypeId).empty());
  }

  // 2. Run single-step `muon-pipe tune` (default polish_alignment=true):
  //    stages BOTH tuned `planar.chamber_response` AND polished `planar.alignment` into `<cand.db>`
  //    so studentized `pull_mean` closes near 0 in a single step!
  const fs::path tuned_cand_db = scratch.path / "polished_cand.db";
  const fs::path tuned_resp_toml = scratch.path / "polished_resp.cond.toml";
  const fs::path polished_align_toml = scratch.path / "polished_align.cond.toml";
  const auto r_tune = RunMuonPipe({
      "tune",
      "--config",
      hits_toml.string(),
      "-i",
      hits_edm.string(),
      "--conditions-package",
      shentie_pkg,
      "--force",
      "--out-candidate",
      tuned_cand_db.string(),
      "--out-alignment",
      polished_align_toml.string(),
      "-o",
      tuned_resp_toml.string(),
  });
  INFO("tune polished stderr:\n" << r_tune.stderr_str);
  REQUIRE(r_tune.exit_code == 0);
  v3::ConditionDocument tuned_doc;
  REQUIRE(v3::ParseCondToml(r_tune.stdout_str, tuned_doc, err));
  CHECK(tuned_doc.condition_type() == v3::PlanarChamberResponse::kTypeId);
  CHECK(fs::is_regular_file(polished_align_toml));
  v3::ConditionDocument polished_align_doc;
  REQUIRE(v3::ParseCondTomlFile(polished_align_toml.string(), polished_align_doc, err));
  CHECK(polished_align_doc.condition_type() == v3::PlanarAlignment::kTypeId);

  {
    std::unique_ptr<v3::SqliteConditionsStoreV3> ro;
    REQUIRE(v3::SqliteConditionsStoreV3::OpenReadOnly(tuned_cand_db.string(), ro, err));
    CHECK(!ListStoreWindows(*ro, "reconciled", v3::PlanarChamberResponse::kTypeId).empty());
    CHECK(!ListStoreWindows(*ro, "reconciled", v3::PlanarAlignment::kTypeId).empty());
  }

  const double post_pull_mean = eval_chamber1_max_abs_pull_mean(tuned_cand_db.string());
  INFO("post-tune polished Chamber 1 max |pull_mean| = " << post_pull_mean);
  CHECK(post_pull_mean < 0.10);
}

TEST_CASE("TD-QUAL-23: Nominal t=0 gas.operating_state seeding and synthetic package fallback",
          "[TD-QUAL-23]") {
  RegisterAll();
  ScratchGuard scratch("td_qual_23");
  std::string err;

  // 1. Verify InitStore seeds nominal t=0 gas.operating_state with hv_state="on" and
  //    chamber_mesh_hv_v matching each package's ref_mesh_hv_v -> relative_gain == 1.0.
  for (const char* model : {"shentie", "150only", "150fullsys", "nankeda"}) {
    const std::string pkg_dir = std::string(MUON_CORE_CONDITIONS_DIR) + "/" + model;
    const fs::path db_path = scratch.path / (std::string("init_") + model + ".cond.db");
    REQUIRE(v3::ConditionsEditor::InitStore(db_path.string(), pkg_dir, std::string("st-") + model,
                                            "td23_test", err));

    v3::ConditionsBindingConfig cfg{};
    cfg.db_path = db_path.string();
    std::unique_ptr<v3::ConditionsProvider> prov;
    REQUIRE(v3::ConditionsProvider::Open(cfg, prov, err));

    std::shared_ptr<const v3::ConditionsSlice> slice;
    REQUIRE(prov->AcquireSlice(0, slice, err));
    REQUIRE(slice != nullptr);

    const auto gslot = prov->ResolveSlot(v3::GasOperatingState::kTypeId);
    const auto rslot = prov->ResolveSlot(v3::PlanarChamberResponse::kTypeId);
    const auto gas = slice->Get<v3::GasOperatingState>(gslot);
    const auto resp = slice->Get<v3::PlanarChamberResponse>(rslot);
    const auto gain = slice->GetDerived<v3::PlanarGasGainTable>();
    REQUIRE(gas != nullptr);
    REQUIRE(resp != nullptr);
    REQUIRE(gain != nullptr);

    CHECK(gas->hv_state == "on");
    CHECK(gas->effective_flow_in_sccm == Approx(15.0));
    CHECK(gas->effective_flow_out_sccm == Approx(15.0));
    REQUIRE(gas->chamber_mesh_hv_v.size() >= resp->chambers.size());
    REQUIRE(gain->relative_gain_per_chamber.size() == resp->chambers.size());
    for (std::size_t c = 0U; c < resp->chambers.size(); ++c) {
      CHECK(gas->chamber_mesh_hv_v[c] == Approx(resp->chambers[c].ref_mesh_hv_v));
      CHECK(gain->relative_gain_per_chamber[c] == Approx(1.0).margin(1e-6));
    }
  }

  // 2. Standalone --conditions-package (synthetic default gas state) also yields relative_gain == 1.0,
  //    while explicit hv_state="off" or "tripped" still enforces relative_gain == 0.0.
  const std::string shentie_pkg = std::string(MUON_CORE_CONDITIONS_DIR) + "/shentie";
  {
    v3::ConditionsBindingConfig cfg{};
    cfg.package_dir = shentie_pkg;
    cfg.spec.defaults.missing_policy = v3::MissingPolicy::kAllowSyntheticDefaults;
    v3::ConditionsBindingRule gas_rule{};
    gas_rule.condition_type = v3::GasOperatingState::kTypeId;
    cfg.spec.bindings[v3::GasOperatingState::kTypeId] = std::move(gas_rule);
    std::unique_ptr<v3::ConditionsProvider> prov;
    REQUIRE(v3::ConditionsProvider::Open(cfg, prov, err));
    std::shared_ptr<const v3::ConditionsSlice> slice;
    REQUIRE(prov->AcquireSlice(0, slice, err));
    const auto gain = slice->GetDerived<v3::PlanarGasGainTable>();
    REQUIRE(gain != nullptr);
    REQUIRE(gain->relative_gain_per_chamber.size() == 3U);
    for (double g : gain->relative_gain_per_chamber) {
      CHECK(g == Approx(1.0).margin(1e-6));
    }
  }

  for (const char* disabled_hv : {"off", "tripped"}) {
    const fs::path gas_override = scratch.path / (std::string("gas_") + disabled_hv + ".cond.toml");
    {
      v3::GasOperatingState gas_val{};
      gas_val.box_temp_c = 20.0;
      gas_val.box_humidity_rh = 30.0;
      gas_val.ambient_baro_kpa = 101.325;
      gas_val.box_gauge_kpa = 0.0;
      gas_val.gas_mode = "continuous";
      gas_val.effective_flow_in_sccm = 15.0;
      gas_val.effective_flow_out_sccm = 15.0;
      gas_val.gas_protection_state = "normal";
      gas_val.chamber_mesh_hv_v = {880.0, 880.0, 880.0};
      gas_val.chamber_mesh_current_na = {0.0, 0.0, 0.0};
      gas_val.drift_hv_v = 980.0;
      gas_val.hv_state = disabled_hv;
      v3::ConditionMeta meta{};
      meta.author = "td23_test";
      meta.created_utc = "2026-12-30T00:00:00Z";
      meta.detector_model = "shentie";
      meta.pedigree = "COMMISSIONED";
      v3::ConditionDocument gas_doc;
      const auto gcodec =
          v3::ConditionTypeRegistry::Instance().FindCodec(v3::GasOperatingState::kTypeId);
      REQUIRE(gcodec != nullptr);
      REQUIRE(gcodec->Decompile(&gas_val, meta, gas_doc, err));
      std::string toml_str;
      REQUIRE(v3::FormatCondToml(gas_doc, toml_str, err));
      std::ofstream ofs(gas_override);
      ofs << toml_str;
    }
    v3::ConditionsBindingConfig cfg{};
    cfg.package_dir = shentie_pkg;
    cfg.cli_overrides = {"gas.operating_state=" + gas_override.string()};
    std::unique_ptr<v3::ConditionsProvider> prov;
    INFO("err: " << err);
    REQUIRE(v3::ConditionsProvider::Open(cfg, prov, err));
    std::shared_ptr<const v3::ConditionsSlice> slice;
    REQUIRE(prov->AcquireSlice(0, slice, err));
    const auto gain = slice->GetDerived<v3::PlanarGasGainTable>();
    REQUIRE(gain != nullptr);
    for (double g : gain->relative_gain_per_chamber) {
      CHECK(g == Approx(0.0));
    }
  }
}

TEST_CASE("TD-QUAL-24: MCAP ClockCorrelation.v1 and started_utc_ns/started_mono_ns UTC extraction",
          "[TD-QUAL-24]") {
  RegisterAll();
  ScratchGuard scratch("td_qual_24");
  const std::string f1_dat = std::string(MUON_CORE_FIXTURES_DIR) + "/f1_baseline_t0.dat";
  const std::string shentie_pkg = std::string(MUON_CORE_CONDITIONS_DIR) + "/shentie";
  std::string err;

  // Read raw baseline bytes from fixture.
  std::ifstream ifs(f1_dat, std::ios::binary);
  REQUIRE(ifs.is_open());
  const std::string raw_bytes((std::istreambuf_iterator<char>(ifs)),
                              std::istreambuf_iterator<char>());
  REQUIRE(!raw_bytes.empty());

  constexpr std::int64_t kRunUtcNs = 1798527169310807750LL;   // 2026-12-29T...
  constexpr std::int64_t kRunMonoNs = 416260274672080LL;      // monotonic host clock (< 1e18)

  // Write a realistic DAQ MCAP with `muon.run_provenance` (`started_utc_ns`, `started_mono_ns`),
  // `/daq/clock_corr` (`muon.system.ClockCorrelation.v1`), and `/daq/raw_frames` (`logTime = mono_ns`).
  const fs::path daq_mcap = scratch.path / "seg_0000.mcap";
  {
    mcap::McapWriter writer;
    mcap::McapWriterOptions wopts("muon_daq");
    REQUIRE(writer.open(daq_mcap.string(), wopts).ok());

    mcap::Metadata md;
    md.name = "muon.run_provenance";
    md.metadata["run_id"] = "td24-run";
    md.metadata["started_utc_ns"] = std::to_string(kRunUtcNs);
    md.metadata["started_mono_ns"] = std::to_string(kRunMonoNs);
    REQUIRE(writer.write(md).ok());

    mcap::Schema sch_cc("muon.system.ClockCorrelation.v1", "jsonschema", "{}");
    writer.addSchema(sch_cc);
    mcap::Channel ch_cc("/daq/clock_corr", "json", sch_cc.id);
    writer.addChannel(ch_cc);

    mcap::Schema sch_raw("muon.daq.raw_bytes.v1", "octet-stream", "");
    writer.addSchema(sch_raw);
    mcap::Channel ch_raw("/daq/raw_frames", "octet-stream", sch_raw.id);
    writer.addChannel(ch_raw);

    const std::string cc_json = nlohmann::json{
        {"source_ticks", 1000},
        {"tick_period_ns", 8.0},
        {"host_timestamp", {{"utc_ns", kRunUtcNs}, {"mono_ns", kRunMonoNs}}},
    }
                                    .dump();
    mcap::Message msg_cc;
    msg_cc.channelId = ch_cc.id;
    msg_cc.sequence = 1U;
    msg_cc.logTime = static_cast<mcap::Timestamp>(kRunMonoNs);
    msg_cc.publishTime = msg_cc.logTime;
    msg_cc.data = reinterpret_cast<const std::byte*>(cc_json.data());
    msg_cc.dataSize = cc_json.size();
    REQUIRE(writer.write(msg_cc).ok());

    mcap::Message msg_raw;
    msg_raw.channelId = ch_raw.id;
    msg_raw.sequence = 2U;
    msg_raw.logTime = static_cast<mcap::Timestamp>(kRunMonoNs + 50'000'000LL);
    msg_raw.publishTime = msg_raw.logTime;
    msg_raw.data = reinterpret_cast<const std::byte*>(raw_bytes.data());
    msg_raw.dataSize = raw_bytes.size();
    REQUIRE(writer.write(msg_raw).ok());
    writer.close();
  }

  // 1. Verify McapFileSource::InitialTimestampUtcNs() and NextBatch() timestamp_ns().
  McapFileSource msrc(daq_mcap.string(), 64U);
  const auto init_ts = msrc.InitialTimestampUtcNs();
  REQUIRE(init_ts.has_value());
  CHECK(*init_ts >= kRunUtcNs);

  BatchSchema bschema;
  REQUIRE(msrc.DeclareOutputColumns(bschema, "mcap_src", err));
  REQUIRE(msrc.Open(bschema, err));
  BatchFrame bf(bschema);
  std::uint64_t bid = 0U, seq = 0U, evk = 0U;
  bool eof = false;
  REQUIRE(msrc.NextBatch(bf, bid, seq, evk, eof, err));
  REQUIRE_FALSE(eof);
  CHECK(bf.timestamp_ns() >= static_cast<std::uint64_t>(kRunUtcNs));
  msrc.Close();

  // 2. Verify `muon-pipe calibrate` stamps valid_from_ns in 2026 into candidate overlay DB.
  const fs::path db_path = scratch.path / "base_24.cond.db";
  REQUIRE(v3::ConditionsEditor::InitStore(db_path.string(), shentie_pkg, "st-td24", "td24", err));
  const fs::path ped_ecsv = scratch.path / "ped_24.cond.ecsv";
  const fs::path cand_db = scratch.path / "cand_24.cond.db";
  const auto r_cal = RunMuonPipe({
      "calibrate",
      "-i",
      daq_mcap.string(),
      "--db",
      db_path.string(),
      "--detector",
      "shentie",
      "-o",
      ped_ecsv.string(),
      "--out-candidate",
      cand_db.string(),
  });
  INFO("calibrate stderr:\n" << r_cal.stderr_str);
  REQUIRE(r_cal.exit_code == 0);
  std::unique_ptr<v3::SqliteConditionsStoreV3> ro;
  REQUIRE(v3::SqliteConditionsStoreV3::OpenReadOnly(cand_db.string(), ro, err));
  const auto wins = ListStoreWindows(*ro, "reconciled", v3::PlanarPedestal::kTypeId);
  REQUIRE(!wins.empty());
  CHECK(wins.front().raw_valid_from_ns >= kRunUtcNs);
}

TEST_CASE("TD-QUAL-26: base_survey_only strips alignment and AlignmentCalibrator auto-seeds without sigma inflation",
          "[TD-QUAL-26]") {
  RegisterAll();
  ScratchGuard scratch("td_qual_26");
  const std::string shentie_pkg = std::string(MUON_CORE_CONDITIONS_DIR) + "/shentie";
  std::string err;

  // 1. Write a non-zero planar.alignment override (dx=+3.0 mm, dy=-2.0 mm, dphi_z=0.015 rad on chamber 1).
  const fs::path nonzero_aln = scratch.path / "nonzero_aln.cond.toml";
  {
    std::ofstream ofs(nonzero_aln);
    ofs << "format = \"muon.condition.v1\"\n"
        << "condition_type = \"planar.alignment\"\n"
        << "schema_id = \"planar.alignment.v1\"\n\n"
        << "[meta]\n"
        << "author = \"td26_test\"\n"
        << "created_utc = \"2026-12-30T00:00:00Z\"\n"
        << "detector_model = \"shentie\"\n"
        << "pedigree = \"CALIBRATED\"\n\n"
        << "[params]\n\n"
        << "[[params.chambers]]\n"
        << "chamber_id = 0\ndx_mm = 0.0\ndy_mm = 0.0\ndz_mm = 0.0\ndtheta_x_rad = 0.0\ndtheta_y_rad = 0.0\ndphi_z_rad = 0.0\n\n"
        << "[[params.chambers]]\n"
        << "chamber_id = 1\ndx_mm = 3.0\ndy_mm = -2.0\ndz_mm = 0.0\ndtheta_x_rad = 0.0\ndtheta_y_rad = 0.0\ndphi_z_rad = 0.015\n\n"
        << "[[params.chambers]]\n"
        << "chamber_id = 2\ndx_mm = 0.0\ndy_mm = 0.0\ndz_mm = 0.0\ndtheta_x_rad = 0.0\ndtheta_y_rad = 0.0\ndphi_z_rad = 0.0\n";
  }

  auto run_sp_builder = [&](const std::string& align_override, const std::string& mode) -> SpacePoint {
    v3::ConditionsBindingConfig cfg{};
    cfg.package_dir = shentie_pkg;
    if (!align_override.empty()) {
      cfg.cli_overrides = {"planar.alignment=" + align_override};
    }
    std::unique_ptr<v3::ConditionsProvider> prov;
    REQUIRE(v3::ConditionsProvider::Open(cfg, prov, err));
    std::shared_ptr<const v3::ConditionsSlice> slice;
    REQUIRE(prov->AcquireSlice(0, slice, err));
    const auto eff = slice->GetDerived<v3::PlanarEffectiveGeometry>();
    REQUIRE(eff != nullptr);

    BatchSchema schema;
    const SlotId ev_slot = schema.DeclareColumn("events", EventHeader::kTypeName, "src", &err);
    const SlotId cl_slot = schema.DeclareColumn("event.clusters", Cluster1D::kTypeName, "src", &err);
    const SlotId sp_slot = schema.DeclareColumn("spacepoints", SpacePoint::kTypeName, "sp", &err);
    REQUIRE(ev_slot != kInvalidSlotId);
    REQUIRE(cl_slot != kInvalidSlotId);
    REQUIRE(sp_slot != kInvalidSlotId);

    auto stage = StageRegistry::Instance().Create("PlanarSpacePointBuilder");
    REQUIRE(stage != nullptr);
    StageConfig scfg{};
    scfg.id = "sp";
    scfg.type = "PlanarSpacePointBuilder";
    scfg.params.Set("alignment_mode", mode);
    scfg.params.Set("emit_single_axis_with_2d", "false");
    ConditionsBundle rcond{};
    rcond.initial_slice = slice;
    REQUIRE(stage->Configure(scfg, rcond, schema, err));

    BatchFrame bf(schema);
    bf.SetConditionsSliceOpaque(slice);
    auto& evs = bf.MutableColumn<EventHeader>(ev_slot);
    EventHeader eh{};
    eh.event_key = 1U;
    evs.push_back(eh);
    auto& cls = bf.MutableColumn<Cluster1D>(cl_slot);
    cls.begin_event();
    Cluster1D cx{};
    cx.layer = 1;
    cx.axis = 'X';
    cx.pos_local_mm = 40.0f;
    cx.pos_sigma_mm = 0.25f;
    cx.total_charge_fc = 50.0f;
    cx.strip_count = 2U;
    Cluster1D cy{};
    cy.layer = 1;
    cy.axis = 'Y';
    cy.pos_local_mm = -25.0f;
    cy.pos_sigma_mm = 0.25f;
    cy.total_charge_fc = 50.0f;
    cy.strip_count = 2U;
    cls.push_back(cx);
    cls.push_back(cy);
    cls.end_event();
    bf.MarkSlotWritten(ev_slot);
    bf.MarkSlotWritten(cl_slot);

    StageExecContext sctx{};
    REQUIRE(stage->Process(bf, sctx, err));
    const auto& sps = bf.ConstColumn<SpacePoint>(sp_slot);
    REQUIRE(sps.size() == 1U);
    return sps[0];
  };

  // base_survey_only must yield identical SpacePoint coordinates regardless of active alignment!
  const SpacePoint sp_zero_base = run_sp_builder("", "base_survey_only");
  const SpacePoint sp_aln_base = run_sp_builder(nonzero_aln.string(), "base_survey_only");
  CHECK(sp_aln_base.x_mm == Approx(sp_zero_base.x_mm).margin(1e-5));
  CHECK(sp_aln_base.y_mm == Approx(sp_zero_base.y_mm).margin(1e-5));

  // full_3d MUST apply the active alignment!
  const SpacePoint sp_aln_full = run_sp_builder(nonzero_aln.string(), "full_3d");
  CHECK(std::fabs(sp_aln_full.x_mm - sp_zero_base.x_mm) > 2.0);
  CHECK(std::fabs(sp_aln_full.y_mm - sp_zero_base.y_mm) > 1.0);
}

TEST_CASE("TD-QUAL-27: Acyclic Align(*)->Response(*) closure, order-independent patch, and CSV --hot-mask",
          "[TD-QUAL-27]") {
  RegisterAll();
  ScratchGuard scratch("td_qual_27");
  const std::string shentie_pkg = std::string(MUON_CORE_CONDITIONS_DIR) + "/shentie";
  const std::string f1_dat = std::string(MUON_CORE_FIXTURES_DIR) + "/f1_baseline_t0.dat";
  std::string err;

  // 1. Verify PlanarChamberResponseCodec declares epoch_dependencies = {planar.geometry, planar.alignment}.
  const auto resp_codec =
      v3::ConditionTypeRegistry::Instance().FindCodec(v3::PlanarChamberResponse::kTypeId);
  REQUIRE(resp_codec != nullptr);
  const auto& deps = resp_codec->Traits().epoch_dependencies;
  CHECK(std::find(deps.begin(), deps.end(), v3::PlanarGeometry::kTypeId) != deps.end());
  CHECK(std::find(deps.begin(), deps.end(), v3::PlanarAlignment::kTypeId) != deps.end());

  // 2. Build a synthetic misaligned cosmic dataset + base DB, run RunChamberResponseTuning with
  //    polish_alignment=true, and verify acyclic Align(*) -> Response(*) certificates & atomic patch.
  const fs::path base_db = scratch.path / "base_27.cond.db";
  REQUIRE(v3::ConditionsEditor::InitStore(base_db.string(), shentie_pkg, "st-td27", "td27", err));

  auto prov = OpenPackageProvider(shentie_pkg);
  std::shared_ptr<const v3::ConditionsSlice> slice;
  REQUIRE(prov->AcquireSlice(0, slice, err));
  const auto geom = slice->GetDerived<v3::PlanarEffectiveGeometry>();
  REQUIRE(geom != nullptr);

  const fs::path hits_toml = scratch.path / "T_hits_27.toml";
  {
    std::ofstream tf(hits_toml);
    tf << "[pipeline]\nname = \"T_hits_27\"\nworkers = 0\nreadout_depot_capacity = 8\n"
       << "event_depot_capacity = 8\nmax_inflight = 4\nmetrics = \"off\"\n\n"
       << "[pipeline.tuning]\nmax_track_rmse_mm = 4.0\n\n"
       << "[conditions.sources.base]\npackage = \"shentie\"\n\n"
       << "[conditions.defaults]\nsource = \"base\"\nset = \"LIVE_ONLINE\"\n\n"
       << "[[sources]]\nid = \"primary\"\nkind = \"edm\"\n\n"
       << "[[stages]]\nid = \"strip_cluster\"\ntype = \"StripClusterFinder\"\nfrom = [\"primary\"]\n\n"
       << "[[stages]]\nid = \"centroid_fitter\"\ntype = \"ClusterCentroidFitter\"\nfrom = [\"strip_cluster\"]\n"
       << "params = { weighting = \"linear\" }\n\n"
       << "[[stages]]\nid = \"event_builder\"\ntype = \"TriggerEventBuilder\"\nfrom = [\"centroid_fitter\"]\n"
       << "params = { window_triggers = 64, events_per_frame = 32 }\n\n"
       << "[[stages]]\nid = \"spacepoint_builder\"\ntype = \"PlanarSpacePointBuilder\"\nfrom = [\"event_builder\"]\n\n"
       << "[[stages]]\nid = \"track_fitter\"\ntype = \"RansacWeightedTrackFitter\"\nfrom = [\"spacepoint_builder\"]\n\n"
       << "[[outputs]]\nid = \"default\"\nkind = \"jsonl\"\nfrom = \"track_fitter\"\n";
  }

  const fs::path hits_edm = scratch.path / "cosmics_27.edm";
  {
    BatchSchema hschema;
    const SlotId hs = hschema.DeclareColumn("hits.strip", StripHit::kTypeName, "synth", &err);
    REQUIRE(hs != kInvalidSlotId);
    EdmBinarySink sink(hits_edm.string());
    REQUIRE(sink.Open(hschema, err));
    std::mt19937_64 rng(20261230ULL);
    const auto& core0 = geom->chambers[0].apertures.calib_core;
    std::uniform_real_distribution<double> ux(core0.min_x_mm + 12.0, core0.max_x_mm - 12.0);
    std::uniform_real_distribution<double> uy(core0.min_y_mm + 12.0, core0.max_y_mm - 12.0);
    std::uniform_real_distribution<double> uk(-0.10, 0.10);
    std::normal_distribution<double> jitter(0.0, 0.35);

    BatchFrame bf(hschema);
    bf.set_batch_id(1U);
    bf.set_seq_no(0U);
    bf.set_timestamp_ns(1'775'200'000'000'000'000LL);
    auto& hcol = bf.MutableColumn<StripHit>(hs);
    for (std::uint32_t ev = 1U; ev <= 160U; ++ev) {
      const double x0 = ux(rng), y0 = uy(rng), kx = uk(rng), ky = uk(rng);
      for (std::size_t l = 0U; l < 3U; ++l) {
        const auto& ch = geom->chambers[l];
        const auto* vx = ch.FindView("X");
        const auto* vy = ch.FindView("Y");
        double mx = x0 + kx * vx->z_mm + jitter(rng) + (l == 1U ? 1.1 : 0.0);
        double my = y0 + ky * vy->z_mm + jitter(rng) + (l == 1U ? -0.9 : 0.0);
        auto emit_cl = [&](const v3::PlanarEffectiveView& vw, char axis, double pos_mm) {
          const double cc = (pos_mm - vw.offset_mm) / vw.pitch_mm - 0.5;
          const int s0 = std::clamp(static_cast<int>(std::floor(cc)), 1,
                                    static_cast<int>(vw.n_channels) - 3);
          const double fr = std::clamp(cc - static_cast<double>(s0), 0.1, 0.9);
          for (int k = 0; k < 2; ++k) {
            StripHit sh{};
            sh.event_key = ev;
            sh.unwrapped_ticks = static_cast<std::uint64_t>(ev) * 100ULL;
            sh.trigger_id = ev;
            sh.det_id32 = MakeDetId32(static_cast<std::int32_t>(l), axis, s0 + k);
            sh.charge_fc = static_cast<float>((k == 0 ? (1.0 - fr) : fr) * 52.0);
            sh.signal_adc = sh.charge_fc * 210.0f;
            sh.sn_ratio = 18.0f;
            sh.strip_pos_mm = static_cast<float>(vw.StripToLocalCoordMm(static_cast<double>(s0 + k)));
            sh.strip = static_cast<std::int16_t>(s0 + k);
            sh.layer = static_cast<std::int8_t>(l);
            sh.axis = axis;
            sh.is_seed = true;
            hcol.push_back(sh);
          }
        };
        emit_cl(*vx, 'X', vx->cos_alpha * mx + vx->sin_alpha * my);
        emit_cl(*vy, 'Y', vy->cos_alpha * mx + vy->sin_alpha * my);
      }
    }
    bf.MarkSlotWritten(hs);
    REQUIRE(sink.Consume(bf, err));
    REQUIRE(sink.Close(err));
  }

  const fs::path cand_db = scratch.path / "cand_27.cond.db";
  const fs::path resp_toml = scratch.path / "resp_27.cond.toml";
  const fs::path aln_toml = scratch.path / "aln_27.cond.toml";
  muon::calibration::ChamberResponseTuningOptions topts{};
  topts.input_files = {hits_edm.string()};
  topts.config_path = hits_toml.string();
  topts.conditions_db_path = base_db.string();
  topts.detector_model = "shentie";
  topts.out_candidate_file_or_dir = resp_toml.string();
  topts.out_alignment_file = aln_toml.string();
  topts.out_candidate_overlay_db = cand_db.string();
  topts.polish_alignment = true;
  topts.force_candidate = true;
  topts.min_tracks_for_qualification = 50U;
  topts.source_factory = [&](const SourceSpec&, std::string&) {
    return std::make_shared<EdmFileSource>(hits_edm.string());
  };

  const auto trep = muon::calibration::RunChamberResponseTuning(topts);
  INFO("tune error: " << trep.error);
  REQUIRE(trep.ok);
  REQUIRE(trep.candidate_written);
  REQUIRE(trep.alignment_polished);
  REQUIRE(trep.alignment_blob_sha256.size() == 64U);
  REQUIRE(trep.blob_sha256.size() == 64U);

  // Acyclic DAG check: Response(*) points to Align(*).sha256, and Align(*) does NOT point to Response(*).
  v3::ConditionDocument resp_doc, aln_doc;
  REQUIRE(v3::ParseCondTomlFile(resp_toml.string(), resp_doc, err));
  REQUIRE(v3::ParseCondTomlFile(aln_toml.string(), aln_doc, err));
  REQUIRE(resp_doc.calibration().has_value());
  REQUIRE(aln_doc.calibration().has_value());
  const auto& resp_up = resp_doc.calibration()->inputs.upstream_conditions;
  const auto& aln_up = aln_doc.calibration()->inputs.upstream_conditions;
  REQUIRE(resp_up.count(v3::PlanarAlignment::kTypeId) == 1U);
  CHECK(resp_up.at(v3::PlanarAlignment::kTypeId) == trep.alignment_blob_sha256);
  CHECK((aln_up.count(v3::PlanarChamberResponse::kTypeId) == 0U ||
         aln_up.at(v3::PlanarChamberResponse::kTypeId) != trep.blob_sha256));

  // Verify binomial sigma_eff > 0 when Tag-and-Probe tags were observed.
  bool any_sigma_eff_pos = false;
  for (const auto& ch : trep.response.chambers) {
    for (const auto& vw : ch.views) {
      if (vw.sigma_eff > 0.0) any_sigma_eff_pos = true;
    }
  }
  CHECK(any_sigma_eff_pos);

  // Verify order-independent atomic multi-edit PlanPatch (response BEFORE alignment AND alignment BEFORE response).
  std::unique_ptr<v3::SqliteConditionsStoreV3> ro_base;
  REQUIRE(v3::SqliteConditionsStoreV3::OpenReadOnly(base_db.string(), ro_base, err));
  for (bool resp_first : {true, false}) {
    v3::ConditionsPatchSpec patch{};
    patch.station_id = "st-td27";
    patch.author = "td27";
    patch.reason = "acyclic_closure_promotion";
    v3::PatchEditOp ed_aln{};
    ed_aln.op = "put_window";
    ed_aln.condition_type = v3::PlanarAlignment::kTypeId;
    ed_aln.timeline = v3::kTimelineReconciled;
    ed_aln.valid_from_utc = "2026-12-30T00:00:00Z";
    ed_aln.valid_to_utc = "inf";
    ed_aln.payload_path = aln_toml.string();
    v3::PatchEditOp ed_resp{};
    ed_resp.op = "put_window";
    ed_resp.condition_type = v3::PlanarChamberResponse::kTypeId;
    ed_resp.timeline = v3::kTimelineReconciled;
    ed_resp.valid_from_utc = "2026-12-30T00:00:00Z";
    ed_resp.valid_to_utc = "inf";
    ed_resp.payload_path = resp_toml.string();
    if (resp_first) {
      patch.edits = {ed_resp, ed_aln};
    } else {
      patch.edits = {ed_aln, ed_resp};
    }
    v3::PatchPlanReport plan_rep{};
    REQUIRE(v3::ConditionsEditor::PlanPatch(*ro_base, patch, scratch.path.string(), plan_rep, err));
    INFO("PlanPatch errors (resp_first=" << resp_first << "): " << err);
    CHECK(plan_rep.valid);
  }

  // 3. Verify `build-thresholds --hot-mask <csv>` accepts 8-column qc CSV and header-only 0-row CSV.
  const fs::path ped_ecsv = scratch.path / "ped_27.cond.ecsv";
  REQUIRE(RunMuonPipe({
              "calibrate",
              "-i",
              f1_dat,
              "--detector",
              "shentie",
              "-o",
              ped_ecsv.string(),
          }).exit_code == 0);

  const fs::path hot_csv = scratch.path / "hot_mask_8col.csv";
  {
    std::ofstream ofs(hot_csv);
    ofs << "# emitted by muon-pipe qc --emit-hot-mask\n"
        << "layer,axis,strip,occupancy,count,adm,chip,ch\n"
        << "0,X,12,0.42,420,0,0,12\n"
        << "0,X,12,0.42,420,0,0,12\n"  // duplicate should be deduplicated
        << "1,Y,34,0.31,310,1,2,34\n";
  }
  const fs::path th_csv_out = scratch.path / "th_hot_csv.cond.ecsv";
  const auto r_hot = RunMuonPipe({
      "build-thresholds",
      "--pedestal",
      ped_ecsv.string(),
      "--detector",
      "shentie",
      "--hot-mask",
      hot_csv.string(),
      "-o",
      th_csv_out.string(),
  });
  INFO("build-thresholds --hot-mask csv stderr:\n" << r_hot.stderr_str);
  REQUIRE(r_hot.exit_code == 0);
  v3::ConditionDocument th_doc;
  REQUIRE(v3::ParseCondEcsvFile(th_csv_out.string(), th_doc, err));
  REQUIRE(th_doc.calibration().has_value());
  const auto sp_j = nlohmann::json::parse(th_doc.calibration()->method.solver_params_json);
  CHECK(sp_j.at("hot_strip_overlay_count").get<std::uint32_t>() == 2U);

  const fs::path empty_hot_csv = scratch.path / "hot_mask_empty.csv";
  {
    std::ofstream ofs(empty_hot_csv);
    ofs << "layer,axis,strip,occupancy,count,adm,chip,ch\n";
  }
  const fs::path th_empty_out = scratch.path / "th_hot_empty.cond.ecsv";
  const auto r_empty = RunMuonPipe({
      "build-thresholds",
      "--pedestal",
      ped_ecsv.string(),
      "--detector",
      "shentie",
      "--hot-mask",
      empty_hot_csv.string(),
      "-o",
      th_empty_out.string(),
  });
  INFO("build-thresholds --hot-mask empty csv stderr:\n" << r_empty.stderr_str);
  REQUIRE(r_empty.exit_code == 0);
  v3::ConditionDocument th_empty_doc;
  REQUIRE(v3::ParseCondEcsvFile(th_empty_out.string(), th_empty_doc, err));
  REQUIRE(th_empty_doc.calibration().has_value());
  const auto sp_empty_j = nlohmann::json::parse(th_empty_doc.calibration()->method.solver_params_json);
  CHECK(sp_empty_j.at("hot_strip_overlay_count").get<std::uint32_t>() == 0U);
}
