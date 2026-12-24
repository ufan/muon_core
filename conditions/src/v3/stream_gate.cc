#include "muon/conditions/v3/stream_gate.hh"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <jsoncons/json.hpp>

#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/registry.hh"

namespace muon::conditions::v3 {
namespace {

constexpr double kPi = 3.14159265358979323846;

std::array<double, 4> NormalizeQuat(std::array<double, 4> q) noexcept {
  const double n2 = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
  if (!(n2 > 0.0) || !std::isfinite(n2)) {
    return {{0.0, 0.0, 0.0, 1.0}};
  }
  const double inv = 1.0 / std::sqrt(n2);
  return {{q[0] * inv, q[1] * inv, q[2] * inv, q[3] * inv}};
}

std::array<double, 4> SlerpQuat(std::array<double, 4> q0,
                                std::array<double, 4> q1,
                                double alpha) noexcept {
  alpha = std::clamp(alpha, 0.0, 1.0);
  q0 = NormalizeQuat(q0);
  q1 = NormalizeQuat(q1);
  double dot = q0[0] * q1[0] + q0[1] * q1[1] + q0[2] * q1[2] + q0[3] * q1[3];
  if (dot < 0.0) {
    for (double& v : q1) v = -v;
    dot = -dot;
  }
  dot = std::clamp(dot, -1.0, 1.0);
  if (dot > 0.99995) {
    return NormalizeQuat({{
        q0[0] + alpha * (q1[0] - q0[0]),
        q0[1] + alpha * (q1[1] - q0[1]),
        q0[2] + alpha * (q1[2] - q0[2]),
        q0[3] + alpha * (q1[3] - q0[3]),
    }});
  }
  const double theta0 = std::acos(dot);
  const double theta = theta0 * alpha;
  const double sin_theta0 = std::sin(theta0);
  const double s0 = std::cos(theta) - dot * std::sin(theta) / sin_theta0;
  const double s1 = std::sin(theta) / sin_theta0;
  return NormalizeQuat({{
      s0 * q0[0] + s1 * q1[0],
      s0 * q0[1] + s1 * q1[1],
      s0 * q0[2] + s1 * q1[2],
      s0 * q0[3] + s1 * q1[3],
  }});
}

double QuatAngleDeg(std::array<double, 4> q0, std::array<double, 4> q1) noexcept {
  q0 = NormalizeQuat(q0);
  q1 = NormalizeQuat(q1);
  const double dot = std::clamp(
      std::abs(q0[0] * q1[0] + q0[1] * q1[1] + q0[2] * q1[2] + q0[3] * q1[3]), 0.0, 1.0);
  return 2.0 * std::acos(dot) * (180.0 / kPi);
}

std::string DiscreteFieldKey(const jsoncons::ojson& params,
                             const ConditionMeta& meta,
                             std::string_view field) {
  if (field == "force_write") {
    if (params.contains("force_write")) {
      std::string s;
      params["force_write"].dump(s);
      return s;
    }
    return (meta.label == "force_write") ? "1" : "0";
  }
  const std::string key(field);
  if (!params.contains(key)) {
    return "<absent>";
  }
  std::string s;
  params[key].dump(s);
  return s;
}

bool IsEscalationTransition(const jsoncons::ojson& params) {
  if (params.contains("noise_level") && params["noise_level"].is_string() &&
      params["noise_level"].as_string_view() == "extreme") {
    return true;
  }
  if (params.contains("hv_state") && params["hv_state"].is_string() &&
      params["hv_state"].as_string_view() == "tripped") {
    return true;
  }
  if (params.contains("tilt_shifted") && params["tilt_shifted"].is_bool() &&
      params["tilt_shifted"].as_bool()) {
    return true;
  }
  if (params.contains("gas_protection_state") && params["gas_protection_state"].is_string() &&
      params["gas_protection_state"].as_string_view() != "normal") {
    return true;
  }
  return false;
}

}  // namespace

struct ContinuousStreamGate::Impl {
  StreamGateSpec spec{};
  bool has_emitted{false};
  std::int64_t last_emit_mono_ns{0};
  std::int64_t last_discrete_bypass_mono_ns{0};
  bool last_emit_was_discrete_bypass{false};
  std::string last_emitted_sha256{};
  jsoncons::ojson last_emitted_params{jsoncons::json_object_arg};
  std::map<std::string, std::string> last_discrete_vals{};

  // EMA & derived continuous state
  std::map<std::string, double> ema_scalars{};
  std::vector<double> ema_mesh_hv{};
  std::vector<double> ema_mesh_cur{};
  std::array<double, 4> ema_q{{0.0, 0.0, 0.0, 1.0}};
  bool has_ema_q{false};
  std::array<double, 3> last_t_m{{0.0, 0.0, 0.0}};
  bool has_last_t_m{false};

  // Auto-cycle gas flow duty-cycle window
  struct FlowSample {
    std::int64_t mono_ns{0};
    double in_sccm{0.0};
    double out_sccm{0.0};
  };
  std::deque<FlowSample> auto_cycle_flows{};

  // Trailing discrete recovery queue (so < 1 s recovery never sticks in fault state)
  bool has_pending_recovery{false};
  std::int64_t pending_recovery_ready_mono_ns{0};
  ConditionDocument pending_recovery_doc{};
  std::string pending_recovery_sha{};

  double AlphaFor(std::string_view key) const noexcept {
    const auto it = spec.ema_alpha_map.find(std::string(key));
    if (it != spec.ema_alpha_map.end()) {
      return std::clamp(it->second, 0.0, 1.0);
    }
    return std::clamp(spec.ema_alpha, 0.0, 1.0);
  }

  std::optional<double> DeadbandFor(std::string_view key) const noexcept {
    const auto it = spec.deadband_map.find(std::string(key));
    if (it != spec.deadband_map.end()) {
      return it->second;
    }
    return std::nullopt;
  }

  std::optional<double> LargeStepFor(std::string_view key) const noexcept {
    const auto it = spec.large_step_bypass_map.find(std::string(key));
    if (it != spec.large_step_bypass_map.end()) {
      return it->second;
    }
    return std::nullopt;
  }

  void RecordEmission(const ConditionDocument& emitted_doc,
                      const jsoncons::ojson& emitted_params,
                      const std::string& sha,
                      std::int64_t mono_ns,
                      bool was_discrete_bypass) {
    has_emitted = true;
    last_emit_mono_ns = mono_ns;
    last_emitted_sha256 = sha;
    last_emitted_params = emitted_params;
    last_emit_was_discrete_bypass = was_discrete_bypass;
    if (was_discrete_bypass) {
      last_discrete_bypass_mono_ns = mono_ns;
    }
    for (const auto& f : spec.discrete_bypass_fields) {
      last_discrete_vals[f] = DiscreteFieldKey(emitted_params, emitted_doc.meta(), f);
    }
    if (emitted_params.contains("q_xyzw") && emitted_params["q_xyzw"].is_array() &&
        emitted_params["q_xyzw"].size() == 4U) {
      for (std::size_t i = 0; i < 4U; ++i) {
        ema_q[i] = emitted_params["q_xyzw"][i].as_double();
      }
      ema_q = NormalizeQuat(ema_q);
      has_ema_q = true;
    }
    if (emitted_params.contains("t_m") && emitted_params["t_m"].is_array() &&
        emitted_params["t_m"].size() == 3U) {
      for (std::size_t i = 0; i < 3U; ++i) {
        last_t_m[i] = emitted_params["t_m"][i].as_double();
      }
      has_last_t_m = true;
    }
    if (emitted_params.contains("box_temp_c") && emitted_params["box_temp_c"].is_number()) {
      ema_scalars["last_box_temp_c"] = emitted_params["box_temp_c"].as_double();
    }
    if (emitted_params.contains("ambient_baro_kpa") &&
        emitted_params.contains("box_gauge_kpa")) {
      ema_scalars["last_abs_pressure_kpa"] =
          emitted_params["ambient_baro_kpa"].as_double() +
          emitted_params["box_gauge_kpa"].as_double();
    }
    if (emitted_params.contains("effective_flow_in_sccm")) {
      ema_scalars["last_effective_flow_in_sccm"] =
          emitted_params["effective_flow_in_sccm"].as_double();
    }
    if (emitted_params.contains("drift_hv_v")) {
      ema_scalars["last_drift_hv_v"] = emitted_params["drift_hv_v"].as_double();
    }
    if (emitted_params.contains("chamber_mesh_hv_v") &&
        emitted_params["chamber_mesh_hv_v"].is_array()) {
      ema_scalars["last_mesh_hv_max"] = 0.0;
      for (const auto& x : emitted_params["chamber_mesh_hv_v"].array_range()) {
        ema_scalars["last_mesh_hv_max"] =
            std::max(ema_scalars["last_mesh_hv_max"], std::abs(x.as_double()));
      }
    }
    if (emitted_params.contains("chamber_mesh_current_na") &&
        emitted_params["chamber_mesh_current_na"].is_array()) {
      ema_scalars["last_mesh_cur_max"] = 0.0;
      for (const auto& x : emitted_params["chamber_mesh_current_na"].array_range()) {
        ema_scalars["last_mesh_cur_max"] =
            std::max(ema_scalars["last_mesh_cur_max"], std::abs(x.as_double()));
      }
    }
  }
};

ContinuousStreamGate::ContinuousStreamGate(StreamGateSpec spec)
    : impl_(std::make_unique<Impl>()) {
  impl_->spec = std::move(spec);
}

ContinuousStreamGate::~ContinuousStreamGate() = default;
ContinuousStreamGate::ContinuousStreamGate(ContinuousStreamGate&&) noexcept = default;
ContinuousStreamGate& ContinuousStreamGate::operator=(ContinuousStreamGate&&) noexcept = default;

std::optional<ContinuousStreamGate> ContinuousStreamGate::CreateForType(
    std::string_view condition_type) {
  RegisterBuiltinConditionTypes();
  const auto codec = ConditionTypeRegistry::Instance().FindCodec(condition_type);
  if (!codec || codec->Traits().lifecycle_class != ConditionLifecycleClass::kContinuousStream) {
    return std::nullopt;
  }
  return ContinuousStreamGate(codec->Traits().stream_gate_spec);
}

const StreamGateSpec& ContinuousStreamGate::spec() const noexcept { return impl_->spec; }

void ContinuousStreamGate::Reset() noexcept {
  const auto saved_spec = std::move(impl_->spec);
  *impl_ = Impl{};
  impl_->spec = std::move(saved_spec);
}

bool ContinuousStreamGate::Evaluate(const ConditionDocument& candidate_doc,
                                    std::int64_t mono_ns,
                                    std::int64_t /*utc_ns*/,
                                    StreamGateDecision& out,
                                    std::string& error_out) {
  out = StreamGateDecision{};
  error_out.clear();
  if (!candidate_doc.IsValid()) {
    error_out = "ContinuousStreamGate::Evaluate called with invalid ConditionDocument";
    return false;
  }

  std::string params_json;
  if (!candidate_doc.ExportParamsJsonString(params_json, error_out)) {
    return false;
  }

  try {
    jsoncons::ojson cand_params = jsoncons::ojson::parse(params_json);
    std::string cand_sha;
    if (!candidate_doc.ComputeParamsCanonicalSha256(cand_sha, error_out)) {
      return false;
    }

    // Helper to update auto_cycle duty-cycle flow history and return averaged (in, out).
    auto update_auto_cycle_flows = [&](jsoncons::ojson& p) {
      if (p.contains("gas_mode") && p["gas_mode"].is_string() &&
          p["gas_mode"].as_string_view() == "auto_cycle" &&
          p.contains("effective_flow_in_sccm") && p.contains("effective_flow_out_sccm")) {
        const double fin = p["effective_flow_in_sccm"].as_double();
        const double fout = p["effective_flow_out_sccm"].as_double();
        impl_->auto_cycle_flows.push_back(Impl::FlowSample{mono_ns, fin, fout});
        const std::int64_t window_ns = static_cast<std::int64_t>(
            std::llround(std::max(30.0, impl_->spec.min_emit_interval_s) * 1e9));
        while (impl_->auto_cycle_flows.size() > 1U &&
               (mono_ns - impl_->auto_cycle_flows.front().mono_ns) > window_ns) {
          impl_->auto_cycle_flows.pop_front();
        }
        double sum_in = 0.0, sum_out = 0.0;
        for (const auto& s : impl_->auto_cycle_flows) {
          sum_in += s.in_sccm;
          sum_out += s.out_sccm;
        }
        const double n = static_cast<double>(impl_->auto_cycle_flows.size());
        p.insert_or_assign("effective_flow_in_sccm", sum_in / n);
        p.insert_or_assign("effective_flow_out_sccm", sum_out / n);
      } else {
        impl_->auto_cycle_flows.clear();
      }
    };

    if (!impl_->has_emitted) {
      update_auto_cycle_flows(cand_params);
      if (cand_params.contains("box_temp_c")) {
        impl_->ema_scalars["ema_box_temp_c"] = cand_params["box_temp_c"].as_double();
      }
      if (cand_params.contains("ambient_baro_kpa") && cand_params.contains("box_gauge_kpa")) {
        impl_->ema_scalars["ema_abs_pressure_kpa"] =
            cand_params["ambient_baro_kpa"].as_double() +
            cand_params["box_gauge_kpa"].as_double();
      }
      if (cand_params.contains("effective_flow_in_sccm")) {
        impl_->ema_scalars["ema_flow_in"] = cand_params["effective_flow_in_sccm"].as_double();
      }
      if (cand_params.contains("effective_flow_out_sccm")) {
        impl_->ema_scalars["ema_flow_out"] = cand_params["effective_flow_out_sccm"].as_double();
      }

      std::string gated_raw;
      cand_params.dump(gated_raw);
      ConditionDocument gated_doc;
      if (!ConditionDocument::FromJsonTreeString(
              candidate_doc.condition_type(), candidate_doc.schema_id(), candidate_doc.meta(),
              candidate_doc.calibration(), gated_raw, gated_doc, error_out)) {
        return false;
      }
      std::string gated_sha;
      if (!gated_doc.ComputeParamsCanonicalSha256(gated_sha, error_out)) return false;

      impl_->RecordEmission(gated_doc, cand_params, gated_sha, mono_ns, false);
      out.should_emit = true;
      out.reason = "initial";
      out.gated_doc = std::move(gated_doc);
      return true;
    }

    // Check discrete bypass fields first.
    bool discrete_changed = false;
    for (const auto& f : impl_->spec.discrete_bypass_fields) {
      const std::string cur = DiscreteFieldKey(cand_params, candidate_doc.meta(), f);
      const auto it = impl_->last_discrete_vals.find(f);
      if (it == impl_->last_discrete_vals.end() || it->second != cur) {
        discrete_changed = true;
        break;
      }
    }

    const std::int64_t hard_min_ns =
        static_cast<std::int64_t>(std::llround(impl_->spec.hard_min_interval_s * 1e9));

    if (discrete_changed) {
      update_auto_cycle_flows(cand_params);
      const std::int64_t dt_ns = mono_ns - impl_->last_emit_mono_ns;
      const bool within_hard_min = (dt_ns < hard_min_ns);
      const bool queue_as_recovery =
          within_hard_min && impl_->last_emit_was_discrete_bypass &&
          !IsEscalationTransition(cand_params);

      if (queue_as_recovery) {
        impl_->has_pending_recovery = true;
        impl_->pending_recovery_ready_mono_ns = impl_->last_emit_mono_ns + hard_min_ns;
        impl_->pending_recovery_doc = candidate_doc;
        impl_->pending_recovery_sha = cand_sha;
        out.should_emit = false;
        out.queued_trailing_recovery = true;
        out.reason = "queued_trailing_recovery";
        return true;
      }

      impl_->has_pending_recovery = false;
      impl_->RecordEmission(candidate_doc, cand_params, cand_sha, mono_ns, true);
      out.should_emit = true;
      out.immediate_discrete_bypass = true;
      out.reason = "discrete_bypass";
      out.gated_doc = candidate_doc;
      return true;
    } else {
      // Discrete state reverted/matches last emitted value: cancel any queued trailing recovery
      // so PollTrailingRecovery or subsequent Evaluate cannot emit a stale intermediate value.
      if (impl_->has_pending_recovery) {
        impl_->has_pending_recovery = false;
        impl_->pending_recovery_ready_mono_ns = 0;
        impl_->pending_recovery_doc = ConditionDocument{};
        impl_->pending_recovery_sha.clear();
      }
    }

    // If a trailing discrete recovery was queued and we're now past its ready time:
    if (impl_->has_pending_recovery && mono_ns >= impl_->pending_recovery_ready_mono_ns) {
      StreamGateDecision rec{};
      if (!PollTrailingRecovery(mono_ns, 0, rec, error_out)) return false;
      if (rec.should_emit) {
        out = std::move(rec);
        return true;
      }
    }

    // Update continuous axes & evaluate deadband / large_step_bypass / heartbeat.
    bool deadband_exceeded = false;
    bool large_step = false;
    jsoncons::ojson gated_params = cand_params;

    const std::string_view ctype = candidate_doc.condition_type();
    if (ctype == GasOperatingState::kTypeId) {
      update_auto_cycle_flows(gated_params);

      auto ema_update = [&](const char* ema_key, const char* spec_key, double raw_val) {
        const double alpha = impl_->AlphaFor(spec_key);
        auto it = impl_->ema_scalars.find(ema_key);
        if (it == impl_->ema_scalars.end()) {
          impl_->ema_scalars[ema_key] = raw_val;
          return raw_val;
        }
        it->second = alpha * raw_val + (1.0 - alpha) * it->second;
        return it->second;
      };

      const double t_ema = ema_update("ema_box_temp_c", "box_temp_c",
                                      gated_params["box_temp_c"].as_double());
      const double baro = gated_params["ambient_baro_kpa"].as_double();
      const double raw_abs_p = baro + gated_params["box_gauge_kpa"].as_double();
      const double p_ema = ema_update("ema_abs_pressure_kpa", "abs_pressure_kpa", raw_abs_p);
      const double fin_ema = ema_update("ema_flow_in", "effective_flow_in_sccm",
                                        gated_params["effective_flow_in_sccm"].as_double());
      const double fout_ema = ema_update("ema_flow_out", "effective_flow_out_sccm",
                                         gated_params["effective_flow_out_sccm"].as_double());

      if (std::abs(t_ema - gated_params["box_temp_c"].as_double()) > 1e-12) {
        gated_params.insert_or_assign("box_temp_c", t_ema);
      }
      if (std::abs(p_ema - raw_abs_p) > 1e-12) {
        gated_params.insert_or_assign("box_gauge_kpa", p_ema - baro);
      }
      if (std::abs(fin_ema - gated_params["effective_flow_in_sccm"].as_double()) > 1e-12) {
        gated_params.insert_or_assign("effective_flow_in_sccm", fin_ema);
      }
      if (std::abs(fout_ema - gated_params["effective_flow_out_sccm"].as_double()) > 1e-12) {
        gated_params.insert_or_assign("effective_flow_out_sccm", fout_ema);
      }

      auto check_axis = [&](const char* spec_key, double val, const char* last_key,
                            bool allow_large_step = true) {
        const double last_v = impl_->ema_scalars[last_key];
        const double delta = std::abs(val - last_v);
        if (auto db = impl_->DeadbandFor(spec_key); db.has_value() && delta >= *db) {
          deadband_exceeded = true;
        }
        if (allow_large_step) {
          if (auto ls = impl_->LargeStepFor(spec_key); ls.has_value() && delta >= *ls) {
            large_step = true;
          }
        }
      };

      const bool is_auto_cycle =
          gated_params.contains("gas_mode") && gated_params["gas_mode"].is_string() &&
          gated_params["gas_mode"].as_string_view() == "auto_cycle";
      check_axis("box_temp_c", t_ema, "last_box_temp_c");
      check_axis("abs_pressure_kpa", p_ema, "last_abs_pressure_kpa");
      check_axis("effective_flow_in_sccm", fin_ema, "last_effective_flow_in_sccm", !is_auto_cycle);
      check_axis("drift_hv_v", gated_params["drift_hv_v"].as_double(), "last_drift_hv_v");

      double hv_max = 0.0;
      for (const auto& x : gated_params["chamber_mesh_hv_v"].array_range()) {
        hv_max = std::max(hv_max, std::abs(x.as_double()));
      }
      check_axis("chamber_mesh_hv_v", hv_max, "last_mesh_hv_max");

      double cur_max = 0.0;
      for (const auto& x : gated_params["chamber_mesh_current_na"].array_range()) {
        cur_max = std::max(cur_max, std::abs(x.as_double()));
      }
      check_axis("chamber_mesh_current_na", cur_max, "last_mesh_cur_max");
    } else if (ctype == StationAttitude::kTypeId) {
      std::array<double, 4> q_cand{};
      for (std::size_t i = 0; i < 4U; ++i) q_cand[i] = cand_params["q_xyzw"][i].as_double();
      q_cand = NormalizeQuat(q_cand);
      const double alpha = impl_->AlphaFor("q_xyzw");
      impl_->ema_q = impl_->has_ema_q ? SlerpQuat(impl_->ema_q, q_cand, alpha) : q_cand;
      impl_->has_ema_q = true;

      std::array<double, 4> q_last{};
      for (std::size_t i = 0; i < 4U; ++i) {
        q_last[i] = impl_->last_emitted_params["q_xyzw"][i].as_double();
      }
      const double angle_deg = QuatAngleDeg(impl_->ema_q, q_last);
      if (auto db = impl_->DeadbandFor("angle_deg"); db.has_value() && angle_deg >= *db) {
        deadband_exceeded = true;
      }
      if (auto ls = impl_->LargeStepFor("angle_deg"); ls.has_value() && angle_deg >= *ls) {
        large_step = true;
      }
      jsoncons::ojson q_arr(jsoncons::json_array_arg);
      for (double v : impl_->ema_q) q_arr.push_back(v);
      gated_params.insert_or_assign("q_xyzw", std::move(q_arr));
    } else if (ctype == StationExtrinsics::kTypeId) {
      std::array<double, 3> t_cand{};
      for (std::size_t i = 0; i < 3U; ++i) t_cand[i] = cand_params["t_m"][i].as_double();
      const double dx = t_cand[0] - impl_->last_t_m[0];
      const double dy = t_cand[1] - impl_->last_t_m[1];
      const double dz = t_cand[2] - impl_->last_t_m[2];
      const double dist_m = std::sqrt(dx * dx + dy * dy + dz * dz);

      std::array<double, 4> q_cand{};
      std::array<double, 4> q_last{};
      for (std::size_t i = 0; i < 4U; ++i) {
        q_cand[i] = cand_params["q_xyzw"][i].as_double();
        q_last[i] = impl_->last_emitted_params["q_xyzw"][i].as_double();
      }
      const double angle_deg = QuatAngleDeg(q_cand, q_last);
      if (auto db = impl_->DeadbandFor("dist_m"); db.has_value() && dist_m >= *db) {
        deadband_exceeded = true;
      }
      if (auto db = impl_->DeadbandFor("angle_deg"); db.has_value() && angle_deg >= *db) {
        deadband_exceeded = true;
      }
      if (auto ls = impl_->LargeStepFor("dist_m"); ls.has_value() && dist_m >= *ls) {
        large_step = true;
      }
      if (auto ls = impl_->LargeStepFor("angle_deg"); ls.has_value() && angle_deg >= *ls) {
        large_step = true;
      }
    } else {
      // Generic plugin ContinuousStream gate
      for (const auto& kv : cand_params.object_range()) {
        if (!kv.value().is_number()) continue;
        const double raw_val = kv.value().as_double();
        const double alpha = impl_->AlphaFor(kv.key());
        auto it = impl_->ema_scalars.find(kv.key());
        const double ema_val =
            (it == impl_->ema_scalars.end())
                ? (impl_->ema_scalars[kv.key()] = raw_val)
                : (it->second = alpha * raw_val + (1.0 - alpha) * it->second);
        gated_params.insert_or_assign(kv.key(), ema_val);
        if (impl_->last_emitted_params.contains(kv.key()) &&
            impl_->last_emitted_params[kv.key()].is_number()) {
          const double delta =
              std::abs(ema_val - impl_->last_emitted_params[kv.key()].as_double());
          if (auto db = impl_->DeadbandFor(kv.key()); db.has_value() && delta >= *db) {
            deadband_exceeded = true;
          }
          if (auto ls = impl_->LargeStepFor(kv.key()); ls.has_value() && delta >= *ls) {
            large_step = true;
          }
        }
      }
    }

    const std::int64_t dt_ns = mono_ns - impl_->last_emit_mono_ns;
    const std::int64_t min_emit_ns =
        static_cast<std::int64_t>(std::llround(impl_->spec.min_emit_interval_s * 1e9));
    const std::int64_t heartbeat_ns =
        static_cast<std::int64_t>(std::llround(impl_->spec.heartbeat_s * 1e9));

    const bool do_large_step = large_step && dt_ns >= hard_min_ns;
    const bool do_deadband = deadband_exceeded && dt_ns >= min_emit_ns;
    const bool do_heartbeat = (impl_->spec.heartbeat_s > 0.0) && dt_ns >= heartbeat_ns;

    if (!do_large_step && !do_deadband && !do_heartbeat) {
      out.should_emit = false;
      out.reason = "suppressed";
      return true;
    }

    std::string gated_raw;
    gated_params.dump(gated_raw);
    ConditionDocument gated_doc;
    if (!ConditionDocument::FromJsonTreeString(
            candidate_doc.condition_type(), candidate_doc.schema_id(), candidate_doc.meta(),
            candidate_doc.calibration(), gated_raw, gated_doc, error_out)) {
      return false;
    }
    std::string gated_sha;
    if (!gated_doc.ComputeParamsCanonicalSha256(gated_sha, error_out)) {
      return false;
    }

    if (!do_large_step && !do_deadband && do_heartbeat &&
        gated_sha == impl_->last_emitted_sha256) {
      impl_->last_emit_mono_ns = mono_ns;
      impl_->last_emit_was_discrete_bypass = false;
      out.should_emit = true;
      out.heartbeat_dedup_reused = true;
      out.reason = "heartbeat_dedup";
      out.gated_doc = std::move(gated_doc);
      return true;
    }

    impl_->RecordEmission(gated_doc, gated_params, gated_sha, mono_ns, false);
    out.should_emit = true;
    out.reason = do_large_step ? "large_step_bypass" : (do_deadband ? "deadband" : "heartbeat");
    out.gated_doc = std::move(gated_doc);
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("ContinuousStreamGate::Evaluate error: ") + ex.what();
    return false;
  }
}

bool ContinuousStreamGate::PollTrailingRecovery(std::int64_t mono_ns,
                                                std::int64_t /*utc_ns*/,
                                                StreamGateDecision& out,
                                                std::string& error_out) {
  out = StreamGateDecision{};
  error_out.clear();
  if (!impl_->has_pending_recovery) {
    return true;
  }
  if (mono_ns < impl_->pending_recovery_ready_mono_ns) {
    return true;
  }
  if (impl_->pending_recovery_sha == impl_->last_emitted_sha256) {
    impl_->has_pending_recovery = false;
    return true;
  }

  std::string params_json;
  if (!impl_->pending_recovery_doc.ExportParamsJsonString(params_json, error_out)) {
    return false;
  }
  try {
    const jsoncons::ojson p = jsoncons::ojson::parse(params_json);
    ConditionDocument doc = std::move(impl_->pending_recovery_doc);
    impl_->pending_recovery_doc = ConditionDocument{};
    std::string sha = std::move(impl_->pending_recovery_sha);
    impl_->pending_recovery_sha.clear();
    impl_->has_pending_recovery = false;
    impl_->RecordEmission(doc, p, sha, mono_ns, true);
    out.should_emit = true;
    out.immediate_discrete_bypass = true;
    out.reason = "trailing_recovery";
    out.gated_doc = std::move(doc);
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("PollTrailingRecovery error: ") + ex.what();
    return false;
  }
}

}  // namespace muon::conditions::v3
