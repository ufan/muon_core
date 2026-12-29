#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include <muon/wire/fx3/common.hh>

#include "muon/calibration/calibration_stages.hh"
#include "muon/calibration/threshold_builder.hh"
#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/provider.hh"
#include "muon/conditions/v3/registry.hh"
#include "muon/edm/batch_frame.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/column_schema.hh"
#include "muon/edm/ids.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/edm/readout_edm.hh"
#include "muon/edm/sha256.hh"
#include "muon/io/data_sinks.hh"
#include "muon/io/data_sources.hh"
#include "muon/monitoring/monitoring_stages.hh"
#include "muon/pipeline/node_metrics.hh"
#include "muon/pipeline/pipeline_compiler.hh"
#include "muon/pipeline/stage_registry.hh"
#include "muon/preprocess/fx3_board_frame_decoder.hh"
#include "muon/preprocess/preprocess_stages.hh"
#include "muon/preprocess/raw_chunk_source.hh"
#include "muon/recon/cosmic_track_aligner.hh"
#include "muon/recon/recon_stages.hh"
#include "muon/recon/track_fit_math.hh"

namespace {

namespace fs = std::filesystem;
namespace v3 = muon::conditions::v3;
using namespace muon::edm;
using namespace muon::pipeline;

void RegisterAllBuiltins() {
  RegisterBuiltinEdmColumns();
  v3::RegisterBuiltinConditionTypes();
  muon::preprocess::RegisterPreprocessStages();
  muon::recon::RegisterReconStages();
  muon::calibration::RegisterCalibrationStages();
  muon::monitoring::RegisterMonitoringStages();
}

std::string ShentiePackageDir() {
  return (fs::path(MUON_CORE_TOPOLOGIES_DIR).parent_path() / "conditions" / "shentie").string();
}

std::shared_ptr<const v3::ConditionsSlice> LoadShentieV3Slice(
    const std::map<std::string, std::string>& overrides = {}) {
  v3::RegisterBuiltinConditionTypes();
  v3::ConditionsBindingConfig bind{};
  bind.package_dir = ShentiePackageDir();
  bind.spec.overrides = overrides;
  std::unique_ptr<v3::ConditionsProvider> prov;
  std::string err;
  REQUIRE(v3::ConditionsProvider::Open(bind, prov, err));
  std::shared_ptr<const v3::ConditionsSlice> slice;
  REQUIRE(prov->AcquireSlice(0, slice, err));
  REQUIRE(slice != nullptr);
  return slice;
}

double ComputeExpectedTownsendFactor(double box_temp_c,
                                     double box_gauge_kpa,
                                     double ambient_baro_kpa,
                                     double mesh_v,
                                     double ref_temp_c = 20.0,
                                     double ref_p_kpa = 101.325,
                                     double ref_v = 880.0) noexcept {
  const double t_k = std::max(1.0, box_temp_c + 273.15);
  const double t_ref_k = std::max(1.0, ref_temp_c + 273.15);
  const double p_kpa = std::max(1e-3, ambient_baro_kpa + box_gauge_kpa);
  const double rho_ratio = (p_kpa / std::max(1e-3, ref_p_kpa)) * (t_ref_k / t_k);
  const double ln_g = 0.022 * (mesh_v - ref_v) - 6.5 * (rho_ratio - 1.0);
  return std::exp(std::clamp(ln_g, -6.0, 6.0));
}

std::string MakeScratchDir(const char* tag) {
  const auto p = fs::temp_directory_path() /
                 ("muon_phase3_" + std::string(tag) + "_" +
                  std::to_string(static_cast<long>(::getpid())));
  fs::create_directories(p);
  return p.string();
}

bool DeclareStagePortsInSchema(const IStage& stage,
                               std::string_view owner,
                               BatchSchema& schema,
                               std::string& err) {
  const auto desc = stage.Describe();
  for (const auto& p : desc.ports) {
    if (p.is_output && schema.FindSlot(p.default_tag) == kInvalidSlotId) {
      if (schema.DeclareColumn(p.default_tag, p.type_name, owner, &err) == kInvalidSlotId) {
        return false;
      }
    }
  }
  return true;
}

void AppendBe16(std::vector<std::byte>& out, std::uint16_t v) {
  out.push_back(static_cast<std::byte>((v >> 8U) & 0xFFU));
  out.push_back(static_cast<std::byte>(v & 0xFFU));
}

void AppendBe32(std::vector<std::byte>& out, std::uint32_t v) {
  out.push_back(static_cast<std::byte>((v >> 24U) & 0xFFU));
  out.push_back(static_cast<std::byte>((v >> 16U) & 0xFFU));
  out.push_back(static_cast<std::byte>((v >> 8U) & 0xFFU));
  out.push_back(static_cast<std::byte>(v & 0xFFU));
}

void WriteBe32(std::byte* dst, std::uint32_t v) noexcept {
  dst[0] = static_cast<std::byte>((v >> 24U) & 0xFFU);
  dst[1] = static_cast<std::byte>((v >> 16U) & 0xFFU);
  dst[2] = static_cast<std::byte>((v >> 8U) & 0xFFU);
  dst[3] = static_cast<std::byte>(v & 0xFFU);
}

std::vector<std::byte> BuildSyntheticUsbFrame(
    std::uint8_t adm_index,
    std::uint8_t trigger_mode,
    std::uint16_t frame_index,
    std::uint32_t trigger_id,
    std::uint32_t dcm_sync_id,
    std::uint32_t adm_sync_id,
    std::uint32_t dev_ts,
    const std::vector<std::pair<std::uint8_t, std::uint32_t>>& chip0_hits,
    bool corrupt_crc = false) {
  std::vector<std::byte> chip_payload;
  const auto word_count = static_cast<std::uint8_t>(4U + chip0_hits.size());
  chip_payload.push_back(std::byte{0xFA});
  chip_payload.push_back(std::byte{0x00});
  chip_payload.push_back(std::byte{0x01});
  chip_payload.push_back(static_cast<std::byte>(word_count));
  AppendBe32(chip_payload, 0x000A6123U);
  for (const auto& h : chip0_hits) {
    const std::uint32_t word =
        (static_cast<std::uint32_t>(h.first) << 24U) | (h.second & 0x00FFFFFFU);
    AppendBe32(chip_payload, word);
  }
  AppendBe32(chip_payload, 0x8103C111U);
  AppendBe32(chip_payload, 0x8280010FU);
  AppendBe32(chip_payload, 0x83AC0837U);

  const auto adm_byte_len = static_cast<std::uint32_t>(chip_payload.size());
  const auto adm_len_words = static_cast<std::uint16_t>((adm_byte_len / 4U) + 5U);

  std::vector<std::byte> frame;
  frame.reserve(28U + chip_payload.size() + 16U);
  frame.push_back(std::byte{0xFF});
  frame.push_back(std::byte{0xAB});
  frame.push_back(std::byte{0x53});
  frame.push_back(static_cast<std::byte>(trigger_mode));
  AppendBe16(frame, frame_index);
  frame.push_back(std::byte{0xD4});
  frame.push_back(static_cast<std::byte>(adm_index));
  AppendBe32(frame, dcm_sync_id);
  AppendBe16(frame, 0xAC0FU);
  AppendBe16(frame, adm_len_words);
  AppendBe32(frame, trigger_id);
  AppendBe32(frame, adm_sync_id);
  AppendBe32(frame, adm_byte_len);
  frame.insert(frame.end(), chip_payload.begin(), chip_payload.end());
  AppendBe32(frame, 0xFFFEAAAAU);
  AppendBe32(frame, dev_ts);
  AppendBe32(frame, 0xFFCC0000U);
  AppendBe32(frame, 0x00000000U);

  std::uint32_t crc = ComputeCrc32Mpeg2(frame.data(), frame.size() - 4U);
  if (corrupt_crc) {
    crc ^= 0xDEADBEEFU;
  }
  WriteBe32(frame.data() + frame.size() - 4U, crc);
  return frame;
}

class CollectOutputSink final : public IDataSink {
 public:
  std::mutex mu;
  std::vector<EventHeader> events;
  std::vector<Track> tracks;
  std::vector<FusedEvent> fused;

  std::string_view Name() const noexcept override { return "CollectOutputSink"; }
  bool Open(const BatchSchema& s, std::string&) override {
    ev_slot_ = s.FindSlot("events");
    tr_slot_ = s.FindSlot("tracks.world");
    if (tr_slot_ == kInvalidSlotId) {
      tr_slot_ = s.FindSlot("tracks");
    }
    fused_slot_ = s.FindSlot("events.fused");
    return true;
  }
  bool Consume(const BatchFrame& f, std::string&) override {
    std::lock_guard<std::mutex> lock(mu);
    if (ev_slot_ != kInvalidSlotId && f.SlotWritten(ev_slot_)) {
      const auto& col = f.ConstColumn<EventHeader>(ev_slot_);
      events.insert(events.end(), col.rows().begin(), col.rows().end());
    }
    if (tr_slot_ != kInvalidSlotId && f.SlotWritten(tr_slot_)) {
      const auto& col = f.ConstColumn<Track>(tr_slot_);
      tracks.insert(tracks.end(), col.rows().begin(), col.rows().end());
    }
    if (fused_slot_ != kInvalidSlotId && f.SlotWritten(fused_slot_)) {
      const auto& col = f.ConstColumn<FusedEvent>(fused_slot_);
      fused.insert(fused.end(), col.rows().begin(), col.rows().end());
    }
    return true;
  }
  bool Close(std::string&) override { return true; }

 private:
  SlotId ev_slot_{kInvalidSlotId};
  SlotId tr_slot_{kInvalidSlotId};
  SlotId fused_slot_{kInvalidSlotId};
};

}  // namespace

TEST_CASE("Phase 1-3 Guideline #1: Unified Boost.Histogram NodeMetrics precision & NaN immunity",
          "[phase3][histogram]") {
  NodeMetrics metrics("stage_a", "TestStage", MetricsMode::kPhysicsHist);

  // Concurrent multi-thread latency + physics histogram filling with NaN / Inf values mixed in.
  std::vector<std::thread> workers;
  for (int tid = 0; tid < 4; ++tid) {
    workers.emplace_back([&, tid]() {
      for (int i = 0; i < 250; ++i) {
        // Constant 100 us = 100,000 ns calls.
        metrics.RecordCall(4U, 2U, 100000ULL, true);
        metrics.ObservePhysics("charge_fc", static_cast<double>((tid * 10 + i) % 100), 0.0, 100.0,
                               50U);
      }
      // Inject non-finite values: must be safely ignored with zero crash or entry count corruption.
      metrics.ObservePhysics("charge_fc", std::numeric_limits<double>::quiet_NaN(), 0.0, 100.0, 50U);
      metrics.ObservePhysics("charge_fc", std::numeric_limits<double>::infinity(), 0.0, 100.0, 50U);
      metrics.ObservePhysics("charge_fc", -std::numeric_limits<double>::infinity(), 0.0, 100.0,
                             50U);
      metrics.ObservePhysics("charge_fc", -5.0, 0.0, 100.0, 50U);   // underflow
      metrics.ObservePhysics("charge_fc", 150.0, 0.0, 100.0, 50U);  // overflow
    });
  }
  for (auto& t : workers) t.join();

  const auto snap = metrics.Snapshot();
  REQUIRE(snap.frames_in == 1000U);
  // 2560-bin Log2Transform Boost.Histogram resolves 100.0 us within 0.55% (< 1.1 us).
  REQUIRE(snap.p50_exec_us == Catch::Approx(100.0).epsilon(0.015));
  REQUIRE(snap.p95_exec_us == Catch::Approx(100.0).epsilon(0.015));
  REQUIRE(snap.p99_exec_us == Catch::Approx(100.0).epsilon(0.015));

  std::uint64_t coarse_sum = 0U;
  for (const auto c : snap.latency_log2_ns_bins) coarse_sum += c;
  REQUIRE(coarse_sum == 1000U);

  REQUIRE(snap.physics_hists.size() == 1U);
  const auto& h = snap.physics_hists[0];
  REQUIRE(h.name == "charge_fc");
  REQUIRE(h.entries == 1008U);  // 1000 in-range + 4 underflow + 4 overflow; NaN/Inf excluded!
  REQUIRE(h.underflow == 4U);
  REQUIRE(h.overflow == 4U);

  // Batch histogram API parity (float + double) with NaN/Inf filtering and under/overflow.
  NodeMetrics batch_metrics("stage_b", "TestStage", MetricsMode::kPhysicsHist);
  const float fvals[] = {-2.0f, 10.0f, 20.0f, std::numeric_limits<float>::quiet_NaN(), 120.0f};
  const double dvals[] = {30.0, std::numeric_limits<double>::infinity(), -1.0, 40.0};
  batch_metrics.ObservePhysicsBatch("charge_fc", fvals, 5U, 0.0, 100.0, 50U);
  batch_metrics.ObservePhysicsBatch("charge_fc", dvals, 4U, 0.0, 100.0, 50U);
  const auto bsnap = batch_metrics.Snapshot();
  REQUIRE(bsnap.physics_hists.size() == 1U);
  REQUIRE(bsnap.physics_hists[0].entries == 7U);
  REQUIRE(bsnap.physics_hists[0].underflow == 2U);
  REQUIRE(bsnap.physics_hists[0].overflow == 1U);
}

TEST_CASE("Phase 1-3 Guideline #5 & HIGH-01/06/12: GasGainNormalizer Townsend division & v3 slice cache",
          "[phase3][gain][conditions]") {
  RegisterAllBuiltins();
  const std::string scratch = MakeScratchDir("gain_iov");
  std::string err;

  const std::string gas_json = R"({
    "box_temp_c": 40.0,
    "box_humidity_rh": 30.0,
    "ambient_baro_kpa": 101.325,
    "box_gauge_kpa": 0.0,
    "gas_mode": "continuous",
    "effective_flow_in_sccm": 20.0,
    "effective_flow_out_sccm": 20.0,
    "gas_protection_state": "normal",
    "chamber_mesh_hv_v": [880.0, 885.0, 880.0],
    "chamber_mesh_current_na": [10.0, 10.0, 10.0],
    "drift_hv_v": 200.0,
    "hv_state": "on"
  })";
  v3::ConditionsBindingConfig bind{};
  bind.package_dir = ShentiePackageDir();
  bind.spec.overrides["gas.operating_state"] = gas_json;
  std::unique_ptr<v3::ConditionsProvider> provider;
  REQUIRE(v3::ConditionsProvider::Open(bind, provider, err));

  std::shared_ptr<const v3::ConditionsSlice> slice;
  for (int i = 0; i < 20; ++i) {
    REQUIRE(provider->AcquireSlice(1700000005000000000LL + i * 1000000LL, slice, err));
    REQUIRE(slice != nullptr);
  }
  REQUIRE(provider->cache_misses() == 1U);
  REQUIRE(provider->cache_hits() == 19U);

  const auto gain_tbl = slice->GetDerived<v3::PlanarGasGainTable>();
  REQUIRE(gain_tbl != nullptr);
  REQUIRE(gain_tbl->box_temp_c == Catch::Approx(40.0));

  const auto ch_map = slice->Get<v3::PlanarChannelMap>(
      v3::ConditionTypeRegistry::Instance().SlotForType(v3::PlanarChannelMap::kTypeId));
  REQUIRE(ch_map != nullptr);
  const double adc_fc =
      (!ch_map->adc_fc_per_lsb.empty() && ch_map->adc_fc_per_lsb[0] > 0.0)
          ? ch_map->adc_fc_per_lsb[0]
          : 0.00475914;

  BatchSchema schema;
  REQUIRE(schema.DeclareColumn("digis.cm", CalibDigi::kTypeName, "src", &err) != kInvalidSlotId);
  auto stage = StageRegistry::Instance().Create("GasGainNormalizer");
  REQUIRE(stage != nullptr);
  REQUIRE(DeclareStagePortsInSchema(*stage, "gain", schema, err));

  ConditionsBundle cond;
  cond.initial_slice = slice;

  // Fail-fast on non-existent explicit gain_csv (HIGH-12).
  {
    StageConfig bad_cfg;
    bad_cfg.id = "gain";
    bad_cfg.type = "GasGainNormalizer";
    bad_cfg.params.Set("gain_csv", scratch + "/does_not_exist.csv");
    std::string bad_err;
    REQUIRE_FALSE(stage->Configure(bad_cfg, cond, schema, bad_err));
  }

  StageConfig ok_cfg;
  ok_cfg.id = "gain";
  ok_cfg.type = "GasGainNormalizer";
  REQUIRE(stage->Configure(ok_cfg, cond, schema, err));

  const double expected_f0 = gain_tbl->GainScaleForChamber(0);
  const double expected_f1 = gain_tbl->GainScaleForChamber(1);
  REQUIRE(expected_f0 > 1.05);
  REQUIRE(expected_f1 > expected_f0);
  REQUIRE(expected_f0 ==
          Catch::Approx(ComputeExpectedTownsendFactor(40.0, 0.0, 101.325, 880.0)).epsilon(1e-3));

  BatchFrame frame(schema);
  frame.set_timestamp_ns(1700000010000000000ULL);
  frame.SetConditionsSliceOpaque(slice);
  auto& in = frame.MutableColumn<CalibDigi>(schema.FindSlot("digis.cm"));

  // Pick one mapped channel on layer 0 and one mapped channel on layer 1 from v3 PlanarChannelMap.
  CalibDigi d0{};
  CalibDigi d1{};
  bool found_l0 = false;
  bool found_l1 = false;
  for (const auto& m : ch_map->entries) {
    if (!m.connected) continue;
    if (m.chamber == 0 && !found_l0) {
      d0.adm = m.adm;
      d0.chip = m.chip;
      d0.ch = m.ch;
      d0.elec_id32 = MakeFx3ElecId(m.adm, m.chip, m.ch);
      d0.signal_adc = 1000.0f;
      d0.sn_ratio = 10.0f;
      d0.pedestal_sigma = 100.0f;
      found_l0 = true;
    } else if (m.chamber == 1 && !found_l1) {
      d1.adm = m.adm;
      d1.chip = m.chip;
      d1.ch = m.ch;
      d1.elec_id32 = MakeFx3ElecId(m.adm, m.chip, m.ch);
      d1.signal_adc = 1000.0f;
      d1.sn_ratio = 10.0f;
      d1.pedestal_sigma = 100.0f;
      found_l1 = true;
    }
    if (found_l0 && found_l1) break;
  }
  REQUIRE(found_l0);
  REQUIRE(found_l1);
  in.push_back(d0);
  in.push_back(d1);
  frame.CommitSlotWritten(schema.FindSlot("digis.cm"));

  NodeMetrics nm("gain", "GasGainNormalizer", MetricsMode::kBasic);
  StageExecContext ctx;
  ctx.metrics = &nm;
  REQUIRE(stage->Process(frame, ctx, err));

  const auto& out = frame.ConstColumn<CalibDigi>(schema.FindSlot("digis.gain"));
  REQUIRE(out.size() == 2U);
  const double expected_fc_l0 = (1000.0 / expected_f0) * adc_fc;
  const double expected_fc_l1 = (1000.0 / expected_f1) * adc_fc;
  // Division stabilizes warm-gas avalanche boost: normalized gain_scale < 1.0 and charge_fc matches!
  REQUIRE(out[0].gain_scale == Catch::Approx(1.0 / expected_f0).epsilon(1e-4));
  REQUIRE(out[1].gain_scale == Catch::Approx(1.0 / expected_f1).epsilon(1e-4));
  REQUIRE(out[0].charge_fc == Catch::Approx(expected_fc_l0).epsilon(1e-4));
  REQUIRE(out[1].charge_fc == Catch::Approx(expected_fc_l1).epsilon(1e-4));
  // Raw signal_adc & S/N remain unscaled so ZeroSuppressor electronic noise threshold stays exact!
  REQUIRE(out[0].signal_adc == Catch::Approx(1000.0f));
  REQUIRE(out[0].sn_ratio == Catch::Approx(10.0f));

  fs::remove_all(scratch);
}

TEST_CASE("Phase 1-3 Guideline #4 & HIGH-02/03: Coupled 3D track fit vs 2D offset-only plugin",
          "[phase3][tracking][plugins]") {
  RegisterAllBuiltins();
  std::string err;

  // 1. Rotated middle layer (dphi = +3 deg = 0.0523599 rad) + 5-of-6 single-axis 1D measurement
  // near detector edge y = +160 mm: coupled 4x4 3D track fit recovers exact line with <0.02 mm
  // residual and populates full 4x4 covariance including off-diagonal cov_x0_y0!
  const double z_vals[3] = {424.0, 212.0, 0.0};
  const double true_x0 = -35.0;
  const double true_kx = 0.12;
  const double true_y0 = 160.0;
  const double true_ky = -0.08;
  const double phi1 = 3.0 * muon::recon::kPi / 180.0;
  const double c1 = std::cos(phi1);
  const double s1 = std::sin(phi1);

  std::array<SpacePoint, 3> sps{};
  // Layer 0: full 2D point (unrotated)
  sps[0].layer = 0;
  sps[0].x_mm = true_x0 + true_kx * z_vals[0];
  sps[0].y_mm = true_y0 + true_ky * z_vals[0];
  sps[0].z_mm = z_vals[0];
  sps[0].cov_xx = 0.16f;
  sps[0].cov_yy = 0.16f;
  sps[0].cov_xy = 0.0f;
  sps[0].cov_zz = 0.25f;

  // Layer 1: rotated 2D space point with non-zero cov_xy from asymmetric X/Y cluster sigmas
  sps[1].layer = 1;
  sps[1].x_mm = true_x0 + true_kx * z_vals[1];
  sps[1].y_mm = true_y0 + true_ky * z_vals[1];
  sps[1].z_mm = z_vals[1];
  const double vx = 0.09;  // 0.3 mm
  const double vy = 0.81;  // 0.9 mm
  sps[1].cov_xx = static_cast<float>(c1 * c1 * vx + s1 * s1 * vy);
  sps[1].cov_yy = static_cast<float>(s1 * s1 * vx + c1 * c1 * vy);
  sps[1].cov_xy = static_cast<float>(s1 * c1 * (vx - vy));
  sps[1].cov_zz = 0.25f;

  // Layer 2: 5-of-6 single-axis X-only measurement (y missing -> dummy y=0, exact 1D projection!)
  sps[2].layer = 2;
  sps[2].x_mm = true_x0 + true_kx * z_vals[2];
  sps[2].y_mm = 0.0;  // far from true y = 160 mm! Old 1e6 dummy variance pulled y by ~0.04 mm.
  sps[2].z_mm = z_vals[2];
  sps[2].meas_angle_rad = 0.0f;
  sps[2].meas_sigma_mm = 0.4f;
  sps[2].cov_xx = 0.16f;
  sps[2].cov_yy = 1.0e6f;
  sps[2].cov_zz = 0.25f;
  sps[2].quality_flags =
      static_cast<std::uint16_t>(kSpacePointSingleAxisX | kSpacePoint1DProjected);

  std::vector<const SpacePoint*> ptrs = {&sps[0], &sps[1], &sps[2]};
  muon::recon::TrackFitOptions opts;
  opts.allow_single_missing_plane = true;

  Track tr3d{};
  REQUIRE(muon::recon::FitCoupled3dTrackFromPoints(ptrs, opts, tr3d));
  REQUIRE(tr3d.x0_mm == Catch::Approx(true_x0).margin(1e-4));
  REQUIRE(tr3d.kx == Catch::Approx(true_kx).margin(1e-6));
  REQUIRE(tr3d.y0_mm == Catch::Approx(true_y0).margin(1e-4));
  REQUIRE(tr3d.ky == Catch::Approx(true_ky).margin(1e-6));
  REQUIRE(tr3d.cov_x0_x0 > 0.0);
  REQUIRE(tr3d.cov_kx_kx > 0.0);
  REQUIRE(tr3d.cov_y0_y0 > 0.0);
  REQUIRE(tr3d.cov_ky_ky > 0.0);
  REQUIRE(std::fabs(tr3d.cov_x0_y0) > 1e-6f);  // Rotated cov_xy induces real X-Y correlation!

  // 2. Dynamically load libmuon_track_fit_2d_plugin.so and execute T7_planar_2d_offset_only.toml!
  REQUIRE(StageRegistry::Instance().LoadPlugin(MUON_TRACK_FIT_2D_PLUGIN_PATH, err));
  REQUIRE(StageRegistry::Instance().HasStage("Decoupled2dLinearTrackFitter"));
  REQUIRE(StageRegistry::Instance().HasStage("Decoupled2dRansacTrackFitter"));

  const std::string t7_toml =
      std::string(MUON_CORE_TOPOLOGIES_DIR) + "/T7_planar_2d_offset_only.toml";
  const std::string f2_dat = std::string(MUON_CORE_FIXTURES_DIR) + "/f2_cosmic_t0.dat";
  PipelineConfig cfg;
  REQUIRE(LoadPipelineConfigFromToml(t7_toml, cfg, err));
  cfg.plugins = {MUON_TRACK_FIT_2D_PLUGIN_PATH};

  std::unique_ptr<CompiledPipeline> pipe;
  REQUIRE(PipelineCompiler::Compile(cfg, {}, pipe, err));
  REQUIRE(pipe->AttachSource("primary", std::make_shared<muon::io::RawDatFileSource>(f2_dat, 32U),
                             err));
  auto sink = std::make_shared<CollectOutputSink>();
  REQUIRE(pipe->AttachSink("default", sink, err));
  REQUIRE(pipe->Run(err));
  REQUIRE(!sink->tracks.empty());
  for (const auto& t : sink->tracks) {
    // Decoupled 2D fit keeps off-diagonal X-Y covariances identically zero while filling diagonal.
    REQUIRE(t.cov_x0_x0 > 0.0);
    REQUIRE(t.cov_y0_y0 > 0.0);
    REQUIRE(t.cov_x0_y0 == 0.0f);
  }
}

TEST_CASE("Phase 1-3 HIGH-04/07/08: 4-pi SiteFrameTransformer, burst FrameDepot, sliding window join",
          "[phase3][world][pipeline]") {
  RegisterAllBuiltins();
  std::string err;

  // 1. HIGH-04: Horizontal (90 deg pitch) and downward (120 deg pitch) 4-pi world transformation.
  {
    Track horiz{};
    horiz.x0_mm = 10.0;
    horiz.y0_mm = -20.0;
    horiz.kx = 0.0;
    horiz.ky = 0.0;
    horiz.dir_x = 0.0f;
    horiz.dir_y = 0.0f;
    horiz.dir_z = 1.0f;
    horiz.cov_x0_x0 = 0.25;
    horiz.cov_kx_kx = 1e-4;
    horiz.cov_y0_y0 = 0.25;
    horiz.cov_ky_ky = 1e-4;
    // Rotate +90 deg around X axis: local +Z maps to world -Y (horizontal pointing!).
    muon::recon::TransformTrackToWorldFrame({90.0, 0.0, 0.0}, {100.0, 200.0, 300.0}, horiz);
    REQUIRE(horiz.frame_id == kTrackFrameWorld);
    REQUIRE(std::isfinite(horiz.x0_mm));
    REQUIRE(std::isfinite(horiz.kx));
    REQUIRE(horiz.theta_deg == Catch::Approx(90.0).margin(1e-4));
    REQUIRE(horiz.dir_z == Catch::Approx(0.0f).margin(1e-5f));
    REQUIRE(horiz.dir_y == Catch::Approx(-1.0f).margin(1e-5f));

    Track down{};
    down.dir_x = 0.0f;
    down.dir_y = 0.0f;
    down.dir_z = 1.0f;
    muon::recon::TransformTrackToWorldFrame({120.0, 0.0, 0.0}, {0.0, 0.0, 0.0}, down);
    REQUIRE(down.dir_z < 0.0f);
    REQUIRE(down.theta_deg == Catch::Approx(120.0).margin(1e-4));
  }

  // 2. HIGH-07: TriggerEventBuilder burst emitting > event_depot_capacity frames at workers=1
  // without deadlocking thanks to FrameDepot::AcquireOrGrow()!
  {
    const std::string f2_dat = std::string(MUON_CORE_FIXTURES_DIR) + "/f2_cosmic_t0.dat";
    const std::string t1_toml = std::string(MUON_CORE_TOPOLOGIES_DIR) + "/T1_standard_muon.toml";
    PipelineConfig cfg;
    REQUIRE(LoadPipelineConfigFromToml(t1_toml, cfg, err));
    cfg.workers = 1U;
    cfg.readout_depot_capacity = 2U;
    cfg.event_depot_capacity = 2U;  // Tiny depot capacity!
    cfg.max_inflight = 2U;
    for (auto& st : cfg.stages) {
      if (st.id == "event_builder") {
        // 110 triggers in single batch with events_per_frame = 4 -> 28 frames emitted in 1 call!
        st.params.Set("events_per_frame", "4");
      }
    }
    std::unique_ptr<CompiledPipeline> pipe;
    REQUIRE(PipelineCompiler::Compile(cfg, {}, pipe, err));
    REQUIRE(pipe->AttachSource("primary",
                               std::make_shared<muon::io::RawDatFileSource>(f2_dat, 400U), err));
    auto sink = std::make_shared<CollectOutputSink>();
    REQUIRE(pipe->AttachSink("default", sink, err));
    REQUIRE(pipe->Run(err));
    REQUIRE(sink->events.size() == 110U);
    REQUIRE(pipe->DepotStats().readout_active == 0U);
    REQUIRE(pipe->DepotStats().event_active == 0U);
  }

  // 3. HIGH-08: TimestampWindowJoinHandle sliding-window join between 20 Hz primary track stream
  // and 1 Hz auxiliary pose stream preserves 100% of all 20 primary track batches!
  {
    class TimedTrackSource final : public IDataSource {
     public:
      std::string_view Name() const noexcept override { return "TimedTrackSource"; }
      bool DeclareOutputColumns(BatchSchema& s, std::string_view owner,
                                std::string& e) const override {
        return s.DeclareColumn("tracks.world", Track::kTypeName, owner, &e) != kInvalidSlotId;
      }
      bool Open(const BatchSchema& s, std::string&) override {
        slot_ = s.FindSlot("tracks.world");
        idx_ = 0U;
        return slot_ != kInvalidSlotId;
      }
      bool NextBatch(BatchFrame& f, std::uint64_t& bid, std::uint64_t& seq, std::uint64_t& ekey,
                     bool& eof, std::string&) override {
        if (idx_ >= 20U) {
          eof = true;
          return true;
        }
        // 20 Hz primary stream: every 50 ms starting at 1.000 s.
        const std::uint64_t ts_ns = 1000000000ULL + idx_ * 50000000ULL;
        bid = idx_;
        seq = idx_;
        ekey = ts_ns;
        f.set_timestamp_ns(ts_ns);
        auto& col = f.MutableColumn<Track>(slot_);
        col.clear_keep_capacity();
        Track t{};
        t.event_key = idx_;
        t.t0_ns = ts_ns;
        t.dir_z = 1.0f;
        col.push_back(t);
        f.CommitSlotWritten(slot_);
        ++idx_;
        return true;
      }
      void Close() noexcept override {}
      std::uint64_t TotalBatchesRead() const noexcept override { return idx_; }

     private:
      SlotId slot_{kInvalidSlotId};
      std::size_t idx_{0U};
    };

    class SlowPoseSource final : public IDataSource {
     public:
      std::string_view Name() const noexcept override { return "SlowPoseSource"; }
      bool DeclareOutputColumns(BatchSchema& s, std::string_view owner,
                                std::string& e) const override {
        return s.DeclareColumn("aux.samples", AuxSensorSample::kTypeName, owner, &e) !=
               kInvalidSlotId;
      }
      bool Open(const BatchSchema& s, std::string&) override {
        slot_ = s.FindSlot("aux.samples");
        idx_ = 0U;
        return slot_ != kInvalidSlotId;
      }
      bool NextBatch(BatchFrame& f, std::uint64_t& bid, std::uint64_t& seq, std::uint64_t& ekey,
                     bool& eof, std::string&) override {
        if (idx_ >= 2U) {
          eof = true;
          return true;
        }
        // 1 Hz slow pose stream: samples at 1.000 s and 2.000 s.
        const std::uint64_t ts_ns = 1000000000ULL + idx_ * 1000000000ULL;
        bid = 1000U + idx_;
        seq = idx_;
        ekey = ts_ns;
        f.set_timestamp_ns(ts_ns);
        auto& col = f.MutableColumn<AuxSensorSample>(slot_);
        col.clear_keep_capacity();
        AuxSensorSample s{};
        s.timestamp_ns = ts_ns;
        s.pos_x_mm = 50.0;   // +50 mm X offset
        s.roll_deg = 10.0;   // +10 deg roll
        col.push_back(s);
        f.CommitSlotWritten(slot_);
        ++idx_;
        return true;
      }
      void Close() noexcept override {}
      std::uint64_t TotalBatchesRead() const noexcept override { return idx_; }

     private:
      SlotId slot_{kInvalidSlotId};
      std::size_t idx_{0U};
    };

    const std::string join_toml = R"(
[pipeline]
name = "test_sliding_window_join"
workers = 2

[[sources]]
id = "fast_tracks"
kind = "edm"

[[sources]]
id = "slow_pose"
kind = "edm"

[[stages]]
id = "sync"
type = "MultiSourceSynchronizer"
from = ["fast_tracks", "slow_pose"]
params = { join_mode = "timestamp_ns", window_ns = 600000000 }

[[outputs]]
id = "default"
kind = "jsonl"
from = "sync"
columns = ["events.fused"]
)";

    PipelineConfig cfg;
    REQUIRE(LoadPipelineConfigFromTomlString(join_toml, ".", cfg, err));
    CompileOptions copts;
    copts.preattached_sources["fast_tracks"] = std::make_shared<TimedTrackSource>();
    copts.preattached_sources["slow_pose"] = std::make_shared<SlowPoseSource>();

    std::unique_ptr<CompiledPipeline> pipe;
    REQUIRE(PipelineCompiler::Compile(cfg, copts, pipe, err));
    auto sink = std::make_shared<CollectOutputSink>();
    REQUIRE(pipe->AttachSink("default", sink, err));
    REQUIRE(pipe->Run(err));
    // All 20 primary track frames survive and receive 6-DOF pose translation + rotation!
    REQUIRE(sink->fused.size() == 20U);
    for (const auto& fe : sink->fused) {
      REQUIRE(fe.world_x0_mm == Catch::Approx(50.0).margin(1e-3));
      REQUIRE(std::fabs(fe.dir_y) > 0.15);  // 10 deg roll rotated dir_z into dir_y!
    }
  }
}

TEST_CASE("Phase 1-3 Guideline #6 & HIGH-05/10/11: sync_id warning, CRC unwrapper, ThresholdBuilder",
          "[phase3][fx3][calibration]") {
  RegisterAllBuiltins();
  std::string err;

  // 1. Guideline #6: dcm_sync_id != adm_sync_id is a diagnostic warning only (trigger_id is ground
  // truth), so Adas1128Decoder preserves all hits and increments `sync_mismatch_warnings`.
  // 2. HIGH-10: A CRC-corrupted frame with garbage device_timestamp_ticks = 0xFFFFFF00 must NOT
  // advance the 125 MHz wrap counter for subsequent valid frames!
  {
    const auto f_ok1 = BuildSyntheticUsbFrame(0, 0x0B, 1, 100U, 50U, 50U, 1000U, {{10, 12000U}});
    const auto f_bad_crc = BuildSyntheticUsbFrame(0, 0x0B, 2, 101U, 51U, 51U, 0xFFFFFF00U,
                                                  {{10, 12000U}}, /*corrupt_crc=*/true);
    const auto f_unsync_syncid =
        BuildSyntheticUsbFrame(0, 0x0B, 3, 102U, /*dcm_sync_id=*/999U, /*adm_sync_id=*/52U, 2000U,
                               {{10, 12000U}});

    muon::preprocess::Fx3BoardFrameDecoder bdec;
    muon::preprocess::Fx3DecodeContext dctx;
    dctx.run_id = "test";
    muon::preprocess::DecodedBoardFrame out1, out_bad, out2;
    dctx.host_receive_mono_ns = 10000ULL;
    REQUIRE(bdec.DecodeFrame(ByteSpan{f_ok1.data(), f_ok1.size()}, dctx, out1));
    dctx.host_receive_mono_ns = 18000ULL;
    REQUIRE_FALSE(bdec.DecodeFrame(ByteSpan{f_bad_crc.data(), f_bad_crc.size()}, dctx, out_bad));
    dctx.host_receive_mono_ns = 26000ULL;
    // Sync mismatch sets diagnostic kErrSyncMismatch flag (returns false from strict DecodeFrame),
    // while preserving CRC validity, trigger_id=102, all hits, and clean unwrapped ticks == 2000!
    (void)bdec.DecodeFrame(ByteSpan{f_unsync_syncid.data(), f_unsync_syncid.size()}, dctx, out2);
    REQUIRE(out2.crc_ok);
    REQUIRE(out2.trigger_id == 102U);
    REQUIRE(out2.validation_flags == muon::preprocess::kErrSyncMismatch);
    REQUIRE(out2.unwrapped_device_ticks == 2000ULL);
    REQUIRE(out2.chips.size() == 1U);
    REQUIRE(out2.chips[0].hits.size() == 1U);

    // Run through Fx3PacketFramer -> Adas1128Decoder pipeline stages as well.
    BatchSchema schema;
    REQUIRE(schema.DeclareColumn("raw.bytes", RawBytesSlice::kTypeName, "src", &err) !=
            kInvalidSlotId);
    auto framer = StageRegistry::Instance().Create("Fx3PacketFramer");
    auto decoder = StageRegistry::Instance().Create("Adas1128Decoder");
    REQUIRE(DeclareStagePortsInSchema(*framer, "framer", schema, err));
    REQUIRE(DeclareStagePortsInSchema(*decoder, "decoder", schema, err));
    ConditionsBundle cond;
    StageConfig sc_f{.id = "framer", .type = "Fx3PacketFramer"};
    StageConfig sc_d{.id = "decoder", .type = "Adas1128Decoder"};
    REQUIRE(framer->Configure(sc_f, cond, schema, err));
    REQUIRE(decoder->Configure(sc_d, cond, schema, err));

    BatchFrame bf(schema);
    std::vector<std::byte> stream;
    stream.insert(stream.end(), f_ok1.begin(), f_ok1.end());
    stream.insert(stream.end(), f_bad_crc.begin(), f_bad_crc.end());
    stream.insert(stream.end(), f_unsync_syncid.begin(), f_unsync_syncid.end());
    auto& chunks = bf.MutableColumn<RawBytesSlice>(schema.FindSlot("raw.bytes"));
    const auto [boff, blen] = chunks.append_bytes(stream.data(), stream.size());
    RawBytesSlice slice{};
    slice.byte_offset = boff;
    slice.byte_length = blen;
    slice.flags = muon::preprocess::kRawChunkFlagRunStart;
    slice.host_mono_ns = 10000ULL;
    chunks.push_back(slice);
    bf.CommitSlotWritten(schema.FindSlot("raw.bytes"));

    NodeMetrics nm_f("framer", "Fx3PacketFramer", MetricsMode::kBasic);
    NodeMetrics nm_d("decoder", "Adas1128Decoder", MetricsMode::kBasic);
    StageExecContext ectx_f{};
    ectx_f.metrics = &nm_f;
    StageExecContext ectx_d{};
    ectx_d.metrics = &nm_d;
    REQUIRE(framer->Process(bf, ectx_f, err));
    bf.CommitSlotWritten(schema.FindSlot("fx3.frames"));
    REQUIRE(decoder->Process(bf, ectx_d, err));

    const auto& frefs = bf.ConstColumn<Fx3FrameRef>(schema.FindSlot("fx3.frames"));
    REQUIRE(frefs.size() == 3U);
    REQUIRE(frefs[2].crc_ok);
    REQUIRE(frefs[2].unwrapped_ticks == 2000ULL);  // Unpolluted by bad-CRC frame!

    const auto& digis = bf.ConstColumn<RawDigi>(schema.FindSlot("digis.raw"));
    REQUIRE(digis.size() == 2U);  // Both f_ok1 and f_unsync_syncid preserved!
    REQUIRE(digis[1].trigger_id == 102U);

    const auto dsnap = nm_d.Snapshot();
    bool found_sync_warn = false;
    for (const auto& g : dsnap.custom_gauges) {
      if (g.name == "sync_mismatch_warnings" && g.value >= 1.0) {
        found_sync_warn = true;
      }
    }
    REQUIRE(found_sync_warn);
  }

  // 3. HIGH-05: PedestalSubtractor + ZeroSuppressor mask dead / sigma<=0 channels from v3::PlanarPedestal.
  {
    auto slice = std::make_shared<v3::ConditionsSlice>();
    auto ped = std::make_shared<v3::PlanarPedestal>();
    ped->polarity = "negative";
    ped->entries = {
        {0, 0, 0, 16384.0, 0.0, "dead"},
        {0, 0, 1, 16384.0, 50.0, "ok"},
    };
    const auto ped_slot =
        v3::ConditionTypeRegistry::Instance().SlotForType(v3::PlanarPedestal::kTypeId);
    slice->SetSlotPayload(ped_slot, ped);

    BatchSchema pschema;
    REQUIRE(pschema.DeclareColumn("digis.raw", RawDigi::kTypeName) != kInvalidSlotId);
    REQUIRE(pschema.DeclareColumn("digis.ped", CalibDigi::kTypeName) != kInvalidSlotId);
    REQUIRE(pschema.DeclareColumn("digis.zs", CalibDigi::kTypeName) != kInvalidSlotId);

    auto ped_stage = StageRegistry::Instance().Create("PedestalSubtractor");
    auto zs_stage = StageRegistry::Instance().Create("ZeroSuppressor");
    REQUIRE(ped_stage != nullptr);
    REQUIRE(zs_stage != nullptr);

    ConditionsBundle pcond{};
    pcond.tuning.signal_polarity = SignalPolarity::kNegative;
    pcond.tuning.seed_sn = 3.0;
    pcond.tuning.neighbor_sn = 2.0;
    pcond.tuning.min_signal_adc = 20.0;
    pcond.initial_slice = slice;

    StageConfig ped_cfg{.id = "ped", .type = "PedestalSubtractor"};
    StageConfig zs_cfg{.id = "zs", .type = "ZeroSuppressor"};
    zs_cfg.port_tags["digis_in"] = "digis.ped";
    REQUIRE(ped_stage->Configure(ped_cfg, pcond, pschema, err));
    REQUIRE(zs_stage->Configure(zs_cfg, pcond, pschema, err));

    BatchFrame pbf(pschema);
    pbf.SetConditionsSliceOpaque(slice);
    auto& raw_col = pbf.MutableColumn<RawDigi>(pschema.FindSlot("digis.raw"));
    RawDigi r0{};
    r0.event_key = 1U;
    r0.adm = 0;
    r0.chip = 0;
    r0.ch = 0;
    r0.elec_id = MakeFx3ElecId(0, 0, 0);
    r0.adc_signed = 10000;
    raw_col.push_back(r0);

    RawDigi r1{};
    r1.event_key = 1U;
    r1.adm = 0;
    r1.chip = 0;
    r1.ch = 1;
    r1.elec_id = MakeFx3ElecId(0, 0, 1);
    r1.adc_signed = 15000;
    raw_col.push_back(r1);
    pbf.CommitSlotWritten(pschema.FindSlot("digis.raw"));

    StageExecContext pctx{};
    REQUIRE(ped_stage->Process(pbf, pctx, err));
    const auto& pdigis = pbf.ConstColumn<CalibDigi>(pschema.FindSlot("digis.ped"));
    REQUIRE(pdigis.size() == 2U);
    REQUIRE((pdigis[0].flags & kCalibFlagMasked) != 0U);
    REQUIRE(zs_stage->Process(pbf, pctx, err));
    const auto& zs_digis = pbf.ConstColumn<CalibDigi>(pschema.FindSlot("digis.zs"));
    REQUIRE(zs_digis.size() == 1U);
    REQUIRE(zs_digis[0].ch == 1U);
  }

  // 4. HIGH-11: ThresholdBuilder kLegacyTwoSided below-0x4000 free-run guard & kNegativeGoingExact.
  {
    muon::calibration::ThresholdFormulaConfig cfg;
    cfg.firmware_convention = muon::conditions::FirmwareConvention::kFieldRelative;
    cfg.field_relative_mode = muon::calibration::FieldRelativeMode::kLegacyTwoSided;
    cfg.k_sigma = 3.0;
    cfg.min_delta_adc = 128U;
    cfg.max_delta_adc = 8192U;

    // Channel with baseline mean = 15800 (< 0x4000 = 16384) and sigma = 50:
    // Fixed two-sided symmetric distance gives |15800 - 16384| + 150 = 584 + 150 = 734!
    const auto ev_two = muon::calibration::ComputeWireThreshold(15800.0, 50.0, cfg);
    REQUIRE(ev_two.wire_threshold == 734U);
    REQUIRE_FALSE(ev_two.clamped_to_min_delta);

    cfg.field_relative_mode = muon::calibration::FieldRelativeMode::kNegativeGoingExact;
    const auto ev_neg = muon::calibration::ComputeWireThreshold(16200.0, 100.0, cfg);
    // 0x4000 - floor(16200 - 300) = 16384 - 15900 = 484; abs_threshold = 16384 - 484 = 15900.
    REQUIRE(ev_neg.wire_threshold == 484U);
    REQUIRE(ev_neg.abs_threshold == 15900U);
  }
}

TEST_CASE("Phase 1-3 Guidelines #7 & #8: Two-pass CommonModeFilter & clustering backup plugins",
          "[phase3][clustering][cm]") {
  RegisterAllBuiltins();
  std::string err;

  // 1. Guideline #7: Two-pass CommonModeFilter tracks a +5000 ADC (+50 sigma) common-mode jump
  // across 64 channels of a chip while preserving a +1800 ADC muon pulse on channels 7 & 8!
  {
    BatchSchema schema;
    REQUIRE(schema.DeclareColumn("digis.ped", CalibDigi::kTypeName, "src", &err) != kInvalidSlotId);
    auto cm = StageRegistry::Instance().Create("CommonModeFilter");
    REQUIRE(DeclareStagePortsInSchema(*cm, "cm", schema, err));
    ConditionsBundle cond;
    StageConfig sc{.id = "cm", .type = "CommonModeFilter"};
    sc.params.Set("mode", "always");
    sc.params.Set("min_chip_occupancy", "16");
    sc.params.Set("min_channels", "16");
    sc.params.Set("outlier_sigma", "3.5");
    REQUIRE(cm->Configure(sc, cond, schema, err));

    BatchFrame bf(schema);
    auto& in = bf.MutableColumn<CalibDigi>(schema.FindSlot("digis.ped"));
    for (std::uint8_t ch = 0; ch < 64U; ++ch) {
      CalibDigi d{};
      d.event_key = 42U;
      d.adm = 0;
      d.chip = 0;
      d.ch = ch;
      d.elec_id32 = MakeFx3ElecId(0, 0, ch);
      d.pedestal_sigma = 100.0f;
      // Coherent -5000 ADC CM jump on signal_adc across all 64 channels, plus +1800 ADC signal on ch 7 & 8.
      d.signal_adc = -5000.0f + ((ch == 7U || ch == 8U) ? 1800.0f : 0.0f);
      d.sn_ratio = d.signal_adc / d.pedestal_sigma;
      in.push_back(d);
    }
    bf.CommitSlotWritten(schema.FindSlot("digis.ped"));

    StageExecContext ctx{};
    REQUIRE(cm->Process(bf, ctx, err));
    const auto& out = bf.ConstColumn<CalibDigi>(schema.FindSlot("digis.cm"));
    REQUIRE(out.size() == 64U);
    // Background channels have -5000 ADC completely removed; signal channels retain +1800 ADC!
    REQUIRE(out[0].signal_adc == Catch::Approx(0.0f).margin(1e-2f));
    REQUIRE(out[7].signal_adc == Catch::Approx(1800.0f).margin(1e-2f));
    REQUIRE(out[8].signal_adc == Catch::Approx(1800.0f).margin(1e-2f));
  }

  // 2. Guideline #8: Load libmuon_clustering_plugins.so and verify MathiesonPeakClusterFinder,
  // BelauEtaCentroidFitter, and GaussianParabolaCentroidFitter execute end-to-end on real data!
  REQUIRE(StageRegistry::Instance().LoadPlugin(MUON_CLUSTERING_PLUGIN_PATH, err));
  REQUIRE(StageRegistry::Instance().HasStage("MathiesonPeakClusterFinder"));
  REQUIRE(StageRegistry::Instance().HasStage("BelauEtaCentroidFitter"));
  REQUIRE(StageRegistry::Instance().HasStage("GaussianParabolaCentroidFitter"));

  const std::string f2_dat = std::string(MUON_CORE_FIXTURES_DIR) + "/f2_cosmic_t0.dat";
  const std::string t1_toml = std::string(MUON_CORE_TOPOLOGIES_DIR) + "/T1_standard_muon.toml";

  for (const char* centroid_type : {"BelauEtaCentroidFitter", "GaussianParabolaCentroidFitter"}) {
    PipelineConfig cfg;
    REQUIRE(LoadPipelineConfigFromToml(t1_toml, cfg, err));
    cfg.plugins = {MUON_CLUSTERING_PLUGIN_PATH};
    for (auto& st : cfg.stages) {
      if (st.id == "strip_cluster") st.type = "MathiesonPeakClusterFinder";
      if (st.id == "centroid_fitter") st.type = centroid_type;
    }
    std::unique_ptr<CompiledPipeline> pipe;
    REQUIRE(PipelineCompiler::Compile(cfg, {}, pipe, err));
    REQUIRE(pipe->AttachSource("primary",
                               std::make_shared<muon::io::RawDatFileSource>(f2_dat, 32U), err));
    auto sink = std::make_shared<CollectOutputSink>();
    REQUIRE(pipe->AttachSink("default", sink, err));
    REQUIRE(pipe->Run(err));
    REQUIRE(sink->events.size() == 110U);
    REQUIRE(sink->tracks.size() >= 8U);
  }
}

TEST_CASE("Phase 1-3 Guideline #2 & MED-14: Generalized N-layer alignment, Canary & IOV overlay",
          "[phase3][alignment]") {
  RegisterAllBuiltins();
  const std::string scratch = MakeScratchDir("align_nlayer");
  std::string err;

  // 1. 4-layer (nankeda-style) synthetic cosmic ray ensemble with injected shifts & rotations on
  // interior layers 1 & 2 and bottom layer 3 twist: verify SolveCosmicLayerAlignment recovers all
  // 7 active parameters to sub-60 um / sub-1 mrad and passes all 6 Shadow-Canary gates!
  {
    const std::array<double, 4> z_l = {600.0, 400.0, 200.0, 0.0};
    // True alignment corrections (what TransformPoint2D adds to raw hits to recover aligned coords)
    const std::array<double, 4> true_dx = {0.0, 2.40, -1.85, 0.0};
    const std::array<double, 4> true_dy = {0.0, -3.10, 1.45, 0.0};
    const std::array<double, 4> true_dphi = {0.0, 0.012, -0.009, 0.006};

    std::mt19937 rng(20261209U);
    std::uniform_real_distribution<double> pos_dist(-160.0, 160.0);
    std::normal_distribution<double> slope_dist(0.0, 0.25);
    std::normal_distribution<double> meas_noise(0.0, 0.25);

    std::vector<muon::recon::AlignmentTrackSample> samples;
    samples.reserve(600U);
    for (int i = 0; i < 600; ++i) {
      const double x0 = pos_dist(rng);
      const double y0 = pos_dist(rng);
      const double kx = slope_dist(rng);
      const double ky = slope_dist(rng);

      muon::recon::AlignmentTrackSample s;
      for (int l = 0; l < 4; ++l) {
        const double xt = x0 + kx * z_l[l] + meas_noise(rng);
        const double yt = y0 + ky * z_l[l] + meas_noise(rng);
        // Invert x_aligned = cos(dphi)*x_raw - sin(dphi)*y_raw + dx
        const double sx = xt - true_dx[l];
        const double sy = yt - true_dy[l];
        const double c = std::cos(true_dphi[l]);
        const double sn = std::sin(true_dphi[l]);
        const double x_raw = c * sx + sn * sy;
        const double y_raw = -sn * sx + c * sy;

        s.layers.push_back(l);
        s.x_mm.push_back(x_raw);
        s.y_mm.push_back(y_raw);
        s.z_mm.push_back(z_l[l]);
        s.sigma_x_mm.push_back(0.25);
        s.sigma_y_mm.push_back(0.25);
      }
      samples.push_back(std::move(s));
    }

    muon::recon::CosmicAlignmentOptions opts;
    opts.layer_count = 4U;
    const auto sol = muon::recon::SolveCosmicLayerAlignment(samples, opts);
    REQUIRE(sol.ok);
    REQUIRE(sol.converged);
    REQUIRE(sol.shadow_canary_passed);
    REQUIRE(sol.alignment.chambers.size() == 4U);
    for (std::size_t l = 0U; l < 4U; ++l) {
      REQUIRE(sol.alignment.chambers[l].dx_mm == Catch::Approx(true_dx[l]).margin(0.06));
      REQUIRE(sol.alignment.chambers[l].dy_mm == Catch::Approx(true_dy[l]).margin(0.06));
      REQUIRE(sol.alignment.chambers[l].dphi_z_rad == Catch::Approx(true_dphi[l]).margin(0.001));
    }

    // Shadow-canary rejection gate check on low-statistics sample (< min_tracks).
    auto low_stat_sol = sol;
    low_stat_sol.payload.tracks_used = 15U;
    REQUIRE_FALSE(muon::recon::EvaluateAlignmentShadowCanary(low_stat_sol));

    // Overlay solved planar.alignment via v3 ConditionsProvider override -> PlanarSpacePointBuilder!
    const auto base_slice = LoadShentieV3Slice();
    const auto base_geom = base_slice->GetDerived<v3::PlanarEffectiveGeometry>();
    REQUIRE(base_geom != nullptr);
    const auto* base_ch1 = base_geom->FindChamber(1);
    REQUIRE(base_ch1 != nullptr);

    const double aligned_dx1 = sol.alignment.chambers[1].dx_mm;
    const double aligned_dy1 = sol.alignment.chambers[1].dy_mm;
    const std::string align_path = scratch + "/aligned_l1.cond.toml";
    {
      std::ofstream ofs(align_path);
      ofs << "format = \"muon.condition.v1\"\n"
             "condition_type = \"planar.alignment\"\n"
             "schema_id = \"planar.alignment.v1\"\n"
             "[meta]\n"
             "author = \"phase3\"\n"
             "created_utc = \"2026-12-22T00:00:00Z\"\n"
             "detector_model = \"shentie\"\n"
             "pedigree = \"CALIBRATED\"\n"
             "[params]\n"
             "[[params.chambers]]\n"
             "chamber_id = 0\n"
             "dx_mm = 0.0\n"
             "dy_mm = 0.0\n"
             "dz_mm = 0.0\n"
             "dtheta_x_rad = 0.0\n"
             "dtheta_y_rad = 0.0\n"
             "dphi_z_rad = 0.0\n"
             "[[params.chambers]]\n"
             "chamber_id = 1\n"
             "dx_mm = "
          << aligned_dx1
          << "\n"
             "dy_mm = "
          << aligned_dy1
          << "\n"
             "dz_mm = 0.0\n"
             "dtheta_x_rad = 0.0\n"
             "dtheta_y_rad = 0.0\n"
             "dphi_z_rad = 0.0\n"
             "[[params.chambers]]\n"
             "chamber_id = 2\n"
             "dx_mm = 0.0\n"
             "dy_mm = 0.0\n"
             "dz_mm = 0.0\n"
             "dtheta_x_rad = 0.0\n"
             "dtheta_y_rad = 0.0\n"
             "dphi_z_rad = 0.0\n";
    }
    const auto aligned_slice = LoadShentieV3Slice({{"planar.alignment", align_path}});

    BatchSchema schema;
    REQUIRE(schema.DeclareColumn("events", EventHeader::kTypeName, "src", &err) != kInvalidSlotId);
    REQUIRE(schema.DeclareColumn("event.clusters", Cluster1D::kTypeName, "src", &err) !=
            kInvalidSlotId);
    auto spb = StageRegistry::Instance().Create("PlanarSpacePointBuilder");
    REQUIRE(DeclareStagePortsInSchema(*spb, "spb", schema, err));

    ConditionsBundle cond;
    cond.initial_slice = aligned_slice;

    StageConfig sc{.id = "spb", .type = "PlanarSpacePointBuilder"};
    REQUIRE(spb->Configure(sc, cond, schema, err));

    BatchFrame bf(schema);
    bf.set_timestamp_ns(1700002000000000000ULL);
    bf.SetConditionsSliceOpaque(aligned_slice);
    auto& evs = bf.MutableColumn<EventHeader>(schema.FindSlot("events"));
    auto& cls = bf.MutableColumn<Cluster1D>(schema.FindSlot("event.clusters"));
    EventHeader ev{};
    ev.event_key = 1U;
    ev.t0_ns = 1700002000000000000ULL;
    ev.trigger_id = 1U;
    ev.cluster_count = 2U;
    evs.push_back(ev);

    cls.begin_event();
    Cluster1D cx{};
    cx.event_key = 1U;
    cx.layer = 1;
    cx.axis = 'X';
    cx.pos_local_mm = 0.0f;
    cx.pos_sigma_mm = 0.3f;
    cx.total_charge_fc = 50.0f;
    cx.strip_count = 2U;
    cls.push_back(cx);

    Cluster1D cy = cx;
    cy.axis = 'Y';
    cls.push_back(cy);
    cls.end_event();

    bf.CommitSlotWritten(schema.FindSlot("events"));
    bf.CommitSlotWritten(schema.FindSlot("event.clusters"));

    StageExecContext ctx{};
    REQUIRE(spb->Process(bf, ctx, err));
    const auto& sps = bf.ConstColumn<SpacePoint>(schema.FindSlot("spacepoints"));
    REQUIRE(sps.size() >= 1U);
    REQUIRE(sps[0].quality_flags == kSpacePointNone);
    REQUIRE(sps[0].x_mm == Catch::Approx(aligned_dx1).margin(1e-2));
    REQUIRE(sps[0].y_mm == Catch::Approx(aligned_dy1).margin(1e-2));
  }

  // Coherent-burst flagging in TriggerEventBuilder and upstream veto in PlanarSpacePointBuilder.
  {
    auto ev_builder = StageRegistry::Instance().Create("TriggerEventBuilder");
    auto spb = StageRegistry::Instance().Create("PlanarSpacePointBuilder");
    REQUIRE(ev_builder != nullptr);
    REQUIRE(spb != nullptr);

    BatchSchema cl_schema;
    REQUIRE(cl_schema.DeclareColumn("clusters", Cluster1D::kTypeName) != kInvalidSlotId);
    BatchSchema ev_schema;
    REQUIRE(ev_schema.DeclareColumn("clusters", Cluster1D::kTypeName) != kInvalidSlotId);
    REQUIRE(ev_schema.DeclareColumn("events", EventHeader::kTypeName) != kInvalidSlotId);
    REQUIRE(ev_schema.DeclareColumn("event.clusters", Cluster1D::kTypeName) != kInvalidSlotId);
    REQUIRE(ev_schema.DeclareColumn("spacepoints", SpacePoint::kTypeName) != kInvalidSlotId);

    const auto slice = LoadShentieV3Slice();
    ConditionsBundle cond;
    cond.initial_slice = slice;

    StageConfig ev_cfg{.id = "ev_builder", .type = "TriggerEventBuilder"};
    ev_cfg.params.Set("events_per_frame", "2");
    ev_cfg.params.Set("window_triggers", "4");
    REQUIRE(ev_builder->Configure(ev_cfg, cond, ev_schema, err));

    StageConfig sp_cfg{.id = "spb", .type = "PlanarSpacePointBuilder"};
    REQUIRE(spb->Configure(sp_cfg, cond, ev_schema, err));

    BatchFrame in_frame(ev_schema);
    auto& in_cl = in_frame.MutableColumn<Cluster1D>(ev_schema.FindSlot("clusters"));
    // Event 1: clean 3-layer cosmic muon (6 clusters, 2 strips each).
    for (int l = 0; l < 3; ++l) {
      for (char ax : {'X', 'Y'}) {
        Cluster1D c{};
        c.event_key = 100U;
        c.trigger_id = 100U;
        c.unwrapped_ticks = 1000U;
        c.layer = static_cast<std::int8_t>(l);
        c.axis = ax;
        c.pos_local_mm = 10.0f;
        c.pos_sigma_mm = 0.5f;
        c.total_charge_fc = 60.0f;
        c.strip_count = 2U;
        in_cl.push_back(c);
      }
    }
    // Event 2: coherent microphonics burst (20 clusters on L0 X, L1 Y, and L2 X = 3 saturated planes).
    for (int i = 0; i < 20; ++i) {
      Cluster1D cx{};
      cx.event_key = 101U;
      cx.trigger_id = 101U;
      cx.unwrapped_ticks = 2000U;
      cx.layer = 0;
      cx.axis = 'X';
      cx.pos_local_mm = static_cast<float>(i * 8 - 80);
      cx.pos_sigma_mm = 0.5f;
      cx.total_charge_fc = 40.0f;
      cx.strip_count = 4U;
      in_cl.push_back(cx);

      Cluster1D cy = cx;
      cy.layer = 1;
      cy.axis = 'Y';
      in_cl.push_back(cy);

      Cluster1D cz = cx;
      cz.layer = 2;
      cz.axis = 'X';
      in_cl.push_back(cz);
    }
    in_frame.CommitSlotWritten(ev_schema.FindSlot("clusters"));

    FrameDepot ev_depot(4U, ev_schema, DepotKind::kEvent);
    NodeMetrics ev_metrics("ev_builder", "TriggerEventBuilder", MetricsMode::kBasic);
    std::vector<FrameLease> emitted;
    StageExecContext ev_ctx{};
    ev_ctx.event_depot = &ev_depot;
    ev_ctx.metrics = &ev_metrics;

    // Emit via explicit FlushWindowed since events_per_frame=2 and window stays open otherwise.
    auto lease = ev_depot.AcquireOrGrow();
    lease->MutableColumn<Cluster1D>(ev_schema.FindSlot("clusters")) = in_cl;
    lease->CommitSlotWritten(ev_schema.FindSlot("clusters"));
    REQUIRE(ev_builder->ProcessWindowed(lease, emitted, ev_ctx, err));
    REQUIRE(ev_builder->FlushWindowed(emitted, ev_ctx, err));
    REQUIRE(emitted.size() == 1U);

    auto& ev_frame = *emitted[0];
    const auto& evs = ev_frame.ConstColumn<EventHeader>(ev_schema.FindSlot("events"));
    REQUIRE(evs.size() == 2U);
    REQUIRE((evs[0].event_status & kEventStatusCoherentBurst) == 0U);
    REQUIRE((evs[1].event_status & kEventStatusCoherentBurst) != 0U);

    NodeMetrics sp_metrics("spb", "PlanarSpacePointBuilder", MetricsMode::kBasic);
    StageExecContext sp_ctx{};
    sp_ctx.metrics = &sp_metrics;
    REQUIRE(spb->Process(ev_frame, sp_ctx, err));
    const auto& sps = ev_frame.ConstColumn<SpacePoint>(ev_schema.FindSlot("spacepoints"));
    REQUIRE(sps.EventCount() == 2U);
    REQUIRE(sps.event_slice(0U).size == 9U);  // 3 2D + 6 single-axis 1D fallback points
    REQUIRE(sps.event_slice(1U).size == 0U);  // Vetoed burst event

    // When veto_coherent_bursts=false, the burst event still produces spacepoints.
    sp_cfg.params.Set("veto_coherent_bursts", "false");
    REQUIRE(spb->Configure(sp_cfg, cond, ev_schema, err));
    REQUIRE(spb->Process(ev_frame, sp_ctx, err));
    const auto& sps_noveto = ev_frame.ConstColumn<SpacePoint>(ev_schema.FindSlot("spacepoints"));
    REQUIRE(sps_noveto.EventCount() == 2U);
    REQUIRE(sps_noveto.event_slice(1U).size > 0U);
  }

  // RansacWeightedTrackFitter lossless pruning & deduplication under high-multiplicity clutter.
  {
    auto fitter = StageRegistry::Instance().Create("RansacWeightedTrackFitter");
    REQUIRE(fitter != nullptr);

    BatchSchema rf_schema;
    REQUIRE(rf_schema.DeclareColumn("events", EventHeader::kTypeName) != kInvalidSlotId);
    REQUIRE(rf_schema.DeclareColumn("spacepoints", SpacePoint::kTypeName) != kInvalidSlotId);
    REQUIRE(rf_schema.DeclareColumn("tracks", Track::kTypeName) != kInvalidSlotId);

    const auto slice = LoadShentieV3Slice();
    const auto geom = slice->GetDerived<v3::PlanarEffectiveGeometry>();
    REQUIRE(geom != nullptr);
    ConditionsBundle cond;
    cond.initial_slice = slice;

    StageConfig rf_cfg{.id = "rf", .type = "RansacWeightedTrackFitter"};
    rf_cfg.params.Set("min_layers", "3");
    rf_cfg.params.Set("max_rmse_mm", "3.0");
    REQUIRE(fitter->Configure(rf_cfg, cond, rf_schema, err));

    BatchFrame bf(rf_schema);
    bf.SetConditionsSliceOpaque(slice);
    auto& evs = bf.MutableColumn<EventHeader>(rf_schema.FindSlot("events"));
    auto& sps = bf.MutableColumn<SpacePoint>(rf_schema.FindSlot("spacepoints"));

    EventHeader eh{};
    eh.event_key = 500U;
    eh.trigger_id = 500U;
    eh.t0_ns = 123456789ULL;
    evs.push_back(eh);

    const double true_x0 = 15.0;
    const double true_y0 = -20.0;
    const double true_kx = 0.08;
    const double true_ky = -0.05;
    std::mt19937_64 rng(2026ULL);
    std::uniform_real_distribution<double> noise_xy(-180.0, 180.0);

    sps.begin_event();
    for (int l = 0; l < 3; ++l) {
      const auto* ch = geom->FindChamber(l);
      REQUIRE(ch != nullptr);
      const double z = ch->z_center_mm + ch->dz_mm;
      // 1 true muon spacepoint
      SpacePoint sp{};
      sp.event_key = 500U;
      sp.trigger_id = 500U;
      sp.layer = static_cast<std::int8_t>(l);
      sp.subdet_kind = static_cast<std::uint8_t>(SubdetKind::kPlanarStrip);
      sp.x_mm = true_x0 + true_kx * z;
      sp.y_mm = true_y0 + true_ky * z;
      sp.z_mm = z;
      sp.cov_xx = 0.25f;
      sp.cov_yy = 0.25f;
      sp.cov_zz = 0.25f;
      sp.x_charge_fc = 45.0f;
      sp.y_charge_fc = 45.0f;
      sp.charge_fc = 90.0f;
      sp.x_max_sn = 15.0f;
      sp.y_max_sn = 15.0f;
      sp.x_cluster_size = 2U;
      sp.y_cluster_size = 2U;
      sps.push_back(sp);

      // 8 random noise 2D spacepoints per layer -> 27 anchors (> 200 pairs)
      for (int n = 0; n < 8; ++n) {
        SpacePoint nsp = sp;
        nsp.x_mm = noise_xy(rng);
        nsp.y_mm = noise_xy(rng);
        nsp.x_charge_fc = 20.0f;
        nsp.y_charge_fc = 20.0f;
        nsp.charge_fc = 40.0f;
        sps.push_back(nsp);
      }
    }
    sps.end_event();
    bf.CommitSlotWritten(rf_schema.FindSlot("events"));
    bf.CommitSlotWritten(rf_schema.FindSlot("spacepoints"));

    StageExecContext rf_ctx{};
    REQUIRE(fitter->Process(bf, rf_ctx, err));
    const auto& tracks = bf.ConstColumn<Track>(rf_schema.FindSlot("tracks"));
    REQUIRE(tracks.size() == 1U);
    REQUIRE(tracks[0].n_layers_x == 3U);
    REQUIRE(tracks[0].n_layers_y == 3U);
    REQUIRE(tracks[0].x0_mm == Catch::Approx(true_x0).margin(0.05));
    REQUIRE(tracks[0].y0_mm == Catch::Approx(true_y0).margin(0.05));
    REQUIRE(tracks[0].kx == Catch::Approx(true_kx).margin(1e-3));
    REQUIRE(tracks[0].ky == Catch::Approx(true_ky).margin(1e-3));
    REQUIRE(tracks[0].t0_ns == 123456789ULL);
  }

  // 4. ZeroSuppressor sparse vs dense occupancy gating & CommonModeFilter burst gating:
  //    - Sparse fallback chip (occ < 96, kCalibFlagPedFallback) accepts 2.6-sigma hit without
  //      destructive seed_sn=3.0 double-ZS, whereas dense chip (occ >= 96) enforces seed_sn=3.0.
  //    - CommonModeFilter suppresses coherent_burst_count on uncalibrated fallback chips.
  {
    BatchSchema zs_schema;
    std::string zerr;
    REQUIRE(zs_schema.DeclareColumn("digis.gain", CalibDigi::kTypeName, "in", &zerr) !=
            kInvalidSlotId);
    REQUIRE(zs_schema.DeclareColumn("digis.zs", CalibDigi::kTypeName, "zs", &zerr) !=
            kInvalidSlotId);
    REQUIRE(zs_schema.DeclareColumn("digis.ped", CalibDigi::kTypeName, "ped", &zerr) !=
            kInvalidSlotId);
    REQUIRE(zs_schema.DeclareColumn("digis.cm", CalibDigi::kTypeName, "cm", &zerr) !=
            kInvalidSlotId);

    ConditionsBundle zcond{};
    zcond.tuning.seed_sn = 3.0;
    zcond.tuning.neighbor_sn = 2.0;
    zcond.tuning.min_signal_adc = 20.0;

    auto zs = StageRegistry::Instance().Create("ZeroSuppressor");
    REQUIRE(zs != nullptr);
    StageConfig zcfg{};
    zcfg.id = "zs";
    zcfg.type = "ZeroSuppressor";
    REQUIRE(zs->Configure(zcfg, zcond, zs_schema, zerr));

    BatchFrame zbf(zs_schema);
    auto& zin = zbf.MutableColumn<CalibDigi>(zs_schema.FindSlot("digis.gain"));
    // Chip 0 (sparse: 2 hits < 96) with kCalibFlagPedFallback and sn=2.6 -> MUST PASS
    CalibDigi ds{};
    ds.event_key = 1U;
    ds.adm = 0;
    ds.chip = 0;
    ds.ch = 10;
    ds.elec_id32 = MakeFx3ElecId(0, 0, 10);
    ds.signal_adc = 650.0f;
    ds.pedestal_sigma = 250.0f;
    ds.sn_ratio = 2.6f;
    ds.flags = kCalibFlagPedFallback;
    zin.push_back(ds);
    // Chip 1 (dense: 128 hits >= 96) with kCalibFlagPedFallback and sn=2.6 -> MUST BE SUPPRESSED
    for (std::uint8_t ch = 0; ch < 128U; ++ch) {
      CalibDigi dd{};
      dd.event_key = 1U;
      dd.adm = 0;
      dd.chip = 1;
      dd.ch = ch;
      dd.elec_id32 = MakeFx3ElecId(0, 1, ch);
      dd.signal_adc = (ch == 20U) ? 650.0f : 50.0f;
      dd.pedestal_sigma = 250.0f;
      dd.sn_ratio = dd.signal_adc / 250.0f;
      dd.flags = kCalibFlagPedFallback;
      zin.push_back(dd);
    }
    zbf.CommitSlotWritten(zs_schema.FindSlot("digis.gain"));
    StageExecContext zctx{};
    REQUIRE(zs->Process(zbf, zctx, zerr));
    const auto& zout = zbf.ConstColumn<CalibDigi>(zs_schema.FindSlot("digis.zs"));
    REQUIRE(zout.size() == 1U);
    REQUIRE(zout[0].chip == 0U);
    REQUIRE(zout[0].ch == 10U);

    // CommonModeFilter: uncalibrated fallback chip with large CM shift must NOT increment
    // coherent_burst_count telemetry.
    auto& ped_in = zbf.MutableColumn<CalibDigi>(zs_schema.FindSlot("digis.ped"));
    ped_in = zin;
    zbf.CommitSlotWritten(zs_schema.FindSlot("digis.ped"));
    auto cm = StageRegistry::Instance().Create("CommonModeFilter");
    REQUIRE(cm != nullptr);
    StageConfig cmcfg{};
    cmcfg.id = "cm";
    cmcfg.type = "CommonModeFilter";
    REQUIRE(cm->Configure(cmcfg, zcond, zs_schema, zerr));
    NodeMetrics cm_m("cm", "CommonModeFilter", MetricsMode::kBasic);
    StageExecContext cm_ctx{};
    cm_ctx.metrics = &cm_m;
    REQUIRE(cm->Process(zbf, cm_ctx, zerr));
    const auto cm_snap = cm_m.Snapshot();
    bool saw_burst_gauge = false;
    for (const auto& g : cm_snap.custom_gauges) {
      if (g.name == "coherent_burst_count") saw_burst_gauge = true;
    }
    REQUIRE_FALSE(saw_burst_gauge);
  }

  fs::remove_all(scratch);
}

TEST_CASE("StripClusterFinder keeps nominal/fallback pedestals unmasked under masked_only",
          "[phase3][clustering][v3]") {
  RegisterAllBuiltins();
  std::string err;

  auto& reg = v3::ConditionTypeRegistry::Instance();
  const auto cmap_slot = reg.SlotForType(v3::PlanarChannelMap::kTypeId);
  const auto ped_slot = reg.SlotForType(v3::PlanarPedestal::kTypeId);
  REQUIRE(cmap_slot != v3::kInvalidCondSlotId);
  REQUIRE(ped_slot != v3::kInvalidCondSlotId);

  auto cmap = std::make_shared<v3::PlanarChannelMap>();
  auto ped = std::make_shared<v3::PlanarPedestal>();
  ped->polarity = "negative";

  // Connect strips 10..29 on chamber 0 view X.
  // Assign fallback statuses ("nominal", "uncalibrated", "fallback", "synthetic") to gap strip 11
  // and genuine bad statuses ("dead", "masked", "noisy") with positive sigma_adc to 15, 19, 23.
  for (std::uint8_t s = 10; s < 30; ++s) {
    v3::PlanarChannelMapEntry ce{};
    ce.adm = 0;
    ce.chip = 0;
    ce.ch = s;
    ce.mux_idx = 0;
    ce.connected = true;
    ce.chamber = 0;
    ce.view = "X";
    ce.channel_idx = s;
    cmap->entries.push_back(ce);

    std::string st = "nominal";
    if (s == 11) st = "nominal";
    else if (s == 13) st = "uncalibrated";
    else if (s == 15) st = "dead";
    else if (s == 19) st = "masked";
    else if (s == 23) st = "noisy";
    else if (s == 27) st = "fallback";
    ped->entries.push_back({0, 0, s, 16384.0, 250.0, st});
  }

  auto slice = std::make_shared<v3::ConditionsSlice>();
  slice->SetSlotPayload(cmap_slot, cmap);
  slice->SetSlotPayload(ped_slot, ped);

  BatchSchema schema;
  REQUIRE(schema.DeclareColumn("hits.strip", StripHit::kTypeName, "in", &err) != kInvalidSlotId);
  auto clusterer = StageRegistry::Instance().Create("StripClusterFinder");
  REQUIRE(clusterer != nullptr);
  REQUIRE(DeclareStagePortsInSchema(*clusterer, "cluster", schema, err));

  ConditionsBundle cond{};
  StageConfig sc{.id = "cluster", .type = "StripClusterFinder"};
  sc.params.Set("gap_policy", "masked_only");
  sc.params.Set("max_gap", "1");
  REQUIRE(clusterer->Configure(sc, cond, schema, err));

  BatchFrame bf(schema);
  bf.SetConditionsSliceOpaque(slice);
  auto& hits = bf.MutableColumn<StripHit>(schema.FindSlot("hits.strip"));
  auto push_hit = [&](std::int16_t strip) {
    StripHit h{};
    h.event_key = 1U;
    h.trigger_id = 1U;
    h.layer = 0;
    h.axis = 'X';
    h.strip = strip;
    h.charge_fc = 100.0f;
    h.signal_adc = 100.0f;
    h.sn_ratio = 6.0f;
    h.is_seed = true;
    hits.push_back(h);
  };
  // Pair across "nominal" strip 11 -> must NOT bridge (2 clusters).
  push_hit(10);
  push_hit(12);
  // Pair across "dead" strip 15 -> must bridge (1 cluster, gap_count=1).
  push_hit(14);
  push_hit(16);
  // Pair across "masked" strip 19 -> must bridge (1 cluster, gap_count=1).
  push_hit(18);
  push_hit(20);
  // Pair across "noisy" strip 23 -> must bridge (1 cluster, gap_count=1).
  push_hit(22);
  push_hit(24);
  // Pair across "fallback" strip 27 -> must NOT bridge (2 clusters).
  push_hit(26);
  push_hit(28);
  bf.CommitSlotWritten(schema.FindSlot("hits.strip"));

  StageExecContext ctx{};
  ctx.slice = slice.get();
  REQUIRE(clusterer->Process(bf, ctx, err));

  const auto& cls = bf.ConstColumn<Cluster1D>(schema.FindSlot("clusters.raw"));
  // Expect: [10], [12], [14..16], [18..20], [22..24], [26], [28] => 7 clusters total.
  REQUIRE(cls.size() == 7U);
  REQUIRE(cls[0].seed_strip == 10);
  REQUIRE(cls[1].seed_strip == 12);
  REQUIRE(cls[2].strip_count == 3U);
  REQUIRE(cls[2].gap_count == 1U);
  REQUIRE(cls[3].strip_count == 3U);
  REQUIRE(cls[3].gap_count == 1U);
  REQUIRE(cls[4].strip_count == 3U);
  REQUIRE(cls[4].gap_count == 1U);
  REQUIRE(cls[5].seed_strip == 26);
  REQUIRE(cls[6].seed_strip == 28);
}

TEST_CASE("BENCH-QUAL-06: Single-worker arena (-j 1) with all 13 stages tapped preserves 100% of EventDepot batches",
          "[core][phase3][tap][concurrency]") {
  std::string err;
  const std::string f2_dat = std::string(MUON_CORE_FIXTURES_DIR) + "/f2_cosmic_t0.dat";
  const std::string t1_toml = std::string(MUON_CORE_TOPOLOGIES_DIR) + "/T1_standard_muon.toml";

  PipelineConfig cfg;
  REQUIRE(LoadPipelineConfigFromToml(t1_toml, cfg, err));
  cfg.workers = 1U;
  cfg.readout_depot_capacity = 4U;
  cfg.event_depot_capacity = 4U;
  cfg.max_inflight = 2U;
  for (auto& st : cfg.stages) {
    if (st.id == "event_builder") {
      st.params.Set("window_triggers", "32");
      st.params.Set("events_per_frame", "8");
    }
  }

  std::unique_ptr<CompiledPipeline> pipe;
  REQUIRE(PipelineCompiler::Compile(cfg, {}, pipe, err));
  REQUIRE(pipe->AttachSource("primary",
                             std::make_shared<muon::io::RawDatFileSource>(f2_dat, 16U), err));
  auto sink = std::make_shared<CollectOutputSink>();
  REQUIRE(pipe->AttachSink("default", sink, err));

  std::atomic<std::uint64_t> tap_callbacks{0U};
  for (const auto& st_id : pipe->execution_order()) {
    REQUIRE(pipe->EnableTap(
        st_id,
        500.0,
        [&tap_callbacks](std::string_view, const FrameLease& lease) {
          if (lease.valid()) {
            tap_callbacks.fetch_add(1U, std::memory_order_relaxed);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
          }
        },
        err));
  }

  REQUIRE(pipe->Run(err));
  REQUIRE(sink->events.size() == 110U);
  REQUIRE(tap_callbacks.load(std::memory_order_relaxed) > 0U);
  REQUIRE(pipe->DepotStats().readout_active == 0U);
  REQUIRE(pipe->DepotStats().event_active == 0U);
  REQUIRE(pipe->DepotStats().readout_acquired == pipe->DepotStats().readout_recycled);
  REQUIRE(pipe->DepotStats().event_acquired == pipe->DepotStats().event_recycled);
}

TEST_CASE("kCalibFlagAdcSaturated tags 0x0000 bottom-rail hits without blocking clustering or 3D track reconstruction",
          "[core][phase3][saturation]") {
  class SaturatedMipSource final : public IDataSource {
   public:
    std::string_view Name() const noexcept override { return "SaturatedMipSource"; }
    bool DeclareOutputColumns(BatchSchema& s, std::string_view owner,
                              std::string& e) const override {
      return s.DeclareColumn("digis.raw", RawDigi::kTypeName, owner, &e) != kInvalidSlotId;
    }
    bool Open(const BatchSchema& s, std::string&) override {
      slot_ = s.FindSlot("digis.raw");
      done_ = false;
      return slot_ != kInvalidSlotId;
    }
    bool NextBatch(BatchFrame& f, std::uint64_t& bid, std::uint64_t& seq, std::uint64_t& ekey,
                   bool& eof, std::string&) override {
      if (done_) {
        eof = true;
        return true;
      }
      done_ = true;
      bid = 0U;
      seq = 0U;
      ekey = 1U;
      auto& col = f.MutableColumn<RawDigi>(slot_);
      col.clear_keep_capacity();
      // Emit a vertical 3-chamber cosmic muon across ADMs 0..2 (chip 0 X, chip 3 Y, ch 40)
      // where every seed strip is hard-saturated at raw_adc == 0x0000!
      for (std::uint8_t adm = 0U; adm < 3U; ++adm) {
        for (std::uint8_t chip : {std::uint8_t{0}, std::uint8_t{3}}) {
          RawDigi rd{};
          rd.event_key = 1U;
          rd.trigger_id = 1U;
          rd.unwrapped_ticks = 1000U;
          rd.adm = adm;
          rd.chip = chip;
          rd.ch = 40U;
          rd.elec_id = MakeFx3ElecId(adm, chip, 40U);
          rd.adc_raw = 0U;
          rd.adc_signed = 0;
          rd.trigger_mode = 0x0BU;
          col.push_back(rd);
        }
      }
      f.CommitSlotWritten(slot_);
      return true;
    }
    void Close() noexcept override {}
    std::uint64_t TotalBatchesRead() const noexcept override { return done_ ? 1U : 0U; }

   private:
    SlotId slot_{kInvalidSlotId};
    bool done_{false};
  };

  std::string err;
  const std::string t1_toml = std::string(MUON_CORE_TOPOLOGIES_DIR) + "/T1_standard_muon.toml";
  PipelineConfig cfg;
  REQUIRE(LoadPipelineConfigFromToml(t1_toml, cfg, err));
  // Drop fx3_framer + decoder so our synthetic RawDigi source feeds ped_sub -> ... -> site_transform.
  cfg.stages.erase(cfg.stages.begin(), cfg.stages.begin() + 2);
  cfg.stages.front().from = {"primary"};
  cfg.sources[0].kind = "edm";

  CompileOptions copts;
  copts.preattached_sources["primary"] = std::make_shared<SaturatedMipSource>();
  copts.keep_stages = {"ped_sub", "centroid_fitter", "track_fitter"};

  std::unique_ptr<CompiledPipeline> pipe;
  REQUIRE(PipelineCompiler::Compile(cfg, copts, pipe, err));

  std::size_t sat_clusters_seen = 0U;
  REQUIRE(pipe->EnableTap(
      "centroid_fitter",
      1000.0,
      [&](std::string_view, const FrameLease& lease) {
        const auto cl_slot = pipe->schema().FindSlot("clusters");
        if (cl_slot != kInvalidSlotId && lease->SlotWritten(cl_slot)) {
          for (const auto& c : lease->ConstColumn<Cluster1D>(cl_slot).rows()) {
            if ((c.calib_flags & kCalibFlagAdcSaturated) != 0U) {
              ++sat_clusters_seen;
            }
          }
        }
      },
      err));

  auto sink = std::make_shared<CollectOutputSink>();
  REQUIRE(pipe->AttachSink("default", sink, err));
  REQUIRE(pipe->Run(err));

  // Saturated hits MUST be tagged in Cluster1D::calib_flags AND MUST still reconstruct a valid 3D track!
  CHECK(sat_clusters_seen == 6U);
  REQUIRE(sink->events.size() == 1U);
  REQUIRE(sink->tracks.size() == 1U);
}
