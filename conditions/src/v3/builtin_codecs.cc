#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/document.hh"
#include "muon/conditions/v3/registry.hh"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <jsoncons/json.hpp>
#include <nanoarrow/nanoarrow.hpp>

namespace muon::conditions::v3 {
namespace detail {
void RegisterBuiltinDerivations();
}  // namespace detail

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

std::array<double, 4> QuatMul(const std::array<double, 4>& a,
                              const std::array<double, 4>& b) noexcept {
  const double ax = a[0], ay = a[1], az = a[2], aw = a[3];
  const double bx = b[0], by = b[1], bz = b[2], bw = b[3];
  return NormalizeQuat({{
      aw * bx + ax * bw + ay * bz - az * by,
      aw * by - ax * bz + ay * bw + az * bx,
      aw * bz + ax * by - ay * bx + az * bw,
      aw * bw - ax * bx - ay * by - az * bz,
  }});
}

std::array<double, 4> EulerIntrinsicZyxDegToQuat(const std::array<double, 3>& zyx_deg) noexcept {
  const double hz = (zyx_deg[0] * kPi / 180.0) * 0.5;
  const double hy = (zyx_deg[1] * kPi / 180.0) * 0.5;
  const double hx = (zyx_deg[2] * kPi / 180.0) * 0.5;
  const std::array<double, 4> qz{{0.0, 0.0, std::sin(hz), std::cos(hz)}};
  const std::array<double, 4> qy{{0.0, std::sin(hy), 0.0, std::cos(hy)}};
  const std::array<double, 4> qx{{std::sin(hx), 0.0, 0.0, std::cos(hx)}};
  return QuatMul(QuatMul(qz, qy), qx);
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

std::string LoadSchemaString(std::string_view rel_path) {
  const auto sv = LookupEmbeddedSchema(rel_path);
  return sv.has_value() ? std::string(*sv) : std::string("{}");
}

template <std::size_t N>
bool ReadDoubleArray(const jsoncons::ojson& arr,
                     std::array<double, N>& out,
                     std::string& error_out,
                     std::string_view name) {
  if (!arr.is_array() || arr.size() != N) {
    error_out = std::string(name) + " must be an array of length " + std::to_string(N);
    return false;
  }
  for (std::size_t i = 0; i < N; ++i) {
    if (!arr[i].is_number()) {
      error_out = std::string(name) + " elements must be numeric";
      return false;
    }
    const double v = arr[i].as_double();
    if (!std::isfinite(v)) {
      error_out = std::string(name) + " contains non-finite number";
      return false;
    }
    out[i] = v;
  }
  return true;
}

template <std::size_t N>
jsoncons::ojson ToOjsonArray(const std::array<double, N>& arr) {
  jsoncons::ojson out(jsoncons::json_array_arg);
  for (double v : arr) {
    out.push_back(v);
  }
  return out;
}

std::string ComputeCalibDiffJson(const ConditionDocument& lhs, const ConditionDocument& rhs) {
  std::string lhs_cal = "{}";
  std::string rhs_cal = "{}";
  std::string err;
  (void)lhs.ExportCalibrationJsonString(lhs_cal, err);
  (void)rhs.ExportCalibrationJsonString(rhs_cal, err);
  if (lhs_cal == rhs_cal) {
    return "{}";
  }
  try {
    jsoncons::ojson out(jsoncons::json_object_arg);
    out.insert_or_assign("changed", true);
    out.insert_or_assign("lhs", jsoncons::ojson::parse(lhs_cal));
    out.insert_or_assign("rhs", jsoncons::ojson::parse(rhs_cal));
    std::string raw;
    out.dump(raw);
    return raw;
  } catch (...) {
    return "{}";
  }
}

void CollectJsonLeafDiffs(const std::string& path,
                          const jsoncons::ojson& a,
                          const jsoncons::ojson& b,
                          double eps,
                          std::vector<DiffChangeEntry>& all_entries) {
  if (a.type() != b.type() && !(a.is_number() && b.is_number())) {
    DiffChangeEntry e{};
    e.key = path.empty() ? "/" : path;
    e.field = e.key;
    a.dump(e.lhs_value);
    b.dump(e.rhs_value);
    all_entries.push_back(std::move(e));
    return;
  }
  if (a.is_object()) {
    std::vector<std::string> keys;
    for (const auto& kv : a.object_range()) keys.push_back(kv.key());
    for (const auto& kv : b.object_range()) {
      if (!a.contains(kv.key())) keys.push_back(kv.key());
    }
    std::sort(keys.begin(), keys.end());
    for (const auto& k : keys) {
      const std::string child_path = path.empty() ? k : (path + "." + k);
      if (!a.contains(k)) {
        DiffChangeEntry e{child_path, k, "<missing>", "", 0.0, false};
        b[k].dump(e.rhs_value);
        all_entries.push_back(std::move(e));
      } else if (!b.contains(k)) {
        DiffChangeEntry e{child_path, k, "", "<missing>", 0.0, false};
        a[k].dump(e.lhs_value);
        all_entries.push_back(std::move(e));
      } else {
        CollectJsonLeafDiffs(child_path, a[k], b[k], eps, all_entries);
      }
    }
    return;
  }
  if (a.is_array()) {
    const std::size_t n = std::max(a.size(), b.size());
    for (std::size_t i = 0; i < n; ++i) {
      const std::string child_path = path + "[" + std::to_string(i) + "]";
      if (i >= a.size()) {
        DiffChangeEntry e{child_path, child_path, "<missing>", "", 0.0, false};
        b[i].dump(e.rhs_value);
        all_entries.push_back(std::move(e));
      } else if (i >= b.size()) {
        DiffChangeEntry e{child_path, child_path, "", "<missing>", 0.0, false};
        a[i].dump(e.lhs_value);
        all_entries.push_back(std::move(e));
      } else {
        CollectJsonLeafDiffs(child_path, a[i], b[i], eps, all_entries);
      }
    }
    return;
  }
  if (a.is_number() && b.is_number()) {
    const double da = a.as_double();
    const double db = b.as_double();
    if (std::abs(db - da) > eps) {
      DiffChangeEntry e{};
      e.key = path.empty() ? "/" : path;
      e.field = e.key;
      a.dump(e.lhs_value);
      b.dump(e.rhs_value);
      e.delta_numeric = db - da;
      e.has_delta_numeric = true;
      all_entries.push_back(std::move(e));
    }
    return;
  }
  if (a != b) {
    DiffChangeEntry e{};
    e.key = path.empty() ? "/" : path;
    e.field = e.key;
    a.dump(e.lhs_value);
    b.dump(e.rhs_value);
    all_entries.push_back(std::move(e));
  }
}

bool DiffJsonPayloadsCommon(const ConditionDocument& lhs,
                            const ConditionDocument& rhs,
                            const DiffQueryOpts& opts,
                            ConditionDiffResult& out,
                            std::string& error_out) {
  out = ConditionDiffResult{};
  out.condition_type = lhs.condition_type();
  if (!lhs.ComputeParamsCanonicalSha256(out.lhs_sha256, error_out) ||
      !rhs.ComputeParamsCanonicalSha256(out.rhs_sha256, error_out)) {
    return false;
  }
  out.calibration_diff_json = ComputeCalibDiffJson(lhs, rhs);

  std::string lp, rp;
  if (!lhs.ExportParamsJsonString(lp, error_out) || !rhs.ExportParamsJsonString(rp, error_out)) {
    return false;
  }

  try {
    const auto jl = jsoncons::ojson::parse(lp);
    const auto jr = jsoncons::ojson::parse(rp);
    std::vector<DiffChangeEntry> all;
    CollectJsonLeafDiffs("", jl, jr, opts.numeric_epsilon, all);

    out.total_changes = all.size();
    const std::size_t limit = std::min(opts.limit, DiffQueryOpts::kMaxDiffRows);
    const std::size_t start = std::min(opts.offset, all.size());
    const std::size_t end = std::min(all.size(), start + limit);
    out.truncated = (end < all.size()) || (opts.limit > DiffQueryOpts::kMaxDiffRows &&
                                         all.size() > DiffQueryOpts::kMaxDiffRows);
    for (std::size_t i = start; i < end; ++i) {
      out.rows.push_back(std::move(all[i]));
    }
    out.summary_json = "{\"total_changes\":" + std::to_string(out.total_changes) + "}";
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("DiffJsonPayloadsCommon error: ") + ex.what();
    return false;
  }
}

bool ValidateCommon(const ConditionDocument& doc,
                    std::string_view expected_type,
                    ConditionReprKind expected_repr,
                    std::string& error_out) {
  if (!doc.IsValid()) {
    error_out = "invalid ConditionDocument";
    return false;
  }
  if (doc.condition_type() != expected_type) {
    error_out = "condition_type mismatch: expected '" + std::string(expected_type) +
                "', got '" + doc.condition_type() + "'";
    return false;
  }
  if (doc.repr_kind() != expected_repr) {
    error_out = "representation kind mismatch for '" + std::string(expected_type) + "'";
    return false;
  }
  return ValidateDocumentAgainstEmbeddedSchema(doc, error_out);
}

bool SummarizeCommon(const ConditionDocument& doc,
                     std::string headline,
                     std::string metrics_json,
                     ConditionSummary& out,
                     std::string& error_out) {
  out = ConditionSummary{};
  out.condition_type = doc.condition_type();
  out.schema_id = doc.schema_id();
  if (!doc.ComputeParamsCanonicalSha256(out.canonical_sha256, error_out)) {
    return false;
  }
  out.headline = std::move(headline);
  out.metrics_json = std::move(metrics_json);
  return true;
}

int PedestalStatusSeverity(std::string_view s) noexcept {
  if (s == "dead" || s == "open_bond") return 3;
  if (s == "noisy" || s == "masked") return 2;
  if (s == "degraded") return 1;
  return 0;
}

// ============================================================================
// 1. station.imu_mount
// ============================================================================
class StationImuMountCodec final : public IConditionCodec {
 public:
  StationImuMountCodec() {
    traits_.condition_type = StationImuMount::kTypeId;
    traits_.schema_version = "v1";
    traits_.lifecycle_class = ConditionLifecycleClass::kStaticBaseline;
    traits_.upgrade_class = ConditionUpgradeClass::kHotOverlay;
    traits_.repr_kind = ConditionReprKind::kJsonTree;
    traits_.supports_interp = false;
    traits_.interp_semantics = InterpSemantics::kDiscreteStep;
    traits_.schema_json = LoadSchemaString("v1/station.imu_mount.v1.schema.json");
  }

  const ConditionTypeTraits& Traits() const noexcept override { return traits_; }

  bool Validate(const ConditionDocument& doc, std::string& error_out) const override {
    if (!ValidateCommon(doc, StationImuMount::kTypeId, ConditionReprKind::kJsonTree, error_out)) {
      return false;
    }
    CompiledPayloadPtr dummy;
    return Compile(doc, dummy, error_out);
  }

  bool Compile(const ConditionDocument& doc,
               CompiledPayloadPtr& out,
               std::string& error_out) const override {
    std::string params_json;
    if (!doc.ExportParamsJsonString(params_json, error_out)) return false;
    try {
      const auto j = jsoncons::ojson::parse(params_json);
      auto obj = std::make_shared<StationImuMount>();
      obj->parent_frame_id = j.at("parent_frame_id").as_string();
      obj->child_frame_id = j.at("child_frame_id").as_string();
      if (!ReadDoubleArray(j.at("t_mm"), obj->t_mm, error_out, "t_mm")) return false;
      if (j.contains("q_xyzw")) {
        if (!ReadDoubleArray(j.at("q_xyzw"), obj->q_xyzw, error_out, "q_xyzw")) return false;
        obj->q_xyzw = NormalizeQuat(obj->q_xyzw);
      } else if (j.contains("euler_intrinsic_zyx_deg")) {
        std::array<double, 3> zyx{};
        if (!ReadDoubleArray(j.at("euler_intrinsic_zyx_deg"), zyx, error_out,
                             "euler_intrinsic_zyx_deg")) {
          return false;
        }
        obj->q_xyzw = EulerIntrinsicZyxDegToQuat(zyx);
      } else {
        error_out = "station.imu_mount requires q_xyzw or euler_intrinsic_zyx_deg";
        return false;
      }
      out = std::move(obj);
      return true;
    } catch (const std::exception& ex) {
      error_out = std::string("station.imu_mount Compile failed: ") + ex.what();
      return false;
    }
  }

  bool Decompile(const void* compiled_payload,
                 const ConditionMeta& meta,
                 ConditionDocument& out,
                 std::string& error_out) const override {
    if (compiled_payload == nullptr) {
      error_out = "null StationImuMount payload";
      return false;
    }
    const auto* v = static_cast<const StationImuMount*>(compiled_payload);
    jsoncons::ojson p(jsoncons::json_object_arg);
    p.insert_or_assign("parent_frame_id", v->parent_frame_id);
    p.insert_or_assign("child_frame_id", v->child_frame_id);
    p.insert_or_assign("q_xyzw", ToOjsonArray(v->q_xyzw));
    p.insert_or_assign("t_mm", ToOjsonArray(v->t_mm));
    std::string raw;
    p.dump(raw);
    return ConditionDocument::FromJsonTreeString(
        StationImuMount::kTypeId, "station.imu_mount.v1", meta, std::nullopt, raw, out, error_out);
  }

  bool Interpolate(const void*, const void*, double, CompiledPayloadPtr&,
                   std::string& error_out) const override {
    error_out = "station.imu_mount does not support interpolation";
    return false;
  }

  bool SummarizePayload(const ConditionDocument& doc,
                        ConditionSummary& out,
                        std::string& error_out) const override {
    return SummarizeCommon(doc, "IMU mount tare (detector_local -> inclinometer_body)", "{}", out,
                           error_out);
  }

  bool DiffPayloads(const ConditionDocument& lhs,
                    const ConditionDocument& rhs,
                    const DiffQueryOpts& opts,
                    ConditionDiffResult& out,
                    std::string& error_out) const override {
    return DiffJsonPayloadsCommon(lhs, rhs, opts, out, error_out);
  }

 private:
  ConditionTypeTraits traits_{};
};

// ============================================================================
// 2. station.attitude
// ============================================================================
class StationAttitudeCodec final : public IConditionCodec {
 public:
  StationAttitudeCodec() {
    traits_.condition_type = StationAttitude::kTypeId;
    traits_.schema_version = "v1";
    traits_.lifecycle_class = ConditionLifecycleClass::kContinuousStream;
    traits_.upgrade_class = ConditionUpgradeClass::kHotOverlay;
    traits_.repr_kind = ConditionReprKind::kJsonTree;
    traits_.supports_interp = true;
    traits_.interp_semantics = InterpSemantics::kCustom;
    traits_.default_max_interp_gap_ns = 7200LL * 1000000000LL;
    traits_.recommended_max_age_s = 7200;
    traits_.stream_gate_spec.ema_alpha = 0.2;
    traits_.stream_gate_spec.ema_alpha_map = {{"q_xyzw", 0.2}};
    traits_.stream_gate_spec.deadband_map = {{"angle_deg", 0.25}};
    traits_.stream_gate_spec.min_emit_interval_s = 30.0;
    traits_.stream_gate_spec.large_step_bypass_map = {{"angle_deg", 1.0}};
    traits_.stream_gate_spec.heartbeat_s = 1800.0;
    traits_.stream_gate_spec.hard_min_interval_s = 1.0;
    traits_.stream_gate_spec.discrete_bypass_fields = {"tilt_shifted"};
    traits_.schema_json = LoadSchemaString("v1/station.attitude.v1.schema.json");
  }

  const ConditionTypeTraits& Traits() const noexcept override { return traits_; }

  bool Validate(const ConditionDocument& doc, std::string& error_out) const override {
    if (!ValidateCommon(doc, StationAttitude::kTypeId, ConditionReprKind::kJsonTree, error_out)) {
      return false;
    }
    CompiledPayloadPtr dummy;
    return Compile(doc, dummy, error_out);
  }

  bool Compile(const ConditionDocument& doc,
               CompiledPayloadPtr& out,
               std::string& error_out) const override {
    std::string params_json;
    if (!doc.ExportParamsJsonString(params_json, error_out)) return false;
    try {
      const auto j = jsoncons::ojson::parse(params_json);
      auto obj = std::make_shared<StationAttitude>();
      obj->parent_frame_id = j.at("parent_frame_id").as_string();
      obj->child_frame_id = j.at("child_frame_id").as_string();
      if (!ReadDoubleArray(j.at("q_xyzw"), obj->q_xyzw, error_out, "q_xyzw")) return false;
      obj->q_xyzw = NormalizeQuat(obj->q_xyzw);
      for (const auto& elem : j.at("cov_rp_rad2").array_range()) {
        obj->cov_rp_rad2.push_back(elem.as_double());
      }
      obj->sensor_temp_c = j.at("sensor_temp_c").as_double();
      obj->tilt_shifted = j.at("tilt_shifted").as_bool();
      out = std::move(obj);
      return true;
    } catch (const std::exception& ex) {
      error_out = std::string("station.attitude Compile failed: ") + ex.what();
      return false;
    }
  }

  bool Decompile(const void* compiled_payload,
                 const ConditionMeta& meta,
                 ConditionDocument& out,
                 std::string& error_out) const override {
    if (compiled_payload == nullptr) {
      error_out = "null StationAttitude payload";
      return false;
    }
    const auto* v = static_cast<const StationAttitude*>(compiled_payload);
    jsoncons::ojson p(jsoncons::json_object_arg);
    p.insert_or_assign("parent_frame_id", v->parent_frame_id);
    p.insert_or_assign("child_frame_id", v->child_frame_id);
    p.insert_or_assign("q_xyzw", ToOjsonArray(v->q_xyzw));
    jsoncons::ojson cov(jsoncons::json_array_arg);
    for (double x : v->cov_rp_rad2) cov.push_back(x);
    if (cov.empty()) cov.push_back(0.0);
    p.insert_or_assign("cov_rp_rad2", std::move(cov));
    p.insert_or_assign("sensor_temp_c", v->sensor_temp_c);
    p.insert_or_assign("tilt_shifted", v->tilt_shifted);
    std::string raw;
    p.dump(raw);
    return ConditionDocument::FromJsonTreeString(
        StationAttitude::kTypeId, "station.attitude.v1", meta, std::nullopt, raw, out, error_out);
  }

  bool Interpolate(const void* lhs_compiled,
                   const void* rhs_compiled,
                   double alpha,
                   CompiledPayloadPtr& out,
                   std::string& error_out) const override {
    if (lhs_compiled == nullptr || rhs_compiled == nullptr) {
      error_out = "null input to station.attitude Interpolate";
      return false;
    }
    const auto* a = static_cast<const StationAttitude*>(lhs_compiled);
    const auto* b = static_cast<const StationAttitude*>(rhs_compiled);
    auto res = std::make_shared<StationAttitude>(*a);
    res->q_xyzw = SlerpQuat(a->q_xyzw, b->q_xyzw, alpha);
    res->sensor_temp_c = a->sensor_temp_c + alpha * (b->sensor_temp_c - a->sensor_temp_c);
    if (a->cov_rp_rad2.size() == b->cov_rp_rad2.size()) {
      for (std::size_t i = 0; i < res->cov_rp_rad2.size(); ++i) {
        res->cov_rp_rad2[i] =
            a->cov_rp_rad2[i] + alpha * (b->cov_rp_rad2[i] - a->cov_rp_rad2[i]);
      }
    }
    res->tilt_shifted = a->tilt_shifted || b->tilt_shifted;
    out = std::move(res);
    return true;
  }

  bool DiscreteStateEqual(const void* lhs_compiled,
                          const void* rhs_compiled) const noexcept override {
    if (lhs_compiled == nullptr || rhs_compiled == nullptr) return false;
    const auto* a = static_cast<const StationAttitude*>(lhs_compiled);
    const auto* b = static_cast<const StationAttitude*>(rhs_compiled);
    return a->tilt_shifted == b->tilt_shifted && a->parent_frame_id == b->parent_frame_id &&
           a->child_frame_id == b->child_frame_id;
  }

  bool SummarizePayload(const ConditionDocument& doc,
                        ConditionSummary& out,
                        std::string& error_out) const override {
    CompiledPayloadPtr p;
    if (!Compile(doc, p, error_out)) return false;
    const auto* a = static_cast<const StationAttitude*>(p.get());
    std::ostringstream m;
    m << "{\"sensor_temp_c\":" << a->sensor_temp_c
      << ",\"tilt_shifted\":" << (a->tilt_shifted ? "true" : "false") << "}";
    return SummarizeCommon(doc, "Gravity-leveled inclinometer attitude", m.str(), out, error_out);
  }

  bool DiffPayloads(const ConditionDocument& lhs,
                    const ConditionDocument& rhs,
                    const DiffQueryOpts& opts,
                    ConditionDiffResult& out,
                    std::string& error_out) const override {
    return DiffJsonPayloadsCommon(lhs, rhs, opts, out, error_out);
  }

 private:
  ConditionTypeTraits traits_{};
};

// ============================================================================
// 3. station.extrinsics
// ============================================================================
class StationExtrinsicsCodec final : public IConditionCodec {
 public:
  StationExtrinsicsCodec() {
    traits_.condition_type = StationExtrinsics::kTypeId;
    traits_.schema_version = "v1";
    traits_.lifecycle_class = ConditionLifecycleClass::kContinuousStream;
    traits_.upgrade_class = ConditionUpgradeClass::kHotOverlay;
    traits_.repr_kind = ConditionReprKind::kJsonTree;
    traits_.supports_interp = true;
    traits_.interp_semantics = InterpSemantics::kCustom;
    traits_.default_max_interp_gap_ns = 3600LL * 1000000000LL;
    traits_.stream_gate_spec.ema_alpha = 1.0;
    traits_.stream_gate_spec.deadband_map = {{"dist_m", 0.05}, {"angle_deg", 0.25}};
    traits_.stream_gate_spec.min_emit_interval_s = 30.0;
    traits_.stream_gate_spec.large_step_bypass_map = {{"dist_m", 0.5}, {"angle_deg", 1.0}};
    traits_.stream_gate_spec.heartbeat_s = 1800.0;
    traits_.stream_gate_spec.hard_min_interval_s = 1.0;
    traits_.stream_gate_spec.discrete_bypass_fields = {"ring_no", "position_source", "force_write"};
    traits_.schema_json = LoadSchemaString("v1/station.extrinsics.v1.schema.json");
  }

  const ConditionTypeTraits& Traits() const noexcept override { return traits_; }

  bool Validate(const ConditionDocument& doc, std::string& error_out) const override {
    if (!ValidateCommon(doc, StationExtrinsics::kTypeId, ConditionReprKind::kJsonTree, error_out)) {
      return false;
    }
    CompiledPayloadPtr dummy;
    return Compile(doc, dummy, error_out);
  }

  bool Compile(const ConditionDocument& doc,
               CompiledPayloadPtr& out,
               std::string& error_out) const override {
    std::string params_json;
    if (!doc.ExportParamsJsonString(params_json, error_out)) return false;
    try {
      const auto j = jsoncons::ojson::parse(params_json);
      auto obj = std::make_shared<StationExtrinsics>();
      obj->parent_frame_id = j.at("parent_frame_id").as_string();
      obj->child_frame_id = j.at("child_frame_id").as_string();
      obj->site_origin_id = j.at("site_origin_id").as_string();
      obj->position_source = j.at("position_source").as_string();
      if (!ReadDoubleArray(j.at("t_m"), obj->t_m, error_out, "t_m")) return false;
      if (!ReadDoubleArray(j.at("q_xyzw"), obj->q_xyzw, error_out, "q_xyzw")) return false;
      obj->q_xyzw = NormalizeQuat(obj->q_xyzw);
      if (!ReadDoubleArray(j.at("cov_6x6"), obj->cov_6x6, error_out, "cov_6x6")) return false;
      if (j.contains("ring_no")) obj->ring_no = j.at("ring_no").as_integer<std::int64_t>();
      if (j.contains("chainage_m")) obj->chainage_m = j.at("chainage_m").as_double();
      if (j.contains("site_origin_wgs84")) {
        const auto& w = j.at("site_origin_wgs84");
        Wgs84Origin orig{};
        orig.lat_deg = w.at("lat_deg").as_double();
        orig.lon_deg = w.at("lon_deg").as_double();
        orig.height_m = w.at("height_m").as_double();
        obj->site_origin_wgs84 = orig;
      }
      out = std::move(obj);
      return true;
    } catch (const std::exception& ex) {
      error_out = std::string("station.extrinsics Compile failed: ") + ex.what();
      return false;
    }
  }

  bool Decompile(const void* compiled_payload,
                 const ConditionMeta& meta,
                 ConditionDocument& out,
                 std::string& error_out) const override {
    if (compiled_payload == nullptr) {
      error_out = "null StationExtrinsics payload";
      return false;
    }
    const auto* v = static_cast<const StationExtrinsics*>(compiled_payload);
    jsoncons::ojson p(jsoncons::json_object_arg);
    p.insert_or_assign("parent_frame_id", v->parent_frame_id);
    p.insert_or_assign("child_frame_id", v->child_frame_id);
    p.insert_or_assign("site_origin_id", v->site_origin_id);
    p.insert_or_assign("position_source", v->position_source);
    p.insert_or_assign("t_m", ToOjsonArray(v->t_m));
    p.insert_or_assign("q_xyzw", ToOjsonArray(v->q_xyzw));
    p.insert_or_assign("cov_6x6", ToOjsonArray(v->cov_6x6));
    if (v->ring_no.has_value()) p.insert_or_assign("ring_no", *v->ring_no);
    if (v->chainage_m.has_value()) p.insert_or_assign("chainage_m", *v->chainage_m);
    if (v->site_origin_wgs84.has_value()) {
      jsoncons::ojson w(jsoncons::json_object_arg);
      w.insert_or_assign("lat_deg", v->site_origin_wgs84->lat_deg);
      w.insert_or_assign("lon_deg", v->site_origin_wgs84->lon_deg);
      w.insert_or_assign("height_m", v->site_origin_wgs84->height_m);
      p.insert_or_assign("site_origin_wgs84", std::move(w));
    }
    std::string raw;
    p.dump(raw);
    return ConditionDocument::FromJsonTreeString(
        StationExtrinsics::kTypeId, "station.extrinsics.v1", meta, std::nullopt, raw, out,
        error_out);
  }

  bool Interpolate(const void* lhs_compiled,
                   const void* rhs_compiled,
                   double alpha,
                   CompiledPayloadPtr& out,
                   std::string& error_out) const override {
    if (lhs_compiled == nullptr || rhs_compiled == nullptr) {
      error_out = "null input to station.extrinsics Interpolate";
      return false;
    }
    const auto* a = static_cast<const StationExtrinsics*>(lhs_compiled);
    const auto* b = static_cast<const StationExtrinsics*>(rhs_compiled);
    auto res = std::make_shared<StationExtrinsics>(*a);
    for (std::size_t i = 0; i < 3U; ++i) {
      res->t_m[i] = a->t_m[i] + alpha * (b->t_m[i] - a->t_m[i]);
    }
    res->q_xyzw = SlerpQuat(a->q_xyzw, b->q_xyzw, alpha);
    for (std::size_t i = 0; i < 36U; ++i) {
      res->cov_6x6[i] = a->cov_6x6[i] + alpha * (b->cov_6x6[i] - a->cov_6x6[i]);
    }
    if (a->chainage_m.has_value() && b->chainage_m.has_value()) {
      res->chainage_m = *a->chainage_m + alpha * (*b->chainage_m - *a->chainage_m);
    }
    out = std::move(res);
    return true;
  }

  bool DiscreteStateEqual(const void* lhs_compiled,
                          const void* rhs_compiled) const noexcept override {
    if (lhs_compiled == nullptr || rhs_compiled == nullptr) return false;
    const auto* a = static_cast<const StationExtrinsics*>(lhs_compiled);
    const auto* b = static_cast<const StationExtrinsics*>(rhs_compiled);
    return a->site_origin_id == b->site_origin_id && a->position_source == b->position_source &&
           a->ring_no == b->ring_no;
  }

  bool SummarizePayload(const ConditionDocument& doc,
                        ConditionSummary& out,
                        std::string& error_out) const override {
    CompiledPayloadPtr p;
    if (!Compile(doc, p, error_out)) return false;
    const auto* e = static_cast<const StationExtrinsics*>(p.get());
    std::ostringstream m;
    m << "{\"site_origin_id\":\"" << e->site_origin_id << "\",\"position_source\":\""
      << e->position_source << "\"}";
    return SummarizeCommon(doc, "Site metric extrinsics: " + e->site_origin_id, m.str(), out,
                           error_out);
  }

  bool DiffPayloads(const ConditionDocument& lhs,
                    const ConditionDocument& rhs,
                    const DiffQueryOpts& opts,
                    ConditionDiffResult& out,
                    std::string& error_out) const override {
    return DiffJsonPayloadsCommon(lhs, rhs, opts, out, error_out);
  }

 private:
  ConditionTypeTraits traits_{};
};

// ============================================================================
// 4. station.context
// ============================================================================
class StationContextCodec final : public IConditionCodec {
 public:
  StationContextCodec() {
    traits_.condition_type = StationContext::kTypeId;
    traits_.schema_version = "v1";
    traits_.lifecycle_class = ConditionLifecycleClass::kContinuousStream;
    traits_.upgrade_class = ConditionUpgradeClass::kHotOverlay;
    traits_.repr_kind = ConditionReprKind::kJsonTree;
    traits_.supports_interp = false;
    traits_.interp_semantics = InterpSemantics::kDiscreteStep;
    traits_.stream_gate_spec.ema_alpha = 1.0;
    traits_.stream_gate_spec.min_emit_interval_s = 0.0;
    traits_.stream_gate_spec.heartbeat_s = 1800.0;
    traits_.stream_gate_spec.hard_min_interval_s = 1.0;
    traits_.stream_gate_spec.discrete_bypass_fields = {
        "noise_level", "motion_state", "regime_label", "origin_tier"};
    traits_.schema_json = LoadSchemaString("v1/station.context.v1.schema.json");
  }

  const ConditionTypeTraits& Traits() const noexcept override { return traits_; }

  bool Validate(const ConditionDocument& doc, std::string& error_out) const override {
    if (!ValidateCommon(doc, StationContext::kTypeId, ConditionReprKind::kJsonTree, error_out)) {
      return false;
    }
    CompiledPayloadPtr dummy;
    return Compile(doc, dummy, error_out);
  }

  bool Compile(const ConditionDocument& doc,
               CompiledPayloadPtr& out,
               std::string& error_out) const override {
    std::string params_json;
    if (!doc.ExportParamsJsonString(params_json, error_out)) return false;
    try {
      const auto j = jsoncons::ojson::parse(params_json);
      auto obj = std::make_shared<StationContext>();
      obj->noise_level = j.at("noise_level").as_string();
      obj->motion_state = j.at("motion_state").as_string();
      obj->regime_label = j.at("regime_label").as_string();
      obj->origin_tier = j.at("origin_tier").as_string();
      out = std::move(obj);
      return true;
    } catch (const std::exception& ex) {
      error_out = std::string("station.context Compile failed: ") + ex.what();
      return false;
    }
  }

  bool Decompile(const void* compiled_payload,
                 const ConditionMeta& meta,
                 ConditionDocument& out,
                 std::string& error_out) const override {
    if (compiled_payload == nullptr) {
      error_out = "null StationContext payload";
      return false;
    }
    const auto* v = static_cast<const StationContext*>(compiled_payload);
    jsoncons::ojson p(jsoncons::json_object_arg);
    p.insert_or_assign("noise_level", v->noise_level);
    p.insert_or_assign("motion_state", v->motion_state);
    p.insert_or_assign("regime_label", v->regime_label);
    p.insert_or_assign("origin_tier", v->origin_tier);
    std::string raw;
    p.dump(raw);
    return ConditionDocument::FromJsonTreeString(
        StationContext::kTypeId, "station.context.v1", meta, std::nullopt, raw, out, error_out);
  }

  bool Interpolate(const void*, const void*, double, CompiledPayloadPtr&,
                   std::string& error_out) const override {
    error_out = "station.context does not support interpolation";
    return false;
  }

  bool DiscreteStateEqual(const void* lhs_compiled,
                          const void* rhs_compiled) const noexcept override {
    if (lhs_compiled == nullptr || rhs_compiled == nullptr) return false;
    const auto* a = static_cast<const StationContext*>(lhs_compiled);
    const auto* b = static_cast<const StationContext*>(rhs_compiled);
    return a->noise_level == b->noise_level && a->motion_state == b->motion_state &&
           a->regime_label == b->regime_label && a->origin_tier == b->origin_tier;
  }

  bool SummarizePayload(const ConditionDocument& doc,
                        ConditionSummary& out,
                        std::string& error_out) const override {
    CompiledPayloadPtr p;
    if (!Compile(doc, p, error_out)) return false;
    const auto* c = static_cast<const StationContext*>(p.get());
    return SummarizeCommon(doc, "Context: " + c->regime_label + " (" + c->noise_level + ")", "{}",
                           out, error_out);
  }

  bool DiffPayloads(const ConditionDocument& lhs,
                    const ConditionDocument& rhs,
                    const DiffQueryOpts& opts,
                    ConditionDiffResult& out,
                    std::string& error_out) const override {
    return DiffJsonPayloadsCommon(lhs, rhs, opts, out, error_out);
  }

 private:
  ConditionTypeTraits traits_{};
};

// ============================================================================
// 5. gas.operating_state
// ============================================================================
class GasOperatingStateCodec final : public IConditionCodec {
 public:
  GasOperatingStateCodec() {
    traits_.condition_type = GasOperatingState::kTypeId;
    traits_.schema_version = "v1";
    traits_.lifecycle_class = ConditionLifecycleClass::kContinuousStream;
    traits_.upgrade_class = ConditionUpgradeClass::kHotOverlay;
    traits_.repr_kind = ConditionReprKind::kJsonTree;
    traits_.supports_interp = true;
    traits_.interp_semantics = InterpSemantics::kPiecewiseLinear;
    traits_.default_max_interp_gap_ns = 7200LL * 1000000000LL;
    traits_.recommended_max_age_s = 7200;
    traits_.stream_gate_spec.ema_alpha = 0.3;
    traits_.stream_gate_spec.ema_alpha_map = {
        {"box_temp_c", 0.3},
        {"abs_pressure_kpa", 0.3},
        {"effective_flow_in_sccm", 0.3},
        {"effective_flow_out_sccm", 0.3},
        {"chamber_mesh_hv_v", 1.0},
        {"chamber_mesh_current_na", 1.0},
        {"drift_hv_v", 1.0},
    };
    traits_.stream_gate_spec.deadband_map = {
        {"box_temp_c", 0.25},
        {"abs_pressure_kpa", 0.05},
        {"effective_flow_in_sccm", 2.0},
        {"chamber_mesh_hv_v", 1.0},
        {"chamber_mesh_current_na", 20.0},
        {"drift_hv_v", 5.0},
    };
    traits_.stream_gate_spec.min_emit_interval_s = 30.0;
    traits_.stream_gate_spec.large_step_bypass_map = {
        {"box_temp_c", 2.0},
        {"abs_pressure_kpa", 0.5},
        {"effective_flow_in_sccm", 10.0},
        {"chamber_mesh_hv_v", 10.0},
        {"chamber_mesh_current_na", 100.0},
        {"drift_hv_v", 25.0},
    };
    traits_.stream_gate_spec.heartbeat_s = 1800.0;
    traits_.stream_gate_spec.hard_min_interval_s = 1.0;
    traits_.stream_gate_spec.discrete_bypass_fields = {
        "hv_state", "gas_mode", "gas_protection_state"};
    traits_.schema_json = LoadSchemaString("v1/gas.operating_state.v1.schema.json");
  }

  const ConditionTypeTraits& Traits() const noexcept override { return traits_; }

  bool Validate(const ConditionDocument& doc, std::string& error_out) const override {
    if (!ValidateCommon(doc, GasOperatingState::kTypeId, ConditionReprKind::kJsonTree, error_out)) {
      return false;
    }
    CompiledPayloadPtr dummy;
    return Compile(doc, dummy, error_out);
  }

  bool Compile(const ConditionDocument& doc,
               CompiledPayloadPtr& out,
               std::string& error_out) const override {
    std::string params_json;
    if (!doc.ExportParamsJsonString(params_json, error_out)) return false;
    try {
      const auto j = jsoncons::ojson::parse(params_json);
      auto obj = std::make_shared<GasOperatingState>();
      obj->box_temp_c = j.at("box_temp_c").as_double();
      obj->box_humidity_rh = j.at("box_humidity_rh").as_double();
      obj->ambient_baro_kpa = j.at("ambient_baro_kpa").as_double();
      obj->box_gauge_kpa = j.at("box_gauge_kpa").as_double();
      obj->gas_mode = j.at("gas_mode").as_string();
      obj->effective_flow_in_sccm = j.at("effective_flow_in_sccm").as_double();
      obj->effective_flow_out_sccm = j.at("effective_flow_out_sccm").as_double();
      obj->gas_protection_state = j.at("gas_protection_state").as_string();
      for (const auto& hv : j.at("chamber_mesh_hv_v").array_range()) {
        obj->chamber_mesh_hv_v.push_back(hv.as_double());
      }
      for (const auto& cur : j.at("chamber_mesh_current_na").array_range()) {
        obj->chamber_mesh_current_na.push_back(cur.as_double());
      }
      obj->drift_hv_v = j.at("drift_hv_v").as_double();
      obj->hv_state = j.at("hv_state").as_string();
      out = std::move(obj);
      return true;
    } catch (const std::exception& ex) {
      error_out = std::string("gas.operating_state Compile failed: ") + ex.what();
      return false;
    }
  }

  bool Decompile(const void* compiled_payload,
                 const ConditionMeta& meta,
                 ConditionDocument& out,
                 std::string& error_out) const override {
    if (compiled_payload == nullptr) {
      error_out = "null GasOperatingState payload";
      return false;
    }
    const auto* v = static_cast<const GasOperatingState*>(compiled_payload);
    jsoncons::ojson p(jsoncons::json_object_arg);
    p.insert_or_assign("box_temp_c", v->box_temp_c);
    p.insert_or_assign("box_humidity_rh", v->box_humidity_rh);
    p.insert_or_assign("ambient_baro_kpa", v->ambient_baro_kpa);
    p.insert_or_assign("box_gauge_kpa", v->box_gauge_kpa);
    p.insert_or_assign("gas_mode", v->gas_mode);
    p.insert_or_assign("effective_flow_in_sccm", v->effective_flow_in_sccm);
    p.insert_or_assign("effective_flow_out_sccm", v->effective_flow_out_sccm);
    p.insert_or_assign("gas_protection_state", v->gas_protection_state);
    jsoncons::ojson hvs(jsoncons::json_array_arg);
    for (double x : v->chamber_mesh_hv_v) hvs.push_back(x);
    if (hvs.empty()) hvs.push_back(0.0);
    p.insert_or_assign("chamber_mesh_hv_v", std::move(hvs));
    jsoncons::ojson curs(jsoncons::json_array_arg);
    for (double x : v->chamber_mesh_current_na) curs.push_back(x);
    if (curs.empty()) curs.push_back(0.0);
    p.insert_or_assign("chamber_mesh_current_na", std::move(curs));
    p.insert_or_assign("drift_hv_v", v->drift_hv_v);
    p.insert_or_assign("hv_state", v->hv_state);
    std::string raw;
    p.dump(raw);
    return ConditionDocument::FromJsonTreeString(
        GasOperatingState::kTypeId, "gas.operating_state.v1", meta, std::nullopt, raw, out,
        error_out);
  }

  bool Interpolate(const void* lhs_compiled,
                   const void* rhs_compiled,
                   double alpha,
                   CompiledPayloadPtr& out,
                   std::string& error_out) const override {
    if (lhs_compiled == nullptr || rhs_compiled == nullptr) {
      error_out = "null input to gas.operating_state Interpolate";
      return false;
    }
    alpha = std::clamp(alpha, 0.0, 1.0);
    const auto* a = static_cast<const GasOperatingState*>(lhs_compiled);
    const auto* b = static_cast<const GasOperatingState*>(rhs_compiled);
    if (a->chamber_mesh_hv_v.size() != b->chamber_mesh_hv_v.size() ||
        a->chamber_mesh_current_na.size() != b->chamber_mesh_current_na.size()) {
      error_out = "gas.operating_state chamber HV/current array size mismatch";
      return false;
    }
    auto res = std::make_shared<GasOperatingState>(*a);
    auto lerp = [alpha](double x, double y) { return x + alpha * (y - x); };
    res->box_temp_c = lerp(a->box_temp_c, b->box_temp_c);
    res->box_humidity_rh = lerp(a->box_humidity_rh, b->box_humidity_rh);
    res->ambient_baro_kpa = lerp(a->ambient_baro_kpa, b->ambient_baro_kpa);
    res->box_gauge_kpa = lerp(a->box_gauge_kpa, b->box_gauge_kpa);
    res->effective_flow_in_sccm = lerp(a->effective_flow_in_sccm, b->effective_flow_in_sccm);
    res->effective_flow_out_sccm = lerp(a->effective_flow_out_sccm, b->effective_flow_out_sccm);
    res->drift_hv_v = lerp(a->drift_hv_v, b->drift_hv_v);
    for (std::size_t i = 0; i < res->chamber_mesh_hv_v.size(); ++i) {
      res->chamber_mesh_hv_v[i] = lerp(a->chamber_mesh_hv_v[i], b->chamber_mesh_hv_v[i]);
    }
    for (std::size_t i = 0; i < res->chamber_mesh_current_na.size(); ++i) {
      res->chamber_mesh_current_na[i] =
          lerp(a->chamber_mesh_current_na[i], b->chamber_mesh_current_na[i]);
    }
    out = std::move(res);
    return true;
  }

  bool DiscreteStateEqual(const void* lhs_compiled,
                          const void* rhs_compiled) const noexcept override {
    if (lhs_compiled == nullptr || rhs_compiled == nullptr) return false;
    const auto* a = static_cast<const GasOperatingState*>(lhs_compiled);
    const auto* b = static_cast<const GasOperatingState*>(rhs_compiled);
    return a->hv_state == b->hv_state && a->gas_mode == b->gas_mode &&
           a->gas_protection_state == b->gas_protection_state;
  }

  bool SummarizePayload(const ConditionDocument& doc,
                        ConditionSummary& out,
                        std::string& error_out) const override {
    CompiledPayloadPtr p;
    if (!Compile(doc, p, error_out)) return false;
    const auto* g = static_cast<const GasOperatingState*>(p.get());
    std::ostringstream m;
    m << "{\"box_temp_c\":" << g->box_temp_c << ",\"abs_pressure_kpa\":"
      << g->abs_pressure_kpa() << ",\"hv_state\":\"" << g->hv_state << "\"}";
    return SummarizeCommon(doc, "Gas state (" + g->gas_mode + ", HV=" + g->hv_state + ")", m.str(),
                           out, error_out);
  }

  bool DiffPayloads(const ConditionDocument& lhs,
                    const ConditionDocument& rhs,
                    const DiffQueryOpts& opts,
                    ConditionDiffResult& out,
                    std::string& error_out) const override {
    return DiffJsonPayloadsCommon(lhs, rhs, opts, out, error_out);
  }

 private:
  ConditionTypeTraits traits_{};
};

// ============================================================================
// 6. planar.geometry
// ============================================================================
class PlanarGeometryCodec final : public IConditionCodec {
 public:
  PlanarGeometryCodec() {
    traits_.condition_type = PlanarGeometry::kTypeId;
    traits_.schema_version = "v1";
    traits_.lifecycle_class = ConditionLifecycleClass::kStaticBaseline;
    traits_.upgrade_class = ConditionUpgradeClass::kIdleInterlocked;
    traits_.repr_kind = ConditionReprKind::kJsonTree;
    traits_.supports_interp = false;
    traits_.interp_semantics = InterpSemantics::kDiscreteStep;
    traits_.schema_json = LoadSchemaString("v1/planar.geometry.v1.schema.json");
  }

  const ConditionTypeTraits& Traits() const noexcept override { return traits_; }

  bool Validate(const ConditionDocument& doc, std::string& error_out) const override {
    if (!ValidateCommon(doc, PlanarGeometry::kTypeId, ConditionReprKind::kJsonTree, error_out)) {
      return false;
    }
    CompiledPayloadPtr dummy;
    return Compile(doc, dummy, error_out);
  }

  bool Compile(const ConditionDocument& doc,
               CompiledPayloadPtr& out,
               std::string& error_out) const override {
    std::string params_json;
    if (!doc.ExportParamsJsonString(params_json, error_out)) return false;
    try {
      const auto j = jsoncons::ojson::parse(params_json);
      auto obj = std::make_shared<PlanarGeometry>();
      obj->frame_id = j.at("frame_id").as_string();
      for (const auto& ch_j : j.at("chambers").array_range()) {
        PlanarChamberGeom ch{};
        ch.chamber_id = static_cast<std::int32_t>(ch_j.at("chamber_id").as_integer<std::int64_t>());
        ch.z_center_mm = ch_j.at("z_center_mm").as_double();
        ch.drift_gap_mm = ch_j.at("drift_gap_mm").as_double();
        if (ch_j.contains("x_over_x0")) {
          ch.x_over_x0 = ch_j.at("x_over_x0").as_double();
        }
        if (ch_j.contains("apertures")) {
          const auto& ap = ch_j.at("apertures");
          auto read_box = [&](const char* key, Box2dMm& box) -> bool {
            std::array<double, 4> arr{};
            if (!ReadDoubleArray(ap.at(key), arr, error_out, key)) return false;
            // Box2dMm wire array is [min_x, max_x, min_y, max_y] across baseline_generator & legacy_convert.
            box = Box2dMm{arr[0], arr[1], arr[2], arr[3]};
            return true;
          };
          if (!read_box("readout", ch.apertures.readout) ||
              !read_box("fiducial", ch.apertures.fiducial) ||
              !read_box("calib_core", ch.apertures.calib_core)) {
            return false;
          }
        }
        for (const auto& vj : ch_j.at("views").array_range()) {
          PlanarViewGeom v{};
          v.view_id = vj.at("view_id").as_string();
          v.kind = vj.at("kind").as_string();
          v.z_offset_mm = vj.at("z_offset_mm").as_double();
          v.angle_deg = vj.at("angle_deg").as_double();
          v.n_channels = static_cast<std::uint32_t>(vj.at("n_channels").as_integer<std::uint64_t>());
          v.pitch_mm = vj.at("pitch_mm").as_double();
          v.offset_mm = vj.at("offset_mm").as_double();
          ch.views.push_back(std::move(v));
        }
        obj->chambers.push_back(std::move(ch));
      }
      out = std::move(obj);
      return true;
    } catch (const std::exception& ex) {
      error_out = std::string("planar.geometry Compile failed: ") + ex.what();
      return false;
    }
  }

  bool Decompile(const void* compiled_payload,
                 const ConditionMeta& meta,
                 ConditionDocument& out,
                 std::string& error_out) const override {
    if (compiled_payload == nullptr) {
      error_out = "null PlanarGeometry payload";
      return false;
    }
    const auto* g = static_cast<const PlanarGeometry*>(compiled_payload);
    jsoncons::ojson p(jsoncons::json_object_arg);
    p.insert_or_assign("frame_id", g->frame_id);
    jsoncons::ojson chs(jsoncons::json_array_arg);
    for (const auto& ch : g->chambers) {
      jsoncons::ojson cj(jsoncons::json_object_arg);
      cj.insert_or_assign("chamber_id", ch.chamber_id);
      cj.insert_or_assign("z_center_mm", ch.z_center_mm);
      cj.insert_or_assign("drift_gap_mm", ch.drift_gap_mm);
      if (ch.x_over_x0.has_value()) cj.insert_or_assign("x_over_x0", *ch.x_over_x0);
      auto box_arr = [](const Box2dMm& b) {
        return ToOjsonArray(std::array<double, 4>{{b.min_x_mm, b.max_x_mm, b.min_y_mm, b.max_y_mm}});
      };
      jsoncons::ojson ap(jsoncons::json_object_arg);
      ap.insert_or_assign("readout", box_arr(ch.apertures.readout));
      ap.insert_or_assign("fiducial", box_arr(ch.apertures.fiducial));
      ap.insert_or_assign("calib_core", box_arr(ch.apertures.calib_core));
      cj.insert_or_assign("apertures", std::move(ap));

      jsoncons::ojson vs(jsoncons::json_array_arg);
      for (const auto& v : ch.views) {
        jsoncons::ojson vj(jsoncons::json_object_arg);
        vj.insert_or_assign("view_id", v.view_id);
        vj.insert_or_assign("kind", v.kind);
        vj.insert_or_assign("z_offset_mm", v.z_offset_mm);
        vj.insert_or_assign("angle_deg", v.angle_deg);
        vj.insert_or_assign("n_channels", v.n_channels);
        vj.insert_or_assign("pitch_mm", v.pitch_mm);
        vj.insert_or_assign("offset_mm", v.offset_mm);
        vs.push_back(std::move(vj));
      }
      cj.insert_or_assign("views", std::move(vs));
      chs.push_back(std::move(cj));
    }
    p.insert_or_assign("chambers", std::move(chs));
    std::string raw;
    p.dump(raw);
    return ConditionDocument::FromJsonTreeString(
        PlanarGeometry::kTypeId, "planar.geometry.v1", meta, std::nullopt, raw, out, error_out);
  }

  bool Interpolate(const void*, const void*, double, CompiledPayloadPtr&,
                   std::string& error_out) const override {
    error_out = "planar.geometry does not support interpolation";
    return false;
  }

  bool SummarizePayload(const ConditionDocument& doc,
                        ConditionSummary& out,
                        std::string& error_out) const override {
    CompiledPayloadPtr p;
    if (!Compile(doc, p, error_out)) return false;
    const auto* g = static_cast<const PlanarGeometry*>(p.get());
    std::size_t view_cnt = 0U;
    for (const auto& c : g->chambers) view_cnt += c.views.size();
    return SummarizeCommon(doc,
                           "Planar geometry (" + std::to_string(g->chambers.size()) + " chambers, " +
                               std::to_string(view_cnt) + " views)",
                           "{\"chamber_count\":" + std::to_string(g->chambers.size()) + "}", out,
                           error_out);
  }

  bool DiffPayloads(const ConditionDocument& lhs,
                    const ConditionDocument& rhs,
                    const DiffQueryOpts& opts,
                    ConditionDiffResult& out,
                    std::string& error_out) const override {
    return DiffJsonPayloadsCommon(lhs, rhs, opts, out, error_out);
  }

 private:
  ConditionTypeTraits traits_{};
};

// ============================================================================
// 7. planar.channel_map (ArrowTable)
// ============================================================================
class PlanarChannelMapCodec final : public IConditionCodec {
 public:
  PlanarChannelMapCodec() {
    traits_.condition_type = PlanarChannelMap::kTypeId;
    traits_.schema_version = "v1";
    traits_.lifecycle_class = ConditionLifecycleClass::kStaticBaseline;
    traits_.upgrade_class = ConditionUpgradeClass::kIdleInterlocked;
    traits_.repr_kind = ConditionReprKind::kArrowTable;
    traits_.supports_interp = false;
    traits_.interp_semantics = InterpSemantics::kDiscreteStep;
    traits_.epoch_dependencies = {PlanarGeometry::kTypeId};
    traits_.schema_json = LoadSchemaString("v1/planar.channel_map.v1.schema.json");
  }

  const ConditionTypeTraits& Traits() const noexcept override { return traits_; }

  bool Validate(const ConditionDocument& doc, std::string& error_out) const override {
    if (!ValidateCommon(doc, PlanarChannelMap::kTypeId, ConditionReprKind::kArrowTable, error_out)) {
      return false;
    }
    CompiledPayloadPtr dummy;
    return Compile(doc, dummy, error_out);
  }

  bool Compile(const ConditionDocument& doc,
               CompiledPayloadPtr& out,
               std::string& error_out) const override {
    std::string params_json;
    if (!doc.ExportParamsJsonString(params_json, error_out)) return false;

    ArrowSchema raw_schema{};
    ArrowArray raw_array{};
    if (!doc.ExportArrowCData(&raw_schema, &raw_array, error_out)) return false;
    nanoarrow::UniqueSchema schema;
    nanoarrow::UniqueArray array;
    ArrowSchemaMove(&raw_schema, schema.get());
    ArrowArrayMove(&raw_array, array.get());

    nanoarrow::UniqueArrayView view;
    ArrowError err{};
    if (ArrowArrayViewInitFromSchema(view.get(), schema.get(), &err) != NANOARROW_OK ||
        ArrowArrayViewSetArray(view.get(), array.get(), &err) != NANOARROW_OK) {
      error_out = std::string("planar.channel_map ArrowView failed: ") + ArrowErrorMessage(&err);
      return false;
    }

    auto find_col = [&](std::string_view name) -> int {
      for (int64_t i = 0; i < schema->n_children; ++i) {
        if (schema->children[i]->name != nullptr && schema->children[i]->name == name) {
          return static_cast<int>(i);
        }
      }
      return -1;
    };
    const int c_adm = find_col("adm");
    const int c_chip = find_col("chip");
    const int c_ch = find_col("ch");
    const int c_mux = find_col("mux_idx");
    const int c_conn = find_col("connected");
    const int c_chm = find_col("chamber");
    const int c_view = find_col("view");
    const int c_cidx = find_col("channel_idx");
    if (c_adm < 0 || c_chip < 0 || c_ch < 0 || c_mux < 0 || c_conn < 0 || c_chm < 0 ||
        c_view < 0 || c_cidx < 0) {
      error_out = "planar.channel_map missing required Arrow columns";
      return false;
    }

    try {
      const auto j = jsoncons::ojson::parse(params_json);
      auto obj = std::make_shared<PlanarChannelMap>();
      obj->adm_count = static_cast<std::uint32_t>(j.at("adm_count").as_integer<std::uint64_t>());
      for (const auto& x : j.at("chips_per_adm_list").array_range()) {
        obj->chips_per_adm_list.push_back(static_cast<std::uint32_t>(x.as_integer<std::uint64_t>()));
      }
      obj->channels_per_chip =
          static_cast<std::uint32_t>(j.at("channels_per_chip").as_integer<std::uint64_t>());
      for (const auto& x : j.at("adc_fc_per_lsb").array_range()) {
        obj->adc_fc_per_lsb.push_back(x.as_double());
      }
      if (obj->chips_per_adm_list.size() != obj->adm_count ||
          obj->adc_fc_per_lsb.size() != obj->adm_count) {
        error_out = "planar.channel_map chips_per_adm_list/adc_fc_per_lsb size != adm_count";
        return false;
      }

      obj->entries.reserve(static_cast<std::size_t>(array->length));
      for (int64_t r = 0; r < array->length; ++r) {
        PlanarChannelMapEntry e{};
        e.adm = static_cast<std::uint8_t>(ArrowArrayViewGetUIntUnsafe(view.get()->children[c_adm], r));
        e.chip = static_cast<std::uint8_t>(ArrowArrayViewGetUIntUnsafe(view.get()->children[c_chip], r));
        e.ch = static_cast<std::uint8_t>(ArrowArrayViewGetUIntUnsafe(view.get()->children[c_ch], r));
        e.mux_idx = static_cast<std::uint8_t>(ArrowArrayViewGetUIntUnsafe(view.get()->children[c_mux], r));
        e.connected = ArrowArrayViewGetIntUnsafe(view.get()->children[c_conn], r) != 0;
        e.chamber = static_cast<std::int16_t>(ArrowArrayViewGetIntUnsafe(view.get()->children[c_chm], r));
        const ArrowStringView sv = ArrowArrayViewGetStringUnsafe(view.get()->children[c_view], r);
        e.view.assign(sv.data != nullptr ? sv.data : "",
                      static_cast<std::size_t>(std::max<int64_t>(0, sv.size_bytes)));
        e.channel_idx = static_cast<std::int32_t>(ArrowArrayViewGetIntUnsafe(view.get()->children[c_cidx], r));
        obj->entries.push_back(std::move(e));
      }
      out = std::move(obj);
      return true;
    } catch (const std::exception& ex) {
      error_out = std::string("planar.channel_map Compile failed: ") + ex.what();
      return false;
    }
  }

  bool Decompile(const void* compiled_payload,
                 const ConditionMeta& meta,
                 ConditionDocument& out,
                 std::string& error_out) const override {
    if (compiled_payload == nullptr) {
      error_out = "null PlanarChannelMap payload";
      return false;
    }
    const auto* cm = static_cast<const PlanarChannelMap*>(compiled_payload);

    nanoarrow::UniqueSchema schema;
    ArrowSchemaInit(schema.get());
    if (ArrowSchemaSetTypeStruct(schema.get(), 8) != NANOARROW_OK) {
      error_out = "ArrowSchemaSetTypeStruct failed";
      return false;
    }
    struct ColDef {
      const char* name;
      ArrowType type;
    };
    static constexpr ColDef kCols[8] = {
        {"adm", NANOARROW_TYPE_UINT8},      {"chip", NANOARROW_TYPE_UINT8},
        {"ch", NANOARROW_TYPE_UINT8},       {"mux_idx", NANOARROW_TYPE_UINT8},
        {"connected", NANOARROW_TYPE_BOOL}, {"chamber", NANOARROW_TYPE_INT16},
        {"view", NANOARROW_TYPE_STRING},    {"channel_idx", NANOARROW_TYPE_INT32},
    };
    for (int i = 0; i < 8; ++i) {
      if (ArrowSchemaSetType(schema->children[i], kCols[i].type) != NANOARROW_OK ||
          ArrowSchemaSetName(schema->children[i], kCols[i].name) != NANOARROW_OK) {
        error_out = "failed setting channel_map column schema";
        return false;
      }
      schema->children[i]->flags &= ~ARROW_FLAG_NULLABLE;
    }

    nanoarrow::UniqueArray array;
    ArrowError err{};
    if (ArrowArrayInitFromSchema(array.get(), schema.get(), &err) != NANOARROW_OK ||
        ArrowArrayStartAppending(array.get()) != NANOARROW_OK) {
      error_out = std::string("ArrowArray init failed: ") + ArrowErrorMessage(&err);
      return false;
    }
    for (const auto& e : cm->entries) {
      if (ArrowArrayAppendUInt(array->children[0], e.adm) != NANOARROW_OK ||
          ArrowArrayAppendUInt(array->children[1], e.chip) != NANOARROW_OK ||
          ArrowArrayAppendUInt(array->children[2], e.ch) != NANOARROW_OK ||
          ArrowArrayAppendUInt(array->children[3], e.mux_idx) != NANOARROW_OK ||
          ArrowArrayAppendInt(array->children[4], e.connected ? 1 : 0) != NANOARROW_OK ||
          ArrowArrayAppendInt(array->children[5], e.chamber) != NANOARROW_OK ||
          ArrowArrayAppendString(
              array->children[6],
              ArrowStringView{e.view.data(), static_cast<int64_t>(e.view.size())}) !=
              NANOARROW_OK ||
          ArrowArrayAppendInt(array->children[7], e.channel_idx) != NANOARROW_OK ||
          ArrowArrayFinishElement(array.get()) != NANOARROW_OK) {
        error_out = "ArrowArray append failed in channel_map Decompile";
        return false;
      }
    }
    if (ArrowArrayFinishBuildingDefault(array.get(), &err) != NANOARROW_OK) {
      error_out = std::string("ArrowArray finish failed: ") + ArrowErrorMessage(&err);
      return false;
    }

    jsoncons::ojson p(jsoncons::json_object_arg);
    p.insert_or_assign("adm_count", cm->adm_count);
    jsoncons::ojson cpa(jsoncons::json_array_arg);
    for (auto x : cm->chips_per_adm_list) cpa.push_back(x);
    p.insert_or_assign("chips_per_adm_list", std::move(cpa));
    p.insert_or_assign("channels_per_chip", cm->channels_per_chip);
    jsoncons::ojson fcl(jsoncons::json_array_arg);
    for (double x : cm->adc_fc_per_lsb) fcl.push_back(x);
    p.insert_or_assign("adc_fc_per_lsb", std::move(fcl));
    std::string params_raw;
    p.dump(params_raw);

    return ConditionDocument::FromArrowCData(
        PlanarChannelMap::kTypeId, "planar.channel_map.v1", meta, std::nullopt, params_raw,
        schema.get(), array.get(), out, error_out);
  }

  bool Interpolate(const void*, const void*, double, CompiledPayloadPtr&,
                   std::string& error_out) const override {
    error_out = "planar.channel_map does not support interpolation";
    return false;
  }

  bool SummarizePayload(const ConditionDocument& doc,
                        ConditionSummary& out,
                        std::string& error_out) const override {
    const std::size_t rows = doc.ArrowRowCount();
    return SummarizeCommon(doc,
                           "Channel map (" + std::to_string(rows) + " entries)",
                           "{\"row_count\":" + std::to_string(rows) + "}", out, error_out);
  }

  bool DiffPayloads(const ConditionDocument& lhs,
                    const ConditionDocument& rhs,
                    const DiffQueryOpts& opts,
                    ConditionDiffResult& out,
                    std::string& error_out) const override {
    out = ConditionDiffResult{};
    out.condition_type = PlanarChannelMap::kTypeId;
    if (!lhs.ComputeParamsCanonicalSha256(out.lhs_sha256, error_out) ||
        !rhs.ComputeParamsCanonicalSha256(out.rhs_sha256, error_out)) {
      return false;
    }
    out.calibration_diff_json = ComputeCalibDiffJson(lhs, rhs);

    CompiledPayloadPtr lp, rp;
    if (!Compile(lhs, lp, error_out) || !Compile(rhs, rp, error_out)) return false;
    const auto* a = static_cast<const PlanarChannelMap*>(lp.get());
    const auto* b = static_cast<const PlanarChannelMap*>(rp.get());

    using Key = std::tuple<std::uint8_t, std::uint8_t, std::uint8_t, std::uint8_t>;
    std::map<Key, const PlanarChannelMapEntry*> ma, mb;
    for (const auto& e : a->entries) ma[{e.adm, e.chip, e.ch, e.mux_idx}] = &e;
    for (const auto& e : b->entries) mb[{e.adm, e.chip, e.ch, e.mux_idx}] = &e;

    std::vector<DiffChangeEntry> all;
    for (const auto& kv : ma) {
      const auto* ea = kv.second;
      const auto itb = mb.find(kv.first);
      const std::string kstr = std::to_string(ea->adm) + ":" + std::to_string(ea->chip) + ":" +
                               std::to_string(ea->ch) + ":" + std::to_string(ea->mux_idx);
      if (itb == mb.end()) {
        if ((!opts.chamber.has_value() || ea->chamber == *opts.chamber) &&
            (opts.view.empty() || ea->view == opts.view)) {
          all.push_back(DiffChangeEntry{kstr, "row", "present", "<missing>", 0.0, false});
        }
        continue;
      }
      const auto* eb = itb->second;
      if (opts.chamber.has_value() && ea->chamber != *opts.chamber && eb->chamber != *opts.chamber) {
        continue;
      }
      if (!opts.view.empty() && ea->view != opts.view && eb->view != opts.view) {
        continue;
      }
      if (ea->connected != eb->connected || ea->chamber != eb->chamber || ea->view != eb->view ||
          ea->channel_idx != eb->channel_idx) {
        auto fmt = [](const PlanarChannelMapEntry* e) {
          return (e->connected ? "1:" : "0:") + std::to_string(e->chamber) + ":" + e->view + ":" +
                 std::to_string(e->channel_idx);
        };
        all.push_back(DiffChangeEntry{kstr, "mapping", fmt(ea), fmt(eb), 0.0, false});
      }
    }
    for (const auto& kv : mb) {
      if (ma.find(kv.first) == ma.end()) {
        const auto* eb = kv.second;
        if ((!opts.chamber.has_value() || eb->chamber == *opts.chamber) &&
            (opts.view.empty() || eb->view == opts.view)) {
          const std::string kstr = std::to_string(eb->adm) + ":" + std::to_string(eb->chip) + ":" +
                                   std::to_string(eb->ch) + ":" + std::to_string(eb->mux_idx);
          all.push_back(DiffChangeEntry{kstr, "row", "<missing>", "present", 0.0, false});
        }
      }
    }

    out.total_changes = all.size();
    const std::size_t limit = std::min(opts.limit, DiffQueryOpts::kMaxDiffRows);
    const std::size_t start = std::min(opts.offset, all.size());
    const std::size_t end = std::min(all.size(), start + limit);
    out.truncated = end < all.size();
    for (std::size_t i = start; i < end; ++i) out.rows.push_back(std::move(all[i]));
    out.summary_json = "{\"total_changes\":" + std::to_string(out.total_changes) + "}";
    return true;
  }

 private:
  ConditionTypeTraits traits_{};
};

// ============================================================================
// 8. planar.trigger_logic
// ============================================================================
class PlanarTriggerLogicCodec final : public IConditionCodec {
 public:
  PlanarTriggerLogicCodec() {
    traits_.condition_type = PlanarTriggerLogic::kTypeId;
    traits_.schema_version = "v1";
    traits_.lifecycle_class = ConditionLifecycleClass::kStaticBaseline;
    traits_.upgrade_class = ConditionUpgradeClass::kIdleInterlocked;
    traits_.repr_kind = ConditionReprKind::kJsonTree;
    traits_.supports_interp = false;
    traits_.interp_semantics = InterpSemantics::kDiscreteStep;
    traits_.epoch_dependencies = {PlanarGeometry::kTypeId};
    traits_.schema_json = LoadSchemaString("v1/planar.trigger_logic.v1.schema.json");
  }

  const ConditionTypeTraits& Traits() const noexcept override { return traits_; }

  bool Validate(const ConditionDocument& doc, std::string& error_out) const override {
    if (!ValidateCommon(doc, PlanarTriggerLogic::kTypeId, ConditionReprKind::kJsonTree, error_out)) {
      return false;
    }
    CompiledPayloadPtr dummy;
    return Compile(doc, dummy, error_out);
  }

  bool Compile(const ConditionDocument& doc,
               CompiledPayloadPtr& out,
               std::string& error_out) const override {
    std::string params_json;
    if (!doc.ExportParamsJsonString(params_json, error_out)) return false;
    try {
      const auto j = jsoncons::ojson::parse(params_json);
      auto obj = std::make_shared<PlanarTriggerLogic>();
      obj->trigger_chambers_min =
          static_cast<std::uint32_t>(j.at("trigger_chambers_min").as_integer<std::uint64_t>());
      obj->fired_strips_min =
          static_cast<std::uint32_t>(j.at("fired_strips_min").as_integer<std::uint64_t>());
      obj->window_ticks =
          static_cast<std::uint32_t>(j.at("window_ticks").as_integer<std::uint64_t>());
      obj->deadtime_ticks =
          static_cast<std::uint32_t>(j.at("deadtime_ticks").as_integer<std::uint64_t>());
      out = std::move(obj);
      return true;
    } catch (const std::exception& ex) {
      error_out = std::string("planar.trigger_logic Compile failed: ") + ex.what();
      return false;
    }
  }

  bool Decompile(const void* compiled_payload,
                 const ConditionMeta& meta,
                 ConditionDocument& out,
                 std::string& error_out) const override {
    if (compiled_payload == nullptr) {
      error_out = "null PlanarTriggerLogic payload";
      return false;
    }
    const auto* v = static_cast<const PlanarTriggerLogic*>(compiled_payload);
    jsoncons::ojson p(jsoncons::json_object_arg);
    p.insert_or_assign("trigger_chambers_min", v->trigger_chambers_min);
    p.insert_or_assign("fired_strips_min", v->fired_strips_min);
    p.insert_or_assign("window_ticks", v->window_ticks);
    p.insert_or_assign("deadtime_ticks", v->deadtime_ticks);
    std::string raw;
    p.dump(raw);
    return ConditionDocument::FromJsonTreeString(
        PlanarTriggerLogic::kTypeId, "planar.trigger_logic.v1", meta, std::nullopt, raw, out,
        error_out);
  }

  bool Interpolate(const void*, const void*, double, CompiledPayloadPtr&,
                   std::string& error_out) const override {
    error_out = "planar.trigger_logic does not support interpolation";
    return false;
  }

  bool SummarizePayload(const ConditionDocument& doc,
                        ConditionSummary& out,
                        std::string& error_out) const override {
    return SummarizeCommon(doc, "Planar trigger coincidence logic", "{}", out, error_out);
  }

  bool DiffPayloads(const ConditionDocument& lhs,
                    const ConditionDocument& rhs,
                    const DiffQueryOpts& opts,
                    ConditionDiffResult& out,
                    std::string& error_out) const override {
    return DiffJsonPayloadsCommon(lhs, rhs, opts, out, error_out);
  }

 private:
  ConditionTypeTraits traits_{};
};

// ============================================================================
// 9. planar.pedestal (ArrowTable)
// ============================================================================
class PlanarPedestalCodec final : public IConditionCodec {
 public:
  PlanarPedestalCodec() {
    traits_.condition_type = PlanarPedestal::kTypeId;
    traits_.schema_version = "v1";
    traits_.lifecycle_class = ConditionLifecycleClass::kCalibratedEpoch;
    traits_.upgrade_class = ConditionUpgradeClass::kHotOverlay;
    traits_.repr_kind = ConditionReprKind::kArrowTable;
    traits_.supports_interp = true;
    traits_.interp_semantics = InterpSemantics::kPiecewiseLinear;
    traits_.default_max_interp_gap_ns = 86400LL * 1000000000LL;
    traits_.recommended_max_age_s = 604800;
    traits_.epoch_dependencies = {PlanarChannelMap::kTypeId};
    traits_.schema_json = LoadSchemaString("v1/planar.pedestal.v1.schema.json");
  }

  const ConditionTypeTraits& Traits() const noexcept override { return traits_; }

  bool Validate(const ConditionDocument& doc, std::string& error_out) const override {
    if (!ValidateCommon(doc, PlanarPedestal::kTypeId, ConditionReprKind::kArrowTable, error_out)) {
      return false;
    }
    CompiledPayloadPtr dummy;
    return Compile(doc, dummy, error_out);
  }

  bool Compile(const ConditionDocument& doc,
               CompiledPayloadPtr& out,
               std::string& error_out) const override {
    std::string params_json;
    if (!doc.ExportParamsJsonString(params_json, error_out)) return false;

    ArrowSchema raw_schema{};
    ArrowArray raw_array{};
    if (!doc.ExportArrowCData(&raw_schema, &raw_array, error_out)) return false;
    nanoarrow::UniqueSchema schema;
    nanoarrow::UniqueArray array;
    ArrowSchemaMove(&raw_schema, schema.get());
    ArrowArrayMove(&raw_array, array.get());

    nanoarrow::UniqueArrayView view;
    ArrowError err{};
    if (ArrowArrayViewInitFromSchema(view.get(), schema.get(), &err) != NANOARROW_OK ||
        ArrowArrayViewSetArray(view.get(), array.get(), &err) != NANOARROW_OK) {
      error_out = std::string("planar.pedestal ArrowView failed: ") + ArrowErrorMessage(&err);
      return false;
    }

    auto find_col = [&](std::string_view name) -> int {
      for (int64_t i = 0; i < schema->n_children; ++i) {
        if (schema->children[i]->name != nullptr && schema->children[i]->name == name) {
          return static_cast<int>(i);
        }
      }
      return -1;
    };
    const int c_adm = find_col("adm");
    const int c_chip = find_col("chip");
    const int c_ch = find_col("ch");
    const int c_mean = find_col("mean_adc");
    const int c_sigma = find_col("sigma_adc");
    const int c_stat = find_col("status");
    if (c_adm < 0 || c_chip < 0 || c_ch < 0 || c_mean < 0 || c_sigma < 0 || c_stat < 0) {
      error_out = "planar.pedestal missing required Arrow columns";
      return false;
    }

    ArrowSchemaView st_view{};
    if (ArrowSchemaViewInit(&st_view, schema->children[c_stat], &err) != NANOARROW_OK) {
      error_out = "planar.pedestal status schema init failed";
      return false;
    }
    const bool status_is_str =
        (st_view.type == NANOARROW_TYPE_STRING || st_view.type == NANOARROW_TYPE_LARGE_STRING);

    try {
      const auto j = jsoncons::ojson::parse(params_json);
      auto obj = std::make_shared<PlanarPedestal>();
      if (j.contains("polarity") && j["polarity"].is_string()) {
        obj->polarity = j["polarity"].as_string();
      }
      obj->entries.reserve(static_cast<std::size_t>(array->length));
      for (int64_t r = 0; r < array->length; ++r) {
        PlanarPedestalEntry e{};
        e.adm = static_cast<std::uint8_t>(ArrowArrayViewGetUIntUnsafe(view.get()->children[c_adm], r));
        e.chip = static_cast<std::uint8_t>(ArrowArrayViewGetUIntUnsafe(view.get()->children[c_chip], r));
        e.ch = static_cast<std::uint8_t>(ArrowArrayViewGetUIntUnsafe(view.get()->children[c_ch], r));
        e.mean_adc = ArrowArrayViewGetDoubleUnsafe(view.get()->children[c_mean], r);
        e.sigma_adc = ArrowArrayViewGetDoubleUnsafe(view.get()->children[c_sigma], r);
        if (status_is_str) {
          const ArrowStringView sv = ArrowArrayViewGetStringUnsafe(view.get()->children[c_stat], r);
          e.status.assign(sv.data != nullptr ? sv.data : "",
                          static_cast<std::size_t>(std::max<int64_t>(0, sv.size_bytes)));
        } else {
          const auto code = ArrowArrayViewGetIntUnsafe(view.get()->children[c_stat], r);
          e.status = (code == 0) ? "ok" : std::to_string(code);
        }
        obj->entries.push_back(std::move(e));
      }
      out = std::move(obj);
      return true;
    } catch (const std::exception& ex) {
      error_out = std::string("planar.pedestal Compile failed: ") + ex.what();
      return false;
    }
  }

  bool Decompile(const void* compiled_payload,
                 const ConditionMeta& meta,
                 ConditionDocument& out,
                 std::string& error_out) const override {
    if (compiled_payload == nullptr) {
      error_out = "null PlanarPedestal payload";
      return false;
    }
    const auto* ped = static_cast<const PlanarPedestal*>(compiled_payload);

    nanoarrow::UniqueSchema schema;
    ArrowSchemaInit(schema.get());
    if (ArrowSchemaSetTypeStruct(schema.get(), 6) != NANOARROW_OK) {
      error_out = "ArrowSchemaSetTypeStruct failed";
      return false;
    }
    struct ColDef {
      const char* name;
      ArrowType type;
    };
    static constexpr ColDef kCols[6] = {
        {"adm", NANOARROW_TYPE_UINT8},       {"chip", NANOARROW_TYPE_UINT8},
        {"ch", NANOARROW_TYPE_UINT8},        {"mean_adc", NANOARROW_TYPE_DOUBLE},
        {"sigma_adc", NANOARROW_TYPE_DOUBLE},{"status", NANOARROW_TYPE_STRING},
    };
    for (int i = 0; i < 6; ++i) {
      if (ArrowSchemaSetType(schema->children[i], kCols[i].type) != NANOARROW_OK ||
          ArrowSchemaSetName(schema->children[i], kCols[i].name) != NANOARROW_OK) {
        error_out = "failed setting pedestal column schema";
        return false;
      }
      schema->children[i]->flags &= ~ARROW_FLAG_NULLABLE;
    }

    nanoarrow::UniqueArray array;
    ArrowError err{};
    if (ArrowArrayInitFromSchema(array.get(), schema.get(), &err) != NANOARROW_OK ||
        ArrowArrayStartAppending(array.get()) != NANOARROW_OK) {
      error_out = std::string("ArrowArray init failed: ") + ArrowErrorMessage(&err);
      return false;
    }
    for (const auto& e : ped->entries) {
      if (ArrowArrayAppendUInt(array->children[0], e.adm) != NANOARROW_OK ||
          ArrowArrayAppendUInt(array->children[1], e.chip) != NANOARROW_OK ||
          ArrowArrayAppendUInt(array->children[2], e.ch) != NANOARROW_OK ||
          ArrowArrayAppendDouble(array->children[3], e.mean_adc) != NANOARROW_OK ||
          ArrowArrayAppendDouble(array->children[4], e.sigma_adc) != NANOARROW_OK ||
          ArrowArrayAppendString(
              array->children[5],
              ArrowStringView{e.status.data(), static_cast<int64_t>(e.status.size())}) !=
              NANOARROW_OK ||
          ArrowArrayFinishElement(array.get()) != NANOARROW_OK) {
        error_out = "ArrowArray append failed in pedestal Decompile";
        return false;
      }
    }
    if (ArrowArrayFinishBuildingDefault(array.get(), &err) != NANOARROW_OK) {
      error_out = std::string("ArrowArray finish failed: ") + ArrowErrorMessage(&err);
      return false;
    }

    jsoncons::ojson p(jsoncons::json_object_arg);
    if (!ped->polarity.empty()) p.insert_or_assign("polarity", ped->polarity);
    std::string params_raw;
    p.dump(params_raw);

    return ConditionDocument::FromArrowCData(
        PlanarPedestal::kTypeId, "planar.pedestal.v1", meta, std::nullopt, params_raw,
        schema.get(), array.get(), out, error_out);
  }

  bool Interpolate(const void* lhs_compiled,
                   const void* rhs_compiled,
                   double alpha,
                   CompiledPayloadPtr& out,
                   std::string& error_out) const override {
    if (lhs_compiled == nullptr || rhs_compiled == nullptr) {
      error_out = "null input to planar.pedestal Interpolate";
      return false;
    }
    alpha = std::clamp(alpha, 0.0, 1.0);
    const auto* a = static_cast<const PlanarPedestal*>(lhs_compiled);
    const auto* b = static_cast<const PlanarPedestal*>(rhs_compiled);
    auto res = std::make_shared<PlanarPedestal>();
    res->polarity = a->polarity.empty() ? b->polarity : a->polarity;
    res->entries.reserve(a->entries.size());
    for (const auto& ea : a->entries) {
      const auto* eb = b->Lookup(ea.adm, ea.chip, ea.ch);
      if (eb == nullptr) {
        res->entries.push_back(ea);
      } else {
        PlanarPedestalEntry merged = ea;
        merged.mean_adc = ea.mean_adc + alpha * (eb->mean_adc - ea.mean_adc);
        merged.sigma_adc = ea.sigma_adc + alpha * (eb->sigma_adc - ea.sigma_adc);
        merged.status =
            (PedestalStatusSeverity(eb->status) > PedestalStatusSeverity(ea.status))
                ? eb->status
                : ea.status;
        res->entries.push_back(std::move(merged));
      }
    }
    out = std::move(res);
    return true;
  }

  bool DiscreteStateEqual(const void* lhs_compiled,
                          const void* rhs_compiled) const noexcept override {
    if (lhs_compiled == nullptr || rhs_compiled == nullptr) return false;
    const auto* a = static_cast<const PlanarPedestal*>(lhs_compiled);
    const auto* b = static_cast<const PlanarPedestal*>(rhs_compiled);
    return a->polarity == b->polarity;
  }

  bool SummarizePayload(const ConditionDocument& doc,
                        ConditionSummary& out,
                        std::string& error_out) const override {
    const std::size_t rows = doc.ArrowRowCount();
    return SummarizeCommon(doc, "Pedestal table (" + std::to_string(rows) + " channels)",
                           "{\"row_count\":" + std::to_string(rows) + "}", out, error_out);
  }

  bool DiffPayloads(const ConditionDocument& lhs,
                    const ConditionDocument& rhs,
                    const DiffQueryOpts& opts,
                    ConditionDiffResult& out,
                    std::string& error_out) const override {
    out = ConditionDiffResult{};
    out.condition_type = PlanarPedestal::kTypeId;
    if (!lhs.ComputeParamsCanonicalSha256(out.lhs_sha256, error_out) ||
        !rhs.ComputeParamsCanonicalSha256(out.rhs_sha256, error_out)) {
      return false;
    }
    out.calibration_diff_json = ComputeCalibDiffJson(lhs, rhs);

    // Direct ArrowArrayView diff without JSON row materialization.
    ArrowSchema l_raw_s{}, r_raw_s{};
    ArrowArray l_raw_a{}, r_raw_a{};
    if (!lhs.ExportArrowCData(&l_raw_s, &l_raw_a, error_out) ||
        !rhs.ExportArrowCData(&r_raw_s, &r_raw_a, error_out)) {
      return false;
    }
    nanoarrow::UniqueSchema ls, rs;
    nanoarrow::UniqueArray la, ra;
    ArrowSchemaMove(&l_raw_s, ls.get());
    ArrowArrayMove(&l_raw_a, la.get());
    ArrowSchemaMove(&r_raw_s, rs.get());
    ArrowArrayMove(&r_raw_a, ra.get());

    nanoarrow::UniqueArrayView lv, rv;
    ArrowError err{};
    if (ArrowArrayViewInitFromSchema(lv.get(), ls.get(), &err) != NANOARROW_OK ||
        ArrowArrayViewSetArray(lv.get(), la.get(), &err) != NANOARROW_OK ||
        ArrowArrayViewInitFromSchema(rv.get(), rs.get(), &err) != NANOARROW_OK ||
        ArrowArrayViewSetArray(rv.get(), ra.get(), &err) != NANOARROW_OK) {
      error_out = std::string("ArrowArrayView diff init failed: ") + ArrowErrorMessage(&err);
      return false;
    }

    using Key = std::tuple<std::uint8_t, std::uint8_t, std::uint8_t>;
    std::map<Key, int64_t> lmap, rmap;
    for (int64_t r = 0; r < la->length; ++r) {
      lmap[{static_cast<std::uint8_t>(ArrowArrayViewGetUIntUnsafe(lv.get()->children[0], r)),
            static_cast<std::uint8_t>(ArrowArrayViewGetUIntUnsafe(lv.get()->children[1], r)),
            static_cast<std::uint8_t>(ArrowArrayViewGetUIntUnsafe(lv.get()->children[2], r))}] = r;
    }
    for (int64_t r = 0; r < ra->length; ++r) {
      rmap[{static_cast<std::uint8_t>(ArrowArrayViewGetUIntUnsafe(rv.get()->children[0], r)),
            static_cast<std::uint8_t>(ArrowArrayViewGetUIntUnsafe(rv.get()->children[1], r)),
            static_cast<std::uint8_t>(ArrowArrayViewGetUIntUnsafe(rv.get()->children[2], r))}] = r;
    }

    std::vector<DiffChangeEntry> all;
    for (const auto& kv : lmap) {
      const std::string kstr = std::to_string(std::get<0>(kv.first)) + ":" +
                               std::to_string(std::get<1>(kv.first)) + ":" +
                               std::to_string(std::get<2>(kv.first));
      const auto it = rmap.find(kv.first);
      if (it == rmap.end()) {
        all.push_back(DiffChangeEntry{kstr, "row", "present", "<missing>", 0.0, false});
        continue;
      }
      const int64_t lr = kv.second;
      const int64_t rr = it->second;
      const double lm = ArrowArrayViewGetDoubleUnsafe(lv.get()->children[3], lr);
      const double rm = ArrowArrayViewGetDoubleUnsafe(rv.get()->children[3], rr);
      if (std::abs(rm - lm) > opts.numeric_epsilon) {
        all.push_back(DiffChangeEntry{kstr, "mean_adc", std::to_string(lm), std::to_string(rm),
                                      rm - lm, true});
      }
      const double lsig = ArrowArrayViewGetDoubleUnsafe(lv.get()->children[4], lr);
      const double rsig = ArrowArrayViewGetDoubleUnsafe(rv.get()->children[4], rr);
      if (std::abs(rsig - lsig) > opts.numeric_epsilon) {
        all.push_back(DiffChangeEntry{kstr, "sigma_adc", std::to_string(lsig),
                                      std::to_string(rsig), rsig - lsig, true});
      }
      const auto lst = ArrowArrayViewGetStringUnsafe(lv.get()->children[5], lr);
      const auto rst = ArrowArrayViewGetStringUnsafe(rv.get()->children[5], rr);
      const std::string_view lsv(lst.data != nullptr ? lst.data : "",
                                 static_cast<std::size_t>(std::max<int64_t>(0, lst.size_bytes)));
      const std::string_view rsv(rst.data != nullptr ? rst.data : "",
                                 static_cast<std::size_t>(std::max<int64_t>(0, rst.size_bytes)));
      if (lsv != rsv) {
        all.push_back(DiffChangeEntry{kstr, "status", std::string(lsv), std::string(rsv), 0.0,
                                      false});
      }
    }
    for (const auto& kv : rmap) {
      if (lmap.find(kv.first) == lmap.end()) {
        const std::string kstr = std::to_string(std::get<0>(kv.first)) + ":" +
                                 std::to_string(std::get<1>(kv.first)) + ":" +
                                 std::to_string(std::get<2>(kv.first));
        all.push_back(DiffChangeEntry{kstr, "row", "<missing>", "present", 0.0, false});
      }
    }

    out.total_changes = all.size();
    const std::size_t limit = std::min(opts.limit, DiffQueryOpts::kMaxDiffRows);
    const std::size_t start = std::min(opts.offset, all.size());
    const std::size_t end = std::min(all.size(), start + limit);
    out.truncated = end < all.size();
    for (std::size_t i = start; i < end; ++i) out.rows.push_back(std::move(all[i]));
    out.summary_json = "{\"total_changes\":" + std::to_string(out.total_changes) + "}";
    return true;
  }

 private:
  ConditionTypeTraits traits_{};
};

// ============================================================================
// 10. planar.trigger_threshold (ArrowTable)
// ============================================================================
class PlanarTriggerThresholdCodec final : public IConditionCodec {
 public:
  PlanarTriggerThresholdCodec() {
    traits_.condition_type = PlanarTriggerThreshold::kTypeId;
    traits_.schema_version = "v1";
    traits_.lifecycle_class = ConditionLifecycleClass::kCalibratedEpoch;
    traits_.upgrade_class = ConditionUpgradeClass::kIdleInterlocked;
    traits_.repr_kind = ConditionReprKind::kArrowTable;
    traits_.supports_interp = false;
    traits_.interp_semantics = InterpSemantics::kDiscreteStep;
    traits_.recommended_max_age_s = 604800;
    traits_.epoch_dependencies = {PlanarChannelMap::kTypeId, PlanarPedestal::kTypeId};
    traits_.schema_json = LoadSchemaString("v1/planar.trigger_threshold.v1.schema.json");
  }

  const ConditionTypeTraits& Traits() const noexcept override { return traits_; }

  bool Validate(const ConditionDocument& doc, std::string& error_out) const override {
    if (!ValidateCommon(doc, PlanarTriggerThreshold::kTypeId, ConditionReprKind::kArrowTable,
                        error_out)) {
      return false;
    }
    CompiledPayloadPtr dummy;
    return Compile(doc, dummy, error_out);
  }

  bool Compile(const ConditionDocument& doc,
               CompiledPayloadPtr& out,
               std::string& error_out) const override {
    ArrowSchema raw_schema{};
    ArrowArray raw_array{};
    if (!doc.ExportArrowCData(&raw_schema, &raw_array, error_out)) return false;
    nanoarrow::UniqueSchema schema;
    nanoarrow::UniqueArray array;
    ArrowSchemaMove(&raw_schema, schema.get());
    ArrowArrayMove(&raw_array, array.get());

    nanoarrow::UniqueArrayView view;
    ArrowError err{};
    if (ArrowArrayViewInitFromSchema(view.get(), schema.get(), &err) != NANOARROW_OK ||
        ArrowArrayViewSetArray(view.get(), array.get(), &err) != NANOARROW_OK) {
      error_out = std::string("planar.trigger_threshold ArrowView failed: ") +
                  ArrowErrorMessage(&err);
      return false;
    }

    auto find_col = [&](std::string_view name) -> int {
      for (int64_t i = 0; i < schema->n_children; ++i) {
        if (schema->children[i]->name != nullptr && schema->children[i]->name == name) {
          return static_cast<int>(i);
        }
      }
      return -1;
    };
    const int c_adm = find_col("adm");
    const int c_chip = find_col("chip");
    const int c_ch = find_col("ch");
    const int c_ped = find_col("pedestal_mean_adc");
    const int c_thr = find_col("threshold_delta_adc");
    const int c_mask = find_col("masked");
    const int c_reason = find_col("mask_reason");
    if (c_adm < 0 || c_chip < 0 || c_ch < 0 || c_ped < 0 || c_thr < 0 || c_mask < 0 ||
        c_reason < 0) {
      error_out = "planar.trigger_threshold missing required Arrow columns";
      return false;
    }

    auto obj = std::make_shared<PlanarTriggerThreshold>();
    obj->entries.reserve(static_cast<std::size_t>(array->length));
    for (int64_t r = 0; r < array->length; ++r) {
      PlanarTriggerThresholdEntry e{};
      e.adm = static_cast<std::uint8_t>(ArrowArrayViewGetUIntUnsafe(view.get()->children[c_adm], r));
      e.chip = static_cast<std::uint8_t>(ArrowArrayViewGetUIntUnsafe(view.get()->children[c_chip], r));
      e.ch = static_cast<std::uint8_t>(ArrowArrayViewGetUIntUnsafe(view.get()->children[c_ch], r));
      e.pedestal_mean_adc = ArrowArrayViewGetDoubleUnsafe(view.get()->children[c_ped], r);
      e.threshold_delta_adc = ArrowArrayViewGetDoubleUnsafe(view.get()->children[c_thr], r);
      e.masked = ArrowArrayViewGetIntUnsafe(view.get()->children[c_mask], r) != 0;
      const auto sv = ArrowArrayViewGetStringUnsafe(view.get()->children[c_reason], r);
      e.mask_reason.assign(sv.data != nullptr ? sv.data : "",
                           static_cast<std::size_t>(std::max<int64_t>(0, sv.size_bytes)));
      obj->entries.push_back(std::move(e));
    }
    out = std::move(obj);
    return true;
  }

  bool Decompile(const void* compiled_payload,
                 const ConditionMeta& meta,
                 ConditionDocument& out,
                 std::string& error_out) const override {
    if (compiled_payload == nullptr) {
      error_out = "null PlanarTriggerThreshold payload";
      return false;
    }
    const auto* thr = static_cast<const PlanarTriggerThreshold*>(compiled_payload);

    nanoarrow::UniqueSchema schema;
    ArrowSchemaInit(schema.get());
    if (ArrowSchemaSetTypeStruct(schema.get(), 7) != NANOARROW_OK) {
      error_out = "ArrowSchemaSetTypeStruct failed";
      return false;
    }
    struct ColDef {
      const char* name;
      ArrowType type;
    };
    static constexpr ColDef kCols[7] = {
        {"adm", NANOARROW_TYPE_UINT8},
        {"chip", NANOARROW_TYPE_UINT8},
        {"ch", NANOARROW_TYPE_UINT8},
        {"pedestal_mean_adc", NANOARROW_TYPE_DOUBLE},
        {"threshold_delta_adc", NANOARROW_TYPE_DOUBLE},
        {"masked", NANOARROW_TYPE_BOOL},
        {"mask_reason", NANOARROW_TYPE_STRING},
    };
    for (int i = 0; i < 7; ++i) {
      if (ArrowSchemaSetType(schema->children[i], kCols[i].type) != NANOARROW_OK ||
          ArrowSchemaSetName(schema->children[i], kCols[i].name) != NANOARROW_OK) {
        error_out = "failed setting trigger_threshold column schema";
        return false;
      }
      schema->children[i]->flags &= ~ARROW_FLAG_NULLABLE;
    }

    nanoarrow::UniqueArray array;
    ArrowError err{};
    if (ArrowArrayInitFromSchema(array.get(), schema.get(), &err) != NANOARROW_OK ||
        ArrowArrayStartAppending(array.get()) != NANOARROW_OK) {
      error_out = std::string("ArrowArray init failed: ") + ArrowErrorMessage(&err);
      return false;
    }
    for (const auto& e : thr->entries) {
      if (ArrowArrayAppendUInt(array->children[0], e.adm) != NANOARROW_OK ||
          ArrowArrayAppendUInt(array->children[1], e.chip) != NANOARROW_OK ||
          ArrowArrayAppendUInt(array->children[2], e.ch) != NANOARROW_OK ||
          ArrowArrayAppendDouble(array->children[3], e.pedestal_mean_adc) != NANOARROW_OK ||
          ArrowArrayAppendDouble(array->children[4], e.threshold_delta_adc) != NANOARROW_OK ||
          ArrowArrayAppendInt(array->children[5], e.masked ? 1 : 0) != NANOARROW_OK ||
          ArrowArrayAppendString(
              array->children[6],
              ArrowStringView{e.mask_reason.data(), static_cast<int64_t>(e.mask_reason.size())}) !=
              NANOARROW_OK ||
          ArrowArrayFinishElement(array.get()) != NANOARROW_OK) {
        error_out = "ArrowArray append failed in trigger_threshold Decompile";
        return false;
      }
    }
    if (ArrowArrayFinishBuildingDefault(array.get(), &err) != NANOARROW_OK) {
      error_out = std::string("ArrowArray finish failed: ") + ArrowErrorMessage(&err);
      return false;
    }

    return ConditionDocument::FromArrowCData(
        PlanarTriggerThreshold::kTypeId, "planar.trigger_threshold.v1", meta, std::nullopt, "{}",
        schema.get(), array.get(), out, error_out);
  }

  bool Interpolate(const void*, const void*, double, CompiledPayloadPtr&,
                   std::string& error_out) const override {
    error_out = "planar.trigger_threshold does not support interpolation";
    return false;
  }

  bool SummarizePayload(const ConditionDocument& doc,
                        ConditionSummary& out,
                        std::string& error_out) const override {
    const std::size_t rows = doc.ArrowRowCount();
    return SummarizeCommon(doc, "Trigger thresholds (" + std::to_string(rows) + " channels)",
                           "{\"row_count\":" + std::to_string(rows) + "}", out, error_out);
  }

  bool DiffPayloads(const ConditionDocument& lhs,
                    const ConditionDocument& rhs,
                    const DiffQueryOpts& opts,
                    ConditionDiffResult& out,
                    std::string& error_out) const override {
    out = ConditionDiffResult{};
    out.condition_type = PlanarTriggerThreshold::kTypeId;
    if (!lhs.ComputeParamsCanonicalSha256(out.lhs_sha256, error_out) ||
        !rhs.ComputeParamsCanonicalSha256(out.rhs_sha256, error_out)) {
      return false;
    }
    out.calibration_diff_json = ComputeCalibDiffJson(lhs, rhs);

    ArrowSchema l_raw_s{}, r_raw_s{};
    ArrowArray l_raw_a{}, r_raw_a{};
    if (!lhs.ExportArrowCData(&l_raw_s, &l_raw_a, error_out) ||
        !rhs.ExportArrowCData(&r_raw_s, &r_raw_a, error_out)) {
      return false;
    }
    nanoarrow::UniqueSchema ls, rs;
    nanoarrow::UniqueArray la, ra;
    ArrowSchemaMove(&l_raw_s, ls.get());
    ArrowArrayMove(&l_raw_a, la.get());
    ArrowSchemaMove(&r_raw_s, rs.get());
    ArrowArrayMove(&r_raw_a, ra.get());

    nanoarrow::UniqueArrayView lv, rv;
    ArrowError err{};
    if (ArrowArrayViewInitFromSchema(lv.get(), ls.get(), &err) != NANOARROW_OK ||
        ArrowArrayViewSetArray(lv.get(), la.get(), &err) != NANOARROW_OK ||
        ArrowArrayViewInitFromSchema(rv.get(), rs.get(), &err) != NANOARROW_OK ||
        ArrowArrayViewSetArray(rv.get(), ra.get(), &err) != NANOARROW_OK) {
      error_out = std::string("ArrowArrayView diff init failed: ") + ArrowErrorMessage(&err);
      return false;
    }

    using Key = std::tuple<std::uint8_t, std::uint8_t, std::uint8_t>;
    std::map<Key, int64_t> lmap, rmap;
    for (int64_t r = 0; r < la->length; ++r) {
      lmap[{static_cast<std::uint8_t>(ArrowArrayViewGetUIntUnsafe(lv.get()->children[0], r)),
            static_cast<std::uint8_t>(ArrowArrayViewGetUIntUnsafe(lv.get()->children[1], r)),
            static_cast<std::uint8_t>(ArrowArrayViewGetUIntUnsafe(lv.get()->children[2], r))}] = r;
    }
    for (int64_t r = 0; r < ra->length; ++r) {
      rmap[{static_cast<std::uint8_t>(ArrowArrayViewGetUIntUnsafe(rv.get()->children[0], r)),
            static_cast<std::uint8_t>(ArrowArrayViewGetUIntUnsafe(rv.get()->children[1], r)),
            static_cast<std::uint8_t>(ArrowArrayViewGetUIntUnsafe(rv.get()->children[2], r))}] = r;
    }

    std::vector<DiffChangeEntry> all;
    for (const auto& kv : lmap) {
      const std::string kstr = std::to_string(std::get<0>(kv.first)) + ":" +
                               std::to_string(std::get<1>(kv.first)) + ":" +
                               std::to_string(std::get<2>(kv.first));
      const auto it = rmap.find(kv.first);
      if (it == rmap.end()) {
        all.push_back(DiffChangeEntry{kstr, "row", "present", "<missing>", 0.0, false});
        continue;
      }
      const int64_t lr = kv.second;
      const int64_t rr = it->second;
      const double lped = ArrowArrayViewGetDoubleUnsafe(lv.get()->children[3], lr);
      const double rped = ArrowArrayViewGetDoubleUnsafe(rv.get()->children[3], rr);
      if (std::abs(rped - lped) > opts.numeric_epsilon) {
        all.push_back(DiffChangeEntry{kstr, "pedestal_mean_adc", std::to_string(lped),
                                      std::to_string(rped), rped - lped, true});
      }
      const double lthr = ArrowArrayViewGetDoubleUnsafe(lv.get()->children[4], lr);
      const double rthr = ArrowArrayViewGetDoubleUnsafe(rv.get()->children[4], rr);
      if (std::abs(rthr - lthr) > opts.numeric_epsilon) {
        all.push_back(DiffChangeEntry{kstr, "threshold_delta_adc", std::to_string(lthr),
                                      std::to_string(rthr), rthr - lthr, true});
      }
      const bool lm = ArrowArrayViewGetIntUnsafe(lv.get()->children[5], lr) != 0;
      const bool rm = ArrowArrayViewGetIntUnsafe(rv.get()->children[5], rr) != 0;
      if (lm != rm) {
        all.push_back(DiffChangeEntry{kstr, "masked", lm ? "true" : "false",
                                      rm ? "true" : "false", 0.0, false});
      }
    }
    for (const auto& kv : rmap) {
      if (lmap.find(kv.first) == lmap.end()) {
        const std::string kstr = std::to_string(std::get<0>(kv.first)) + ":" +
                                 std::to_string(std::get<1>(kv.first)) + ":" +
                                 std::to_string(std::get<2>(kv.first));
        all.push_back(DiffChangeEntry{kstr, "row", "<missing>", "present", 0.0, false});
      }
    }

    out.total_changes = all.size();
    const std::size_t limit = std::min(opts.limit, DiffQueryOpts::kMaxDiffRows);
    const std::size_t start = std::min(opts.offset, all.size());
    const std::size_t end = std::min(all.size(), start + limit);
    out.truncated = end < all.size();
    for (std::size_t i = start; i < end; ++i) out.rows.push_back(std::move(all[i]));
    out.summary_json = "{\"total_changes\":" + std::to_string(out.total_changes) + "}";
    return true;
  }

 private:
  ConditionTypeTraits traits_{};
};

// ============================================================================
// 11. planar.alignment
// ============================================================================
class PlanarAlignmentCodec final : public IConditionCodec {
 public:
  PlanarAlignmentCodec() {
    traits_.condition_type = PlanarAlignment::kTypeId;
    traits_.schema_version = "v1";
    traits_.lifecycle_class = ConditionLifecycleClass::kCalibratedEpoch;
    traits_.upgrade_class = ConditionUpgradeClass::kHotOverlay;
    traits_.repr_kind = ConditionReprKind::kJsonTree;
    traits_.supports_interp = false;
    traits_.interp_semantics = InterpSemantics::kDiscreteStep;
    traits_.recommended_max_age_s = 15552000;
    traits_.epoch_dependencies = {PlanarGeometry::kTypeId, PlanarChannelMap::kTypeId};
    traits_.schema_json = LoadSchemaString("v1/planar.alignment.v1.schema.json");
  }

  const ConditionTypeTraits& Traits() const noexcept override { return traits_; }

  bool Validate(const ConditionDocument& doc, std::string& error_out) const override {
    if (!ValidateCommon(doc, PlanarAlignment::kTypeId, ConditionReprKind::kJsonTree, error_out)) {
      return false;
    }
    CompiledPayloadPtr dummy;
    return Compile(doc, dummy, error_out);
  }

  bool Compile(const ConditionDocument& doc,
               CompiledPayloadPtr& out,
               std::string& error_out) const override {
    std::string params_json;
    if (!doc.ExportParamsJsonString(params_json, error_out)) return false;
    try {
      const auto j = jsoncons::ojson::parse(params_json);
      auto obj = std::make_shared<PlanarAlignment>();
      for (const auto& cj : j.at("chambers").array_range()) {
        PlanarChamberAlignment c{};
        c.chamber_id = static_cast<std::int32_t>(cj.at("chamber_id").as_integer<std::int64_t>());
        c.dx_mm = cj.at("dx_mm").as_double();
        c.dy_mm = cj.at("dy_mm").as_double();
        c.dz_mm = cj.at("dz_mm").as_double();
        c.dtheta_x_rad = cj.at("dtheta_x_rad").as_double();
        c.dtheta_y_rad = cj.at("dtheta_y_rad").as_double();
        c.dphi_z_rad = cj.at("dphi_z_rad").as_double();
        if (cj.contains("sigma_dx_mm")) c.sigma_dx_mm = cj.at("sigma_dx_mm").as_double();
        if (cj.contains("sigma_dy_mm")) c.sigma_dy_mm = cj.at("sigma_dy_mm").as_double();
        if (cj.contains("sigma_dz_mm")) c.sigma_dz_mm = cj.at("sigma_dz_mm").as_double();
        if (cj.contains("sigma_dtheta_x_rad")) {
          c.sigma_dtheta_x_rad = cj.at("sigma_dtheta_x_rad").as_double();
        }
        if (cj.contains("sigma_dtheta_y_rad")) {
          c.sigma_dtheta_y_rad = cj.at("sigma_dtheta_y_rad").as_double();
        }
        if (cj.contains("sigma_dphi_z_rad")) {
          c.sigma_dphi_z_rad = cj.at("sigma_dphi_z_rad").as_double();
        }
        obj->chambers.push_back(std::move(c));
      }
      out = std::move(obj);
      return true;
    } catch (const std::exception& ex) {
      error_out = std::string("planar.alignment Compile failed: ") + ex.what();
      return false;
    }
  }

  bool Decompile(const void* compiled_payload,
                 const ConditionMeta& meta,
                 ConditionDocument& out,
                 std::string& error_out) const override {
    if (compiled_payload == nullptr) {
      error_out = "null PlanarAlignment payload";
      return false;
    }
    const auto* a = static_cast<const PlanarAlignment*>(compiled_payload);
    jsoncons::ojson p(jsoncons::json_object_arg);
    jsoncons::ojson chs(jsoncons::json_array_arg);
    for (const auto& c : a->chambers) {
      jsoncons::ojson cj(jsoncons::json_object_arg);
      cj.insert_or_assign("chamber_id", c.chamber_id);
      cj.insert_or_assign("dx_mm", c.dx_mm);
      cj.insert_or_assign("dy_mm", c.dy_mm);
      cj.insert_or_assign("dz_mm", c.dz_mm);
      cj.insert_or_assign("dtheta_x_rad", c.dtheta_x_rad);
      cj.insert_or_assign("dtheta_y_rad", c.dtheta_y_rad);
      cj.insert_or_assign("dphi_z_rad", c.dphi_z_rad);
      if (c.sigma_dx_mm.has_value()) cj.insert_or_assign("sigma_dx_mm", *c.sigma_dx_mm);
      if (c.sigma_dy_mm.has_value()) cj.insert_or_assign("sigma_dy_mm", *c.sigma_dy_mm);
      if (c.sigma_dz_mm.has_value()) cj.insert_or_assign("sigma_dz_mm", *c.sigma_dz_mm);
      if (c.sigma_dtheta_x_rad.has_value()) {
        cj.insert_or_assign("sigma_dtheta_x_rad", *c.sigma_dtheta_x_rad);
      }
      if (c.sigma_dtheta_y_rad.has_value()) {
        cj.insert_or_assign("sigma_dtheta_y_rad", *c.sigma_dtheta_y_rad);
      }
      if (c.sigma_dphi_z_rad.has_value()) {
        cj.insert_or_assign("sigma_dphi_z_rad", *c.sigma_dphi_z_rad);
      }
      chs.push_back(std::move(cj));
    }
    p.insert_or_assign("chambers", std::move(chs));
    std::string raw;
    p.dump(raw);
    return ConditionDocument::FromJsonTreeString(
        PlanarAlignment::kTypeId, "planar.alignment.v1", meta, std::nullopt, raw, out, error_out);
  }

  bool Interpolate(const void*, const void*, double, CompiledPayloadPtr&,
                   std::string& error_out) const override {
    error_out = "planar.alignment does not support interpolation";
    return false;
  }

  bool SummarizePayload(const ConditionDocument& doc,
                        ConditionSummary& out,
                        std::string& error_out) const override {
    CompiledPayloadPtr p;
    if (!Compile(doc, p, error_out)) return false;
    const auto* a = static_cast<const PlanarAlignment*>(p.get());
    return SummarizeCommon(doc,
                           "Planar alignment (" + std::to_string(a->chambers.size()) + " chambers)",
                           "{\"chamber_count\":" + std::to_string(a->chambers.size()) + "}", out,
                           error_out);
  }

  bool DiffPayloads(const ConditionDocument& lhs,
                    const ConditionDocument& rhs,
                    const DiffQueryOpts& opts,
                    ConditionDiffResult& out,
                    std::string& error_out) const override {
    return DiffJsonPayloadsCommon(lhs, rhs, opts, out, error_out);
  }

 private:
  ConditionTypeTraits traits_{};
};

// ============================================================================
// 12. planar.chamber_response
// ============================================================================
class PlanarChamberResponseCodec final : public IConditionCodec {
 public:
  PlanarChamberResponseCodec() {
    traits_.condition_type = PlanarChamberResponse::kTypeId;
    traits_.schema_version = "v1";
    traits_.lifecycle_class = ConditionLifecycleClass::kCalibratedEpoch;
    traits_.upgrade_class = ConditionUpgradeClass::kHotOverlay;
    traits_.repr_kind = ConditionReprKind::kJsonTree;
    traits_.supports_interp = false;
    traits_.interp_semantics = InterpSemantics::kDiscreteStep;
    traits_.epoch_dependencies = {PlanarGeometry::kTypeId, PlanarAlignment::kTypeId};
    traits_.schema_json = LoadSchemaString("v1/planar.chamber_response.v1.schema.json");
  }

  const ConditionTypeTraits& Traits() const noexcept override { return traits_; }

  bool Validate(const ConditionDocument& doc, std::string& error_out) const override {
    if (!ValidateCommon(doc, PlanarChamberResponse::kTypeId, ConditionReprKind::kJsonTree,
                        error_out)) {
      return false;
    }
    CompiledPayloadPtr dummy;
    return Compile(doc, dummy, error_out);
  }

  bool Compile(const ConditionDocument& doc,
               CompiledPayloadPtr& out,
               std::string& error_out) const override {
    std::string params_json;
    if (!doc.ExportParamsJsonString(params_json, error_out)) return false;
    try {
      const auto j = jsoncons::ojson::parse(params_json);
      auto obj = std::make_shared<PlanarChamberResponse>();
      const auto& gg = j.at("gas_gain_model");
      obj->gas_gain_model.ref_temp_c = gg.at("ref_temp_c").as_double();
      obj->gas_gain_model.ref_abs_pressure_kpa = gg.at("ref_abs_pressure_kpa").as_double();
      obj->gas_gain_model.gas_mixture = gg.at("gas_mixture").as_string();
      obj->gas_gain_model.townsend_a = gg.at("townsend_a").as_double();
      obj->gas_gain_model.townsend_b = gg.at("townsend_b").as_double();
      for (const auto& cj : j.at("chambers").array_range()) {
        PlanarChamberResponseEntry c{};
        c.chamber_id = static_cast<std::int32_t>(cj.at("chamber_id").as_integer<std::int64_t>());
        c.enabled = cj.at("enabled").as_bool();
        c.ref_mesh_hv_v = cj.at("ref_mesh_hv_v").as_double();
        c.log_w0 = cj.at("log_w0").as_double();
        c.pos_sigma_scale = cj.at("pos_sigma_scale").as_double();
        c.drift_broadening_mm_per_slope = cj.at("drift_broadening_mm_per_slope").as_double();
        for (const auto& vj : cj.at("views").array_range()) {
          PlanarViewResponse vr{};
          vr.view_id = vj.at("view_id").as_string();
          vr.eff = vj.at("eff").as_double();
          vr.sigma_eff = vj.at("sigma_eff").as_double();
          c.views.push_back(std::move(vr));
        }
        obj->chambers.push_back(std::move(c));
      }
      out = std::move(obj);
      return true;
    } catch (const std::exception& ex) {
      error_out = std::string("planar.chamber_response Compile failed: ") + ex.what();
      return false;
    }
  }

  bool Decompile(const void* compiled_payload,
                 const ConditionMeta& meta,
                 ConditionDocument& out,
                 std::string& error_out) const override {
    if (compiled_payload == nullptr) {
      error_out = "null PlanarChamberResponse payload";
      return false;
    }
    const auto* r = static_cast<const PlanarChamberResponse*>(compiled_payload);
    jsoncons::ojson p(jsoncons::json_object_arg);
    jsoncons::ojson gg(jsoncons::json_object_arg);
    gg.insert_or_assign("ref_temp_c", r->gas_gain_model.ref_temp_c);
    gg.insert_or_assign("ref_abs_pressure_kpa", r->gas_gain_model.ref_abs_pressure_kpa);
    gg.insert_or_assign("gas_mixture", r->gas_gain_model.gas_mixture);
    gg.insert_or_assign("townsend_a", r->gas_gain_model.townsend_a);
    gg.insert_or_assign("townsend_b", r->gas_gain_model.townsend_b);
    p.insert_or_assign("gas_gain_model", std::move(gg));

    jsoncons::ojson chs(jsoncons::json_array_arg);
    for (const auto& c : r->chambers) {
      jsoncons::ojson cj(jsoncons::json_object_arg);
      cj.insert_or_assign("chamber_id", c.chamber_id);
      cj.insert_or_assign("enabled", c.enabled);
      cj.insert_or_assign("ref_mesh_hv_v", c.ref_mesh_hv_v);
      cj.insert_or_assign("log_w0", c.log_w0);
      cj.insert_or_assign("pos_sigma_scale", c.pos_sigma_scale);
      cj.insert_or_assign("drift_broadening_mm_per_slope", c.drift_broadening_mm_per_slope);
      jsoncons::ojson vs(jsoncons::json_array_arg);
      for (const auto& vr : c.views) {
        jsoncons::ojson vj(jsoncons::json_object_arg);
        vj.insert_or_assign("view_id", vr.view_id);
        vj.insert_or_assign("eff", vr.eff);
        vj.insert_or_assign("sigma_eff", vr.sigma_eff);
        vs.push_back(std::move(vj));
      }
      cj.insert_or_assign("views", std::move(vs));
      chs.push_back(std::move(cj));
    }
    p.insert_or_assign("chambers", std::move(chs));
    std::string raw;
    p.dump(raw);
    return ConditionDocument::FromJsonTreeString(
        PlanarChamberResponse::kTypeId, "planar.chamber_response.v1", meta, std::nullopt, raw,
        out, error_out);
  }

  bool Interpolate(const void*, const void*, double, CompiledPayloadPtr&,
                   std::string& error_out) const override {
    error_out = "planar.chamber_response does not support interpolation";
    return false;
  }

  bool SummarizePayload(const ConditionDocument& doc,
                        ConditionSummary& out,
                        std::string& error_out) const override {
    CompiledPayloadPtr p;
    if (!Compile(doc, p, error_out)) return false;
    const auto* r = static_cast<const PlanarChamberResponse*>(p.get());
    return SummarizeCommon(
        doc,
        "Chamber response (" + std::to_string(r->chambers.size()) + " chambers, " +
            r->gas_gain_model.gas_mixture + ")",
        "{\"chamber_count\":" + std::to_string(r->chambers.size()) + "}", out, error_out);
  }

  bool DiffPayloads(const ConditionDocument& lhs,
                    const ConditionDocument& rhs,
                    const DiffQueryOpts& opts,
                    ConditionDiffResult& out,
                    std::string& error_out) const override {
    return DiffJsonPayloadsCommon(lhs, rhs, opts, out, error_out);
  }

 private:
  ConditionTypeTraits traits_{};
};

}  // namespace

void RegisterBuiltinConditionTypes() {
  static std::once_flag once;
  std::call_once(once, []() {
    auto& reg = ConditionTypeRegistry::Instance();
    (void)reg.RegisterCodec(std::make_shared<StationImuMountCodec>());
    (void)reg.RegisterCodec(std::make_shared<StationAttitudeCodec>());
    (void)reg.RegisterCodec(std::make_shared<StationExtrinsicsCodec>());
    (void)reg.RegisterCodec(std::make_shared<StationContextCodec>());
    (void)reg.RegisterCodec(std::make_shared<GasOperatingStateCodec>());
    (void)reg.RegisterCodec(std::make_shared<PlanarGeometryCodec>());
    (void)reg.RegisterCodec(std::make_shared<PlanarChannelMapCodec>());
    (void)reg.RegisterCodec(std::make_shared<PlanarTriggerLogicCodec>());
    (void)reg.RegisterCodec(std::make_shared<PlanarPedestalCodec>());
    (void)reg.RegisterCodec(std::make_shared<PlanarTriggerThresholdCodec>());
    (void)reg.RegisterCodec(std::make_shared<PlanarAlignmentCodec>());
    (void)reg.RegisterCodec(std::make_shared<PlanarChamberResponseCodec>());
    detail::RegisterBuiltinDerivations();
  });
}

}  // namespace muon::conditions::v3
