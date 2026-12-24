#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <cmath>
#include <cstdint>
#include <string>

#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/document.hh"
#include "muon/conditions/v3/registry.hh"
#include "muon/conditions/v3/stream_gate.hh"

using namespace muon::conditions::v3;
using Catch::Matchers::WithinAbs;

namespace {

constexpr std::int64_t Sec(double s) noexcept {
  return static_cast<std::int64_t>(s * 1e9);
}

ConditionMeta MakeMeta() {
  ConditionMeta m{};
  m.author = "StreamTester";
  m.created_utc = "2026-12-22T08:00:00Z";
  m.detector_model = "mm-planar-3c6v-400";
  m.pedigree = "LIVE_TELEMETRY";
  return m;
}

}  // namespace

TEST_CASE("ContinuousStreamGate station.context immediate discrete bypass and < 1 s recovery",
          "[v3][stream_gate][context]") {
  RegisterBuiltinConditionTypes();
  auto gate = ContinuousStreamGate::CreateForType(StationContext::kTypeId);
  REQUIRE(gate.has_value());

  const auto ctx_codec = ConditionTypeRegistry::Instance().FindCodec(StationContext::kTypeId);
  REQUIRE(ctx_codec != nullptr);

  auto make_ctx = [&](std::string noise, std::string regime) {
    StationContext c{};
    c.noise_level = std::move(noise);
    c.motion_state = "stationary";
    c.regime_label = std::move(regime);
    c.origin_tier = "muon_intrinsic";
    ConditionDocument doc;
    std::string err;
    REQUIRE(ctx_codec->Decompile(&c, MakeMeta(), doc, err));
    return doc;
  };

  StreamGateDecision dec{};
  std::string err;

  // Initial emit at t = 0.0 s
  REQUIRE(gate->Evaluate(make_ctx("quiet", "IDLE_QUIET"), Sec(0.0), Sec(0.0), dec, err));
  CHECK(dec.should_emit);

  // Escalation at t = 1.2 s -> immediate discrete bypass
  REQUIRE(gate->Evaluate(make_ctx("extreme", "EMI_BURST"), Sec(1.2), Sec(1.2), dec, err));
  CHECK(dec.should_emit);
  CHECK(dec.immediate_discrete_bypass);

  // Recovery at t = 1.5 s (< 1.0 s since 1.2 s) -> queued trailing recovery, never dropped
  REQUIRE(gate->Evaluate(make_ctx("quiet", "IDLE_QUIET"), Sec(1.5), Sec(1.5), dec, err));
  CHECK_FALSE(dec.should_emit);
  CHECK(dec.queued_trailing_recovery);

  // Poll at t = 2.0 s (< 2.2 s) -> not ready yet
  REQUIRE(gate->PollTrailingRecovery(Sec(2.0), Sec(2.0), dec, err));
  CHECK_FALSE(dec.should_emit);

  // Poll at t = 2.25 s (>= 2.2 s) -> emits trailing recovery cleanly!
  REQUIRE(gate->PollTrailingRecovery(Sec(2.25), Sec(2.25), dec, err));
  REQUIRE(dec.should_emit);
  CHECK(dec.immediate_discrete_bypass);
  REQUIRE(dec.gated_doc.has_value());
}

TEST_CASE("ContinuousStreamGate gas.operating_state EMA, auto_cycle duty-cycle, and heartbeat dedup",
          "[v3][stream_gate][gas]") {
  RegisterBuiltinConditionTypes();
  auto gate = ContinuousStreamGate::CreateForType(GasOperatingState::kTypeId);
  REQUIRE(gate.has_value());

  const auto gas_codec = ConditionTypeRegistry::Instance().FindCodec(GasOperatingState::kTypeId);
  REQUIRE(gas_codec != nullptr);

  auto make_gas = [&](double temp_c, double flow_in, std::string mode, std::string hv_state) {
    GasOperatingState g{};
    g.box_temp_c = temp_c;
    g.box_humidity_rh = 35.0;
    g.ambient_baro_kpa = 101.325;
    g.box_gauge_kpa = 0.1;
    g.gas_mode = std::move(mode);
    g.effective_flow_in_sccm = flow_in;
    g.effective_flow_out_sccm = flow_in * 0.98;
    g.gas_protection_state = "normal";
    g.chamber_mesh_hv_v = {530.0};
    g.chamber_mesh_current_na = {12.0};
    g.drift_hv_v = 900.0;
    g.hv_state = std::move(hv_state);
    ConditionDocument doc;
    std::string err;
    REQUIRE(gas_codec->Decompile(&g, MakeMeta(), doc, err));
    return doc;
  };

  StreamGateDecision dec{};
  std::string err;

  // Initial emission at t = 0
  REQUIRE(gate->Evaluate(make_gas(25.0, 20.0, "continuous", "on"), Sec(0.0), Sec(0.0), dec, err));
  REQUIRE(dec.should_emit);

  // Small drift within 0.25 C deadband at t = 40 s -> suppressed
  REQUIRE(
      gate->Evaluate(make_gas(25.1, 20.2, "continuous", "on"), Sec(40.0), Sec(40.0), dec, err));
  CHECK_FALSE(dec.should_emit);

  // Large temperature step (+10.0 C -> EMA delta = 3.0 C >= 2.0 C) at t = 45 s -> large_step_bypass
  REQUIRE(
      gate->Evaluate(make_gas(35.0, 20.2, "continuous", "on"), Sec(45.0), Sec(45.0), dec, err));
  CHECK(dec.should_emit);
  CHECK(dec.reason == "large_step_bypass");

  // Heartbeat after 1800 s with identical stabilized state -> heartbeat_dedup_reused
  // First reset and emit a steady state to verify exact SHA dedup
  gate->Reset();
  REQUIRE(gate->Evaluate(make_gas(25.0, 20.0, "continuous", "on"), Sec(0.0), Sec(0.0), dec, err));
  REQUIRE(dec.should_emit);
  REQUIRE(gate->Evaluate(make_gas(25.0, 20.0, "continuous", "on"), Sec(1800.0), Sec(1800.0), dec,
                         err));
  CHECK(dec.should_emit);
  CHECK(dec.heartbeat_dedup_reused);

  // auto_cycle duty-cycle flow averaging: pulsed 50 / 0 sccm does not spuriously large-step emit
  gate->Reset();
  REQUIRE(gate->Evaluate(make_gas(25.0, 25.0, "auto_cycle", "on"), Sec(0.0), Sec(0.0), dec, err));
  REQUIRE(dec.should_emit);
  REQUIRE(
      gate->Evaluate(make_gas(25.0, 50.0, "auto_cycle", "on"), Sec(5.0), Sec(5.0), dec, err));
  CHECK_FALSE(dec.should_emit);
  REQUIRE(
      gate->Evaluate(make_gas(25.0, 0.0, "auto_cycle", "on"), Sec(10.0), Sec(10.0), dec, err));
  CHECK_FALSE(dec.should_emit);

  // Discrete HV trip emits immediately
  REQUIRE(gate->Evaluate(make_gas(25.0, 0.0, "auto_cycle", "tripped"), Sec(12.0), Sec(12.0), dec,
                         err));
  CHECK(dec.should_emit);
  CHECK(dec.immediate_discrete_bypass);
}

TEST_CASE("ContinuousStreamGate station.attitude and station.extrinsics angular/3D deadbands",
          "[v3][stream_gate][pose]") {
  RegisterBuiltinConditionTypes();
  auto att_gate = ContinuousStreamGate::CreateForType(StationAttitude::kTypeId);
  auto ext_gate = ContinuousStreamGate::CreateForType(StationExtrinsics::kTypeId);
  REQUIRE(att_gate.has_value());
  REQUIRE(ext_gate.has_value());

  const auto att_codec = ConditionTypeRegistry::Instance().FindCodec(StationAttitude::kTypeId);
  const auto ext_codec = ConditionTypeRegistry::Instance().FindCodec(StationExtrinsics::kTypeId);

  auto make_att = [&](double angle_deg, bool tilt_shifted) {
    StationAttitude a{};
    const double rad = angle_deg * 3.14159265358979323846 / 180.0;
    a.q_xyzw = {{0.0, 0.0, std::sin(rad * 0.5), std::cos(rad * 0.5)}};
    a.cov_rp_rad2 = {1e-6};
    a.tilt_shifted = tilt_shifted;
    ConditionDocument doc;
    std::string err;
    REQUIRE(att_codec->Decompile(&a, MakeMeta(), doc, err));
    return doc;
  };

  StreamGateDecision dec{};
  std::string err;
  REQUIRE(att_gate->Evaluate(make_att(0.0, false), Sec(0.0), Sec(0.0), dec, err));
  REQUIRE(dec.should_emit);
  // 0.1 deg < 0.25 deg deadband -> suppressed
  REQUIRE(att_gate->Evaluate(make_att(0.1, false), Sec(40.0), Sec(40.0), dec, err));
  CHECK_FALSE(dec.should_emit);
  // 6.0 deg -> EMA 0.2*6 = 1.2 deg >= 1.0 deg large_step_bypass -> emits immediately
  REQUIRE(att_gate->Evaluate(make_att(6.0, false), Sec(42.0), Sec(42.0), dec, err));
  CHECK(dec.should_emit);
  CHECK(dec.reason == "large_step_bypass");

  auto make_ext = [&](double x_m, std::int64_t ring_no) {
    StationExtrinsics e{};
    e.site_origin_id = "site_a";
    e.position_source = "tbm_plc";
    e.t_m = {{x_m, 0.0, 0.0}};
    e.q_xyzw = {{0.0, 0.0, 0.0, 1.0}};
    e.ring_no = ring_no;
    ConditionDocument doc;
    std::string err2;
    REQUIRE(ext_codec->Decompile(&e, MakeMeta(), doc, err2));
    return doc;
  };

  REQUIRE(ext_gate->Evaluate(make_ext(0.0, 100), Sec(0.0), Sec(0.0), dec, err));
  REQUIRE(dec.should_emit);
  // 0.02 m < 0.05 m deadband -> suppressed
  REQUIRE(ext_gate->Evaluate(make_ext(0.02, 100), Sec(40.0), Sec(40.0), dec, err));
  CHECK_FALSE(dec.should_emit);
  // 0.10 m >= 0.05 m after 30 s -> deadband emit
  REQUIRE(ext_gate->Evaluate(make_ext(0.10, 100), Sec(45.0), Sec(45.0), dec, err));
  CHECK(dec.should_emit);
  CHECK(dec.reason == "deadband");
  // Ring increment -> immediate discrete bypass
  REQUIRE(ext_gate->Evaluate(make_ext(0.10, 101), Sec(47.0), Sec(47.0), dec, err));
  CHECK(dec.should_emit);
  CHECK(dec.immediate_discrete_bypass);
}

TEST_CASE("ContinuousStreamGate cancels queued trailing recovery when state reverts",
          "[v3][stream_gate][context][r26]") {
  RegisterBuiltinConditionTypes();
  auto gate = ContinuousStreamGate::CreateForType(StationContext::kTypeId);
  REQUIRE(gate.has_value());

  const auto ctx_codec = ConditionTypeRegistry::Instance().FindCodec(StationContext::kTypeId);
  REQUIRE(ctx_codec != nullptr);

  auto make_ctx = [&](std::string noise, std::string regime) {
    StationContext c{};
    c.noise_level = std::move(noise);
    c.motion_state = "stationary";
    c.regime_label = std::move(regime);
    c.origin_tier = "muon_intrinsic";
    ConditionDocument doc;
    std::string err;
    REQUIRE(ctx_codec->Decompile(&c, MakeMeta(), doc, err));
    return doc;
  };

  StreamGateDecision dec{};
  std::string err;

  // 1) Initial "quiet" at 0.0 s
  REQUIRE(gate->Evaluate(make_ctx("quiet", "IDLE_QUIET"), Sec(0.0), Sec(0.0), dec, err));
  REQUIRE(dec.should_emit);

  // 2) Escalate to "moderate" at 1.0 s -> immediate discrete bypass (hard_min_interval_s = 1.0 s -> ready at 2.0 s)
  REQUIRE(gate->Evaluate(make_ctx("moderate", "MODERATE"), Sec(1.0), Sec(1.0), dec, err));
  REQUIRE(dec.should_emit);
  REQUIRE(dec.immediate_discrete_bypass);

  // 3) Transient "quiet" at 1.5 s (within 1.0 s hard min) -> queued trailing recovery
  REQUIRE(gate->Evaluate(make_ctx("quiet", "IDLE_QUIET"), Sec(1.5), Sec(1.5), dec, err));
  REQUIRE_FALSE(dec.should_emit);
  REQUIRE(dec.queued_trailing_recovery);

  // 4) State reverts to "moderate" at 1.8 s before cooldown elapses -> must cancel queued "quiet"
  REQUIRE(gate->Evaluate(make_ctx("moderate", "MODERATE"), Sec(1.8), Sec(1.8), dec, err));
  REQUIRE_FALSE(dec.should_emit);

  // 5) After ready time (2.5 s), neither PollTrailingRecovery nor Evaluate("moderate") may emit stale "quiet"
  REQUIRE(gate->PollTrailingRecovery(Sec(2.5), Sec(2.5), dec, err));
  CHECK_FALSE(dec.should_emit);
  REQUIRE(gate->Evaluate(make_ctx("moderate", "MODERATE"), Sec(2.5), Sec(2.5), dec, err));
  CHECK_FALSE(dec.should_emit);
}
