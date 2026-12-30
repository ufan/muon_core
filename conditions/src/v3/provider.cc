#include "muon/conditions/v3/provider.hh"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <jsoncons/json.hpp>
#include <toml.hpp>

#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/document.hh"
#include "muon/conditions/v3/inspector_editor.hh"
#include "muon/conditions/v3/registry.hh"

namespace muon::conditions::v3 {
namespace detail {

bool ValidateJsonAgainstEmbeddedSchema(std::string_view schema_rel_path,
                                       std::string_view json_text,
                                       std::string& error_out);

namespace {

bool TomlToOjson(const toml::node& node, jsoncons::ojson& out, std::string& error_out) {
  if (node.is_table()) {
    jsoncons::ojson obj(jsoncons::json_object_arg);
    for (const auto& kv : *node.as_table()) {
      jsoncons::ojson child;
      if (!TomlToOjson(kv.second, child, error_out)) return false;
      obj.insert_or_assign(std::string(kv.first.str()), std::move(child));
    }
    out = std::move(obj);
    return true;
  }
  if (node.is_array()) {
    jsoncons::ojson arr(jsoncons::json_array_arg);
    for (const auto& elem : *node.as_array()) {
      jsoncons::ojson child;
      if (!TomlToOjson(elem, child, error_out)) return false;
      arr.push_back(std::move(child));
    }
    out = std::move(arr);
    return true;
  }
  if (node.is_string()) {
    out = node.as_string()->get();
    return true;
  }
  if (node.is_integer()) {
    out = static_cast<std::int64_t>(node.as_integer()->get());
    return true;
  }
  if (node.is_floating_point()) {
    const double d = node.as_floating_point()->get();
    if (!std::isfinite(d)) {
      error_out = "TOML contains non-finite number";
      return false;
    }
    out = d;
    return true;
  }
  if (node.is_boolean()) {
    out = node.as_boolean()->get();
    return true;
  }
  error_out = "unsupported TOML node in conditions binding";
  return false;
}

bool OpenSqliteReadOnly(const std::string& path,
                        std::shared_ptr<const IConditionsStore>& out,
                        std::string& error_out) {
  out.reset();
  std::unique_ptr<SqliteConditionsStoreV3> store;
  if (!SqliteConditionsStoreV3::OpenReadOnly(path, store, error_out, false)) {
    return false;
  }
  out = std::shared_ptr<const IConditionsStore>(std::move(store));
  return out != nullptr;
}

bool OpenSqliteInMemoryFromZstd(std::string_view zstd_bytes,
                                std::shared_ptr<const IConditionsStore>& out,
                                std::string& error_out) {
  out.reset();
  std::unique_ptr<SqliteConditionsStoreV3> store;
  if (!SqliteConditionsStoreV3::OpenInMemoryFromZstd(zstd_bytes, store, error_out)) {
    return false;
  }
  out = std::shared_ptr<const IConditionsStore>(std::move(store));
  return out != nullptr;
}

bool OpenPackageAsInMemoryStore(const std::string& package_dir,
                                const std::string& station_id,
                                std::shared_ptr<const IConditionsStore>& out,
                                std::string& error_out) {
  out.reset();
  std::vector<ConditionDocument> docs;
  if (!BaselineGenerator::ExpandPlanarPackage(package_dir, docs, error_out)) {
    return false;
  }

  StationMetaRecord sm{};
  sm.station_id = station_id.empty() ? "package_station" : station_id;
  sm.db_instance_uuid = "00000000-0000-4000-8000-000000000001";
  sm.deployment_tier = "standalone";
  sm.created_utc_ns = 1;

  std::unique_ptr<SqliteConditionsStoreV3> store;
  if (!SqliteConditionsStoreV3::CreateInMemoryWriter(sm, store, error_out)) {
    return false;
  }

  ConditionSetRecord cs_live{};
  cs_live.condition_set = kConditionSetLiveOnline;
  cs_live.created_utc_ns = 1;
  cs_live.author = "package";
  ConditionSetRecord cs_rec{};
  cs_rec.condition_set = kConditionSetLatestReconciled;
  cs_rec.created_utc_ns = 1;
  cs_rec.author = "package";

  for (const auto& doc : docs) {
    const auto codec = ConditionTypeRegistry::Instance().FindCodec(doc.condition_type());
    if (!codec) {
      error_out = "package contains unregistered condition_type '" + doc.condition_type() + "'";
      return false;
    }
    if (!store->EnsureTypeRegistered(codec->Traits(), codec->Traits().schema_json, 1, error_out)) {
      return false;
    }
    TimelineRecord tl{};
    tl.condition_type = doc.condition_type();
    tl.timeline = kTimelineOnline;
    tl.timeline_policy = "since_stream";
    tl.created_utc_ns = 1;
    if (!store->EnsureTimeline(tl, error_out)) {
      return false;
    }
    const PayloadFormat fmt = (doc.repr_kind() == ConditionReprKind::kArrowTable)
                                  ? PayloadFormat::kArrowZst
                                  : PayloadFormat::kJsonZst;
    std::string sha;
    if (!store->PutPayload(doc, fmt, 1, sha, error_out)) {
      return false;
    }
    WindowInsertSpec ws{};
    ws.condition_type = doc.condition_type();
    ws.timeline = kTimelineOnline;
    ws.valid_from_ns = 0;
    ws.payload_sha256 = sha;
    ws.clock_quality = ClockQuality::kOfflineAuthored;
    ws.committed_utc_ns = 1;
    ws.author = doc.meta().author;
    std::uint64_t oseq = 0U, lseq = 0U;
    if (!store->InsertWindow(ws, oseq, lseq, error_out)) {
      return false;
    }
    cs_live.members[doc.condition_type()] = kTimelineOnline;
    cs_rec.members[doc.condition_type()] = kTimelineOnline;
  }

  if (!cs_live.members.empty()) {
    if (!store->UpsertConditionSet(cs_live, false, error_out) ||
        !store->UpsertConditionSet(cs_rec, false, error_out)) {
      return false;
    }
  }

  out = std::shared_ptr<const IConditionsStore>(std::move(store));
  return true;
}

bool LoadOverrideDocument(std::string_view condition_type,
                          std::string_view src,
                          ConditionDocument& out,
                          std::string& error_out) {
  std::string trimmed(src);
  auto ltrim = [](std::string& s) {
    while (!s.empty() &&
           (s.front() == ' ' || s.front() == '\t' || s.front() == '\n' || s.front() == '\r')) {
      s.erase(s.begin());
    }
  };
  ltrim(trimmed);
  if (trimmed.rfind("inline:", 0) == 0) {
    trimmed.erase(0, 7);
    ltrim(trimmed);
  }
  if (!trimmed.empty() && trimmed.front() == '{') {
    try {
      const auto j = jsoncons::ojson::parse(trimmed);
      if (j.contains("format") && j.contains("params")) {
        return ConditionDocument::FromEnvelopeJsonString(trimmed, out, error_out);
      }
      ConditionMeta meta{};
      meta.author = "cli_override";
      meta.created_utc = "2026-01-01T00:00:00Z";
      meta.detector_model = "override";
      meta.pedigree = "SYNTHETIC";
      const std::string schema_id = std::string(condition_type) + ".v1";
      return ConditionDocument::FromJsonTreeString(
          condition_type, schema_id, std::move(meta), std::nullopt, trimmed, out, error_out);
    } catch (const std::exception& ex) {
      error_out = std::string("inline override JSON parse error: ") + ex.what();
      return false;
    }
  }
  return ParseConditionFile(trimmed, out, error_out);
}

bool SynthesizeDefaultCompiled(std::string_view condition_type,
                               CompiledPayloadPtr& out,
                               std::string& sha_out,
                               std::string& error_out) {
  out.reset();
  sha_out.clear();

  static std::mutex s_synth_cache_mu;
  static std::map<std::string, std::pair<CompiledPayloadPtr, std::string>> s_synth_cache;
  {
    std::lock_guard<std::mutex> lk(s_synth_cache_mu);
    const auto it = s_synth_cache.find(std::string(condition_type));
    if (it != s_synth_cache.end() && it->second.first) {
      out = it->second.first;
      sha_out = it->second.second;
      return true;
    }
  }

  ConditionMeta meta{};
  meta.author = "synthetic";
  meta.created_utc = "1970-01-01T00:00:00Z";
  meta.detector_model = "synthetic";
  meta.pedigree = "SYNTHETIC";

  const auto codec = ConditionTypeRegistry::Instance().FindCodec(condition_type);
  if (!codec) {
    error_out = "cannot synthesize unknown condition_type '" + std::string(condition_type) + "'";
    return false;
  }

  ConditionDocument doc;
  if (condition_type == StationImuMount::kTypeId) {
    StationImuMount v{};
    if (!codec->Decompile(&v, meta, doc, error_out)) return false;
  } else if (condition_type == StationAttitude::kTypeId) {
    StationAttitude v{};
    v.cov_rp_rad2 = {0.0};
    if (!codec->Decompile(&v, meta, doc, error_out)) return false;
  } else if (condition_type == StationExtrinsics::kTypeId) {
    StationExtrinsics v{};
    v.site_origin_id = "synthetic";
    v.position_source = "commissioned_default";
    if (!codec->Decompile(&v, meta, doc, error_out)) return false;
  } else if (condition_type == StationContext::kTypeId) {
    StationContext v{};
    v.origin_tier = "commissioned_default";
    if (!codec->Decompile(&v, meta, doc, error_out)) return false;
  } else if (condition_type == GasOperatingState::kTypeId) {
    GasOperatingState v{};
    v.hv_state = "on";
    v.chamber_mesh_hv_v = {0.0};
    v.chamber_mesh_current_na = {0.0};
    if (!codec->Decompile(&v, meta, doc, error_out)) return false;
  } else if (condition_type == PlanarGeometry::kTypeId) {
    PlanarGeometry v{};
    PlanarChamberGeom c{};
    c.views.push_back(PlanarViewGeom{"X", "strip_1d", 0.0, 0.0, 1U, 1.0, 0.0});
    v.chambers.push_back(std::move(c));
    if (!codec->Decompile(&v, meta, doc, error_out)) return false;
  } else if (condition_type == PlanarChannelMap::kTypeId) {
    PlanarChannelMap v{};
    v.adm_count = 1U;
    v.chips_per_adm_list = {1U};
    v.adc_fc_per_lsb = {1.0};
    if (!codec->Decompile(&v, meta, doc, error_out)) return false;
  } else if (condition_type == PlanarTriggerLogic::kTypeId) {
    PlanarTriggerLogic v{};
    if (!codec->Decompile(&v, meta, doc, error_out)) return false;
  } else if (condition_type == PlanarPedestal::kTypeId) {
    PlanarPedestal v{};
    if (!codec->Decompile(&v, meta, doc, error_out)) return false;
  } else if (condition_type == PlanarTriggerThreshold::kTypeId) {
    PlanarTriggerThreshold v{};
    if (!codec->Decompile(&v, meta, doc, error_out)) return false;
  } else if (condition_type == PlanarAlignment::kTypeId) {
    PlanarAlignment v{};
    v.chambers.push_back(PlanarChamberAlignment{});
    if (!codec->Decompile(&v, meta, doc, error_out)) return false;
  } else if (condition_type == PlanarChamberResponse::kTypeId) {
    PlanarChamberResponse v{};
    PlanarChamberResponseEntry c{};
    c.views.push_back(PlanarViewResponse{"X", 1.0, 0.0});
    v.chambers.push_back(std::move(c));
    if (!codec->Decompile(&v, meta, doc, error_out)) return false;
  } else {
    error_out = "no synthetic default available for plugin condition_type '" +
                std::string(condition_type) + "'";
    return false;
  }

  if (!doc.ComputeParamsCanonicalSha256(sha_out, error_out)) return false;
  if (!codec->Compile(doc, out, error_out)) return false;
  {
    std::lock_guard<std::mutex> lk(s_synth_cache_mu);
    s_synth_cache.emplace(std::string(condition_type), std::make_pair(out, sha_out));
  }
  return true;
}

std::map<std::string, std::string> ExtractUpstreamMap(std::string_view calib_json_str) {
  std::map<std::string, std::string> out;
  if (calib_json_str.empty() || calib_json_str == "{}") return out;
  try {
    const auto j = jsoncons::ojson::parse(calib_json_str);
    if (!j.is_object() || !j.contains("inputs")) return out;
    const auto& inp = j["inputs"];
    if (!inp.is_object() || !inp.contains("upstream_conditions")) return out;
    const auto& up = inp["upstream_conditions"];
    if (!up.is_object()) return out;
    for (const auto& kv : up.object_range()) {
      if (kv.value().is_string()) {
        out.emplace(std::string(kv.key()), kv.value().as_string());
      }
    }
  } catch (...) {
  }
  return out;
}

bool ResolveTimelineWithCut(const IConditionsStore& st,
                            std::string_view ctype,
                            std::string_view start_tl,
                            const std::map<std::string, std::uint64_t>* vector_cut,
                            std::int64_t q_ns,
                            std::optional<EffectiveWindow>& out,
                            std::string& error_out) {
  out.reset();
  std::vector<TimelineRecord> tls;
  if (!st.ListTimelines(ctype, tls, error_out)) {
    return false;
  }
  auto find_parent = [&](std::string_view tl) -> std::optional<std::string> {
    for (const auto& t : tls) {
      if (t.timeline == tl) {
        return t.parent_timeline;
      }
    }
    return std::nullopt;
  };

  std::int64_t floor_ns = std::numeric_limits<std::int64_t>::min();
  std::int64_t ceiling_ns = kOpenEndedValidToNs;
  std::string cur_tl(start_tl);
  for (int hop = 0; hop < 16; ++hop) {
    std::vector<EffectiveWindow> wins;
    if (!st.ListWindowsInRange(ctype, cur_tl, 0, kOpenEndedValidToNs, vector_cut, wins,
                               error_out)) {
      return false;
    }
    const EffectiveWindow* best = nullptr;
    for (const auto& w : wins) {
      if (w.raw_valid_from_ns > q_ns) continue;
      if (w.raw_valid_to_ns.has_value() && *w.raw_valid_to_ns <= q_ns) continue;
      if (best == nullptr ||
          std::tie(w.logical_seq, w.origin_db_uuid, w.origin_seq) >
              std::tie(best->logical_seq, best->origin_db_uuid, best->origin_seq)) {
        best = &w;
      }
    }
    if (best != nullptr) {
      const auto best_key = std::tie(best->logical_seq, best->origin_db_uuid, best->origin_seq);
      for (const auto& other : wins) {
        if (std::tie(other.logical_seq, other.origin_db_uuid, other.origin_seq) > best_key) {
          if (other.raw_valid_to_ns.has_value() && *other.raw_valid_to_ns <= q_ns) {
            floor_ns = std::max(floor_ns, *other.raw_valid_to_ns);
          }
          if (other.raw_valid_from_ns > q_ns) {
            ceiling_ns = std::min(ceiling_ns, other.raw_valid_from_ns);
          }
        }
      }
      if (!best->payload_sha256.empty()) {
        EffectiveWindow res = *best;
        res.from_ns = std::max(res.raw_valid_from_ns, floor_ns);
        res.to_ns = std::min(res.raw_valid_to_ns.value_or(kOpenEndedValidToNs), ceiling_ns);
        out = std::move(res);
        return true;
      }
      floor_ns = std::max(floor_ns, best->raw_valid_from_ns);
      ceiling_ns = std::min(ceiling_ns, best->raw_valid_to_ns.value_or(kOpenEndedValidToNs));
    } else {
      for (const auto& other : wins) {
        if (other.raw_valid_to_ns.has_value() && *other.raw_valid_to_ns <= q_ns) {
          floor_ns = std::max(floor_ns, *other.raw_valid_to_ns);
        }
        if (other.raw_valid_from_ns > q_ns) {
          ceiling_ns = std::min(ceiling_ns, other.raw_valid_from_ns);
        }
      }
    }
    const auto p = find_parent(cur_tl);
    if (!p.has_value() || *p == cur_tl) {
      break;
    }
    cur_tl = *p;
  }
  return true;
}

bool ResolveBracketedWithCut(const IConditionsStore& st,
                             std::string_view ctype,
                             std::string_view start_tl,
                             const std::map<std::string, std::uint64_t>* vector_cut,
                             std::int64_t utc_ns,
                             std::int64_t max_gap_ns,
                             std::optional<BracketedWindows>& out,
                             std::string& error_out) {
  out = std::nullopt;
  std::optional<EffectiveWindow> before_opt;
  if (!ResolveTimelineWithCut(st, ctype, start_tl, vector_cut, utc_ns, before_opt, error_out)) {
    return false;
  }
  if (!before_opt.has_value()) {
    return true;
  }
  BracketedWindows bw{};
  bw.before = std::move(*before_opt);
  bw.can_interpolate = false;
  if (bw.before.to_ns == kOpenEndedValidToNs) {
    bw.clamp_reason = "open_ended_tail";
    out = std::move(bw);
    return true;
  }
  std::optional<EffectiveWindow> after_opt;
  if (!ResolveTimelineWithCut(st, ctype, start_tl, vector_cut, bw.before.to_ns, after_opt,
                              error_out)) {
    return false;
  }
  if (!after_opt.has_value()) {
    bw.clamp_reason = "no_next_window";
    out = std::move(bw);
    return true;
  }
  bw.after = std::move(*after_opt);
  if (bw.before.is_epoch_promotion || bw.after->is_epoch_promotion) {
    bw.clamp_reason = "epoch_promotion_boundary";
    out = std::move(bw);
    return true;
  }
  if (!bw.before.is_point_sample() || !bw.after->is_point_sample()) {
    bw.clamp_reason = "non_point_sample_window";
    out = std::move(bw);
    return true;
  }
  const std::int64_t dt = bw.after->from_ns - bw.before.from_ns;
  if (max_gap_ns <= 0 || dt <= 0 || dt > max_gap_ns) {
    bw.clamp_reason = (max_gap_ns <= 0) ? "interp_disabled" : "interp_gap_exceeded";
    out = std::move(bw);
    return true;
  }
  if (bw.before.epoch_id != bw.after->epoch_id) {
    bw.clamp_reason = "epoch_id_mismatch";
    out = std::move(bw);
    return true;
  }
  {
    const bool before_holdover =
        (bw.before.clock_quality == ToString(ClockQuality::kUnsyncedHoldover) ||
         bw.before.clock_quality == ToString(ClockQuality::kRtcHoldover));
    const bool after_holdover =
        (bw.after->clock_quality == ToString(ClockQuality::kUnsyncedHoldover) ||
         bw.after->clock_quality == ToString(ClockQuality::kRtcHoldover));
    if (bw.before.clock_quality != bw.after->clock_quality &&
        (before_holdover || after_holdover)) {
      bw.clamp_reason = "clock_quality_jump";
      out = std::move(bw);
      return true;
    }
    if ((before_holdover || after_holdover) &&
        bw.before.boot_session_seq != bw.after->boot_session_seq) {
      bw.clamp_reason = "boot_session_changed";
      out = std::move(bw);
      return true;
    }
  }
  const auto up_b = ExtractUpstreamMap(bw.before.calibration_json);
  const auto up_a = ExtractUpstreamMap(bw.after->calibration_json);
  if (up_b != up_a) {
    bw.clamp_reason = "upstream_conditions_mismatch";
    out = std::move(bw);
    return true;
  }
  if (const auto dep_codec = ConditionTypeRegistry::Instance().FindCodec(ctype)) {
    for (const auto& dep : dep_codec->Traits().epoch_dependencies) {
      if (dep == ctype || up_b.find(dep) != up_b.end()) continue;
      std::optional<EffectiveWindow> dep_b;
      std::optional<EffectiveWindow> dep_a;
      if (!ResolveTimelineWithCut(st, dep, start_tl, vector_cut, bw.before.from_ns, dep_b,
                                  error_out) ||
          !ResolveTimelineWithCut(st, dep, start_tl, vector_cut, bw.after->from_ns, dep_a,
                                  error_out)) {
        return false;
      }
      if (dep_b.has_value() != dep_a.has_value() ||
          (dep_b.has_value() && dep_b->payload_sha256 != dep_a->payload_sha256)) {
        bw.clamp_reason = "upstream_dependency_changed";
        out = std::move(bw);
        return true;
      }
    }
  }
  bw.can_interpolate = true;
  out = std::move(bw);
  return true;
}

}  // namespace
}  // namespace detail

bool ParseConditionsBindingToml(std::string_view toml_text,
                                ConditionsBindingConfig& out,
                                std::string& error_out) {
  error_out.clear();
  out = ConditionsBindingConfig{};
  try {
    const toml::table tbl = toml::parse(toml_text);
    const auto* cond_tbl = tbl.get_as<toml::table>("conditions");
    if (cond_tbl == nullptr) {
      error_out = "binding TOML missing [conditions] table";
      return false;
    }

    jsoncons::ojson cond_json;
    if (!detail::TomlToOjson(*cond_tbl, cond_json, error_out)) {
      return false;
    }

    if (cond_json.contains("overrides")) {
      if (!cond_json["overrides"].is_object()) {
        error_out = "[conditions.overrides] must be a table";
        return false;
      }
      for (const auto& kv : cond_json["overrides"].object_range()) {
        if (!kv.value().is_string()) {
          error_out = "[conditions.overrides] values must be strings";
          return false;
        }
        out.spec.overrides[kv.key()] = kv.value().as_string();
      }
      cond_json.erase("overrides");
    }

    jsoncons::ojson wrapper(jsoncons::json_object_arg);
    wrapper.insert_or_assign("conditions", cond_json);
    std::string json_str;
    wrapper.dump(json_str);
    if (!detail::ValidateJsonAgainstEmbeddedSchema("conditions_binding.schema.json", json_str,
                                                    error_out)) {
      error_out = "conditions_binding schema validation failed: " + error_out;
      return false;
    }

    // Extract sources
    const auto& sources_j = cond_json["sources"];
    for (const auto& kv : sources_j.object_range()) {
      ConditionsBindingSource src{};
      src.alias = kv.key();
      const auto& sj = kv.value();
      if (sj.contains("db")) {
        src.kind = "db";
        src.path = sj["db"].as_string();
      } else if (sj.contains("package")) {
        src.kind = "package";
        src.path = sj["package"].as_string();
      } else if (sj.contains("file")) {
        src.kind = "file";
        src.path = sj["file"].as_string();
      }
      if (sj.contains("allow_synthetic_defaults")) {
        src.allow_synthetic_defaults = sj["allow_synthetic_defaults"].as_bool();
      }
      if (sj.contains("mode") && sj["mode"].is_string() &&
          sj["mode"].as_string_view() == "live_wal") {
        out.mode = ConditionsRuntimeMode::kLiveWalWatch;
      }
      out.spec.sources[src.alias] = std::move(src);
    }

    // Extract defaults
    if (cond_json.contains("defaults")) {
      const auto& dj = cond_json["defaults"];
      if (dj.contains("source")) out.spec.defaults.source = dj["source"].as_string();
      if (dj.contains("set")) out.spec.defaults.condition_set = dj["set"].as_string();
      if (dj.contains("timeline")) out.spec.defaults.timeline = dj["timeline"].as_string();
      if (dj.contains("eval_mode")) {
        if (!ParseConditionsEvalMode(dj["eval_mode"].as_string_view(),
                                     out.spec.defaults.eval_mode)) {
          error_out = "invalid defaults.eval_mode";
          return false;
        }
      }
      if (dj.contains("missing_policy")) {
        if (!ParseMissingPolicy(dj["missing_policy"].as_string_view(),
                                out.spec.defaults.missing_policy)) {
          error_out = "invalid defaults.missing_policy";
          return false;
        }
      }
      if (dj.contains("max_interp_gap_s")) {
        out.spec.defaults.max_interp_gap_s = dj["max_interp_gap_s"].as_double();
      }
    }

    // Extract bindings
    if (cond_json.contains("bindings")) {
      for (const auto& kv : cond_json["bindings"].object_range()) {
        ConditionsBindingRule rule{};
        rule.condition_type = kv.key();
        rule.is_explicit = true;
        if (kv.value().is_string()) {
          rule.source_alias = kv.value().as_string();
        } else {
          const auto& bj = kv.value();
          if (bj.contains("source")) rule.source_alias = bj["source"].as_string();
          if (bj.contains("file")) rule.file = bj["file"].as_string();
          if (bj.contains("set")) rule.condition_set = bj["set"].as_string();
          if (bj.contains("timeline")) rule.timeline = bj["timeline"].as_string();
          if (bj.contains("eval_mode")) {
            ConditionsEvalMode em{};
            if (!ParseConditionsEvalMode(bj["eval_mode"].as_string_view(), em)) {
              error_out = "invalid binding eval_mode for " + rule.condition_type;
              return false;
            }
            rule.eval_mode = em;
          }
          if (bj.contains("max_interp_gap_s")) {
            rule.max_interp_gap_s = bj["max_interp_gap_s"].as_double();
          }
        }
        out.spec.bindings[rule.condition_type] = std::move(rule);
      }
    }

    return true;
  } catch (const toml::parse_error& err) {
    error_out = std::string("binding TOML parse error: ") + std::string(err.description());
    return false;
  } catch (const std::exception& ex) {
    error_out = std::string("ParseConditionsBindingToml error: ") + ex.what();
    return false;
  }
}

bool ParseConditionsBindingTomlFile(const std::string& file_path,
                                      ConditionsBindingConfig& out,
                                      std::string& error_out) {
  std::ifstream ifs(file_path, std::ios::binary);
  if (!ifs.is_open()) {
    error_out = "failed to open binding TOML file: " + file_path;
    return false;
  }
  std::ostringstream oss;
  oss << ifs.rdbuf();
  if (!ifs.good() && !ifs.eof()) {
    error_out = "failed reading binding TOML file: " + file_path;
    return false;
  }
  if (!ParseConditionsBindingToml(oss.str(), out, error_out)) {
    return false;
  }
  namespace fs = std::filesystem;
  std::error_code ec;
  const fs::path base_dir = fs::path(file_path).parent_path();
  if (!base_dir.empty()) {
    auto resolve_rel = [&](std::string& p, bool is_package) {
      if (p.empty() || p.front() == '{') return;
      const fs::path fp(p);
      if (!fp.is_relative()) return;
      const fs::path cand = (base_dir / fp).lexically_normal();
      if (!is_package || fs::exists(cand / "condition_package.toml", ec)) {
        p = cand.string();
      }
    };
    for (auto& kv : out.spec.sources) {
      resolve_rel(kv.second.path, kv.second.kind == "package");
    }
    for (auto& kv : out.spec.bindings) {
      resolve_rel(kv.second.file, false);
    }
    for (auto& kv : out.spec.overrides) {
      resolve_rel(kv.second, false);
    }
  }
  return true;
}

struct ConditionsProvider::Impl {
  struct EphemeralOverride {
    CompiledPayloadPtr compiled{};
    std::string sha256{};
    std::string source_target{};
  };

  struct CachedEpoch {
    std::shared_ptr<const ConditionsSlice> slice{};
    bool exact_ts_only{false};
    std::int64_t exact_ts_ns{0};
    std::int64_t max_clamped_target_from_ns{0};
  };

  static constexpr std::size_t kMaxLruEpochs = 4U;
  static constexpr std::size_t kMaxR2CacheEntries = 64U;
  static constexpr std::int64_t kWalCooldownNs = 250LL * 1000LL * 1000LL;  // <= 4 Hz

  ConditionsBindingConfig config{};
  std::shared_ptr<const IConditionsStore> base_store{};
  std::vector<std::shared_ptr<const IConditionsStore>> overlay_stores{};
  std::map<std::string, std::shared_ptr<const IConditionsStore>> source_stores{};
  std::map<std::string, EphemeralOverride> ephemeral_overrides{};
  std::vector<std::string> active_types{};
  std::map<std::string, CondSlotId> type_slots{};

  mutable std::mutex mu{};
  std::list<CachedEpoch> lru{};
  std::list<std::pair<std::string, CompiledPayloadPtr>> r2_lru{};
  std::map<std::string, std::list<std::pair<std::string, CompiledPayloadPtr>>::iterator> r2_map{};
  std::int64_t last_base_data_version{0};
  std::vector<std::int64_t> last_overlay_data_versions{};
  std::chrono::steady_clock::time_point last_wal_poll{};
  bool wal_poll_initialized{false};
  bool probe_forced{false};
  std::uint64_t hits{0U};
  std::uint64_t misses{0U};

  bool InitAndValidate(std::string& error_out) {
    RegisterBuiltinConditionTypes();
    auto& reg = ConditionTypeRegistry::Instance();

    // Load Tier P3 ephemeral overrides (bindings with file, [conditions.overrides], CLI).
    auto add_override = [&](const std::string& ctype, const std::string& src) -> bool {
      const auto codec = reg.FindCodec(ctype);
      if (!codec) {
        error_out = "ephemeral override references unknown condition_type '" + ctype + "'";
        return false;
      }
      ConditionDocument doc;
      if (!detail::LoadOverrideDocument(ctype, src, doc, error_out)) {
        error_out = "failed loading override for '" + ctype + "': " + error_out;
        return false;
      }
      if (!codec->Validate(doc, error_out)) {
        error_out = "override validation failed for '" + ctype + "': " + error_out;
        return false;
      }
      CompiledPayloadPtr compiled;
      if (!codec->Compile(doc, compiled, error_out)) {
        error_out = "override Compile failed for '" + ctype + "': " + error_out;
        return false;
      }
      std::string sha;
      if (!doc.ComputeParamsCanonicalSha256(sha, error_out)) {
        return false;
      }
      // `doc` (R1) is destroyed immediately at scope exit; only R2 `compiled` is retained.
      ephemeral_overrides[ctype] = EphemeralOverride{std::move(compiled), std::move(sha), src};
      return true;
    };

    auto is_valid_source_alias = [&](const std::string& alias, bool allow_file_source) -> bool {
      if (source_stores.find(alias) != source_stores.end()) return true;
      if (allow_file_source) {
        const auto sit = config.spec.sources.find(alias);
        if (sit != config.spec.sources.end() && sit->second.kind == "file") {
          return true;
        }
      }
      if (alias == "base" && base_store != nullptr && config.spec.sources.empty()) {
        return true;
      }
      return false;
    };

    if (!config.spec.defaults.source.empty() &&
        !is_valid_source_alias(config.spec.defaults.source, false)) {
      error_out = "conditions defaults.source references unknown or non-store source alias '" +
                  config.spec.defaults.source + "'";
      return false;
    }

    for (const auto& kv : config.spec.bindings) {
      const auto& rule = kv.second;
      const auto codec = reg.FindCodec(rule.condition_type);
      if (!codec) {
        error_out = "binding references unknown condition_type '" + rule.condition_type + "'";
        return false;
      }
      if (!rule.source_alias.empty() &&
          !is_valid_source_alias(rule.source_alias, rule.file.empty())) {
        error_out = "binding for '" + rule.condition_type +
                    "' references unknown source alias '" + rule.source_alias + "'";
        return false;
      }
      if (rule.eval_mode.has_value() && *rule.eval_mode == ConditionsEvalMode::kBracketedInterp) {
        if (codec->Traits().interp_semantics == InterpSemantics::kDiscreteStep) {
          error_out = "cannot request bracketed_interp on discrete_step condition_type '" +
                      rule.condition_type + "'";
          return false;
        }
        if (config.mode == ConditionsRuntimeMode::kLiveWalWatch && config.live_lock_to_online) {
          error_out = "kLiveWalWatch locked to step_hold forbids bracketed_interp on '" +
                      rule.condition_type + "'";
          return false;
        }
      }
      if (!rule.file.empty()) {
        if (!add_override(rule.condition_type, rule.file)) return false;
      } else if (!rule.source_alias.empty()) {
        const auto sit = config.spec.sources.find(rule.source_alias);
        if (sit != config.spec.sources.end() && sit->second.kind == "file") {
          if (!add_override(rule.condition_type, sit->second.path)) return false;
        }
      }
    }

    for (const auto& kv : config.spec.overrides) {
      if (!add_override(kv.first, kv.second)) return false;
    }

    for (const auto& cli : config.cli_overrides) {
      const std::size_t eq = cli.find('=');
      if (eq == std::string::npos || eq == 0U || eq + 1U >= cli.size()) {
        error_out = "invalid cli_override format (expected <type>=<src>): " + cli;
        return false;
      }
      const std::string ctype = cli.substr(0U, eq);
      const std::string src = cli.substr(eq + 1U);
      if (!add_override(ctype, src)) return false;
    }

    // Collect active types from stores, bindings, and overrides.
    std::set<std::string> type_set;
    if (base_store) {
      std::vector<ConditionTypeTraits> ts;
      if (!base_store->ListRegisteredTypes(ts, error_out)) return false;
      for (const auto& t : ts) type_set.insert(t.condition_type);
      last_base_data_version = base_store->DataVersion();
    }
    last_overlay_data_versions.clear();
    for (const auto& ovl : overlay_stores) {
      if (ovl) {
        std::vector<ConditionTypeTraits> ts;
        if (!ovl->ListRegisteredTypes(ts, error_out)) return false;
        for (const auto& t : ts) {
          if (type_set.count(t.condition_type) != 0U) continue;
          // Only promote an overlay-only type into active_types if the overlay actually
          // stores at least one validity window for it (overlays copy all known codecs
          // into cond_types during ApplyOverlay).
          std::vector<TimelineRecord> tls;
          std::string ignore_err;
          bool has_windows = false;
          if (ovl->ListTimelines(t.condition_type, tls, ignore_err)) {
            for (const auto& tl : tls) {
              std::vector<EffectiveWindow> ws;
              if (ovl->ListWindowsInRange(
                      t.condition_type, tl.timeline, 0, kOpenEndedValidToNs, nullptr, ws, ignore_err) &&
                  !ws.empty()) {
                has_windows = true;
                break;
              }
            }
          }
          if (has_windows) {
            type_set.insert(t.condition_type);
          }
        }
        last_overlay_data_versions.push_back(ovl->DataVersion());
      } else {
        last_overlay_data_versions.push_back(0);
      }
    }
    for (const auto& kv : source_stores) {
      if (kv.second) {
        std::vector<ConditionTypeTraits> ts;
        if (!kv.second->ListRegisteredTypes(ts, error_out)) return false;
        for (const auto& t : ts) type_set.insert(t.condition_type);
      }
    }
    for (const auto& kv : config.spec.bindings) type_set.insert(kv.first);
    for (const auto& kv : ephemeral_overrides) type_set.insert(kv.first);

    active_types.assign(type_set.begin(), type_set.end());
    for (const auto& ctype : active_types) {
      const CondSlotId slot = reg.SlotForType(ctype);
      if (slot == kInvalidCondSlotId) {
        error_out = "unregistered condition_type '" + ctype + "' in store/binding";
        return false;
      }
      type_slots[ctype] = slot;
    }
    return true;
  }

  bool LoadAndCompileWindow(const IConditionsStore& store,
                            const IConditionCodec& codec,
                            const EffectiveWindow& win,
                            CompiledPayloadPtr& out,
                            std::string& error_out) {
    // CS-09: Content-addressed R2 cache keyed by (condition_type, payload_sha256).
    // Never retains R1 ConditionDocument bytes.
    std::string r2_key;
    if (!win.payload_sha256.empty()) {
      r2_key.reserve(win.condition_type.size() + 1U + win.payload_sha256.size());
      r2_key.append(win.condition_type);
      r2_key.push_back('\0');
      r2_key.append(win.payload_sha256);
      const auto mit = r2_map.find(r2_key);
      if (mit != r2_map.end()) {
        out = mit->second->second;
        r2_lru.splice(r2_lru.begin(), r2_lru, mit->second);
        return true;
      }
    }

    ConditionDocument doc;
    if (!store.LoadDocument(win.payload_sha256, win.calibration_json, doc, error_out)) {
      return false;
    }
    if (!codec.Compile(doc, out, error_out)) {
      return false;
    }
    // `doc` (R1) is immediately destroyed on return.
    if (!r2_key.empty() && out != nullptr) {
      r2_lru.emplace_front(r2_key, out);
      r2_map[r2_key] = r2_lru.begin();
      while (r2_lru.size() > kMaxR2CacheEntries) {
        r2_map.erase(r2_lru.back().first);
        r2_lru.pop_back();
      }
    }
    return true;
  }

  bool CheckWalVersionChangedLocked() {
    if (config.mode != ConditionsRuntimeMode::kLiveWalWatch) {
      return false;
    }
    const auto now = std::chrono::steady_clock::now();
    if (wal_poll_initialized && !probe_forced) {
      const auto elapsed_ns =
          std::chrono::duration_cast<std::chrono::nanoseconds>(now - last_wal_poll).count();
      if (elapsed_ns < kWalCooldownNs) {
        return false;
      }
    }
    last_wal_poll = now;
    wal_poll_initialized = true;
    probe_forced = false;

    bool changed = false;
    if (base_store) {
      const std::int64_t dv = base_store->DataVersion();
      if (dv != last_base_data_version) {
        last_base_data_version = dv;
        changed = true;
      }
    }
    for (std::size_t oi = 0U; oi < overlay_stores.size(); ++oi) {
      const auto& ovl = overlay_stores[oi];
      if (!ovl) continue;
      const std::int64_t dv = ovl->DataVersion();
      if (oi >= last_overlay_data_versions.size()) {
        last_overlay_data_versions.resize(oi + 1U, 0);
      }
      if (dv != last_overlay_data_versions[oi]) {
        last_overlay_data_versions[oi] = dv;
        changed = true;
      }
    }
    if (changed) {
      lru.clear();
    }
    return changed;
  }

  bool BuildSliceLocked(std::int64_t utc_ns,
                        double pre_iov_grace_s,
                        std::shared_ptr<const ConditionsSlice>& slice_out,
                        std::string& error_out) {
    auto slice = std::make_shared<ConditionsSlice>();
    slice->slice_from_ns = 0;
    slice->slice_to_ns = kOpenEndedValidToNs;
    slice->receipt.station_id = config.station_id;
    slice->receipt.run_id = config.run_id;
    slice->receipt.query_utc_ns = utc_ns;
    slice->receipt.pre_iov_clamp_status = PreIovClampStatus::kNone;
    slice->receipt.reproducible_grade = true;

    bool any_bracket_interpolated = false;
    bool has_any_overlay_store = false;
    bool any_overlay_tombstone_applied = false;
    std::size_t overlay_winner_count = 0U;
    for (const auto& ovl_sp : overlay_stores) {
      if (ovl_sp) {
        has_any_overlay_store = true;
        break;
      }
    }
    std::int64_t max_clamped_target_from_ns = 0;
    auto& reg = ConditionTypeRegistry::Instance();

    if (active_types.empty() &&
        config.spec.defaults.missing_policy == MissingPolicy::kFailFastProduction) {
      error_out = "ConditionsProvider has zero active condition types under fail_fast policy";
      return false;
    }

    for (const auto& ctype : active_types) {
      const auto codec = reg.FindCodec(ctype);
      if (!codec) {
        error_out = "missing codec for '" + ctype + "'";
        return false;
      }
      const CondSlotId slot = type_slots[ctype];
      const auto bit = config.spec.bindings.find(ctype);
      const bool has_explicit_binding = (bit != config.spec.bindings.end());

      // Resolve effective EvalMode and max_interp_gap_ns.
      ConditionsEvalMode eval_mode = ConditionsEvalMode::kStepHold;
      if (!(config.mode == ConditionsRuntimeMode::kLiveWalWatch && config.live_lock_to_online)) {
        if (has_explicit_binding && bit->second.eval_mode.has_value()) {
          eval_mode = *bit->second.eval_mode;
        } else if (config.spec.defaults.eval_mode == ConditionsEvalMode::kBracketedInterp &&
                   codec->Traits().interp_semantics != InterpSemantics::kDiscreteStep) {
          eval_mode = ConditionsEvalMode::kBracketedInterp;
        }
      }

      std::int64_t max_gap_ns = codec->Traits().default_max_interp_gap_ns;
      if (has_explicit_binding && bit->second.max_interp_gap_s.has_value()) {
        max_gap_ns = static_cast<std::int64_t>(
            std::llround(*bit->second.max_interp_gap_s * 1e9));
      } else if (config.spec.defaults.max_interp_gap_s > 0.0) {
        max_gap_ns = static_cast<std::int64_t>(
            std::llround(config.spec.defaults.max_interp_gap_s * 1e9));
      }

      // Resolve source alias & target timeline / set.
      std::string source_alias =
          (has_explicit_binding && !bit->second.source_alias.empty())
              ? bit->second.source_alias
              : config.spec.defaults.source;
      std::string target_name;
      bool is_set = true;
      if (config.mode == ConditionsRuntimeMode::kLiveWalWatch && config.live_lock_to_online) {
        target_name = kConditionSetLiveOnline;
        is_set = true;
      } else if (has_explicit_binding && !bit->second.timeline.empty()) {
        target_name = bit->second.timeline;
        is_set = false;
      } else if (has_explicit_binding && !bit->second.condition_set.empty()) {
        target_name = bit->second.condition_set;
        is_set = true;
      } else if (!config.spec.defaults.timeline.empty()) {
        target_name = config.spec.defaults.timeline;
        is_set = false;
      } else if (!config.spec.defaults.condition_set.empty()) {
        target_name = config.spec.defaults.condition_set;
        is_set = true;
      } else {
        target_name = kConditionSetLatestReconciled;
        is_set = true;
      }

      std::shared_ptr<const IConditionsStore> p1_store{};
      std::string source_kind = "db";
      std::string source_target = config.db_path.value_or("");
      const bool has_explicit_base =
          (config.db_path.has_value() && !config.db_path->empty()) ||
          (config.mcap_bundle_zstd_bytes.has_value() && !config.mcap_bundle_zstd_bytes->empty()) ||
          (config.package_dir.has_value() && !config.package_dir->empty());
      const bool eff_is_default_src =
          !source_alias.empty() &&
          (!config.spec.defaults.source.empty()
               ? (source_alias == config.spec.defaults.source)
               : (config.spec.sources.size() <= 1U && source_alias == "base"));
      if (source_alias.empty()) {
        p1_store = base_store;
      } else {
        const auto ssit = source_stores.find(source_alias);
        if (ssit != source_stores.end() && ssit->second) {
          p1_store = ssit->second;
        } else if (source_alias == "base" && base_store != nullptr &&
                   config.spec.sources.empty()) {
          p1_store = base_store;
        }
        const auto sit = config.spec.sources.find(source_alias);
        if (sit != config.spec.sources.end()) {
          source_kind = sit->second.kind;
          source_target = sit->second.path;
        }
      }
      if (!source_alias.empty() && !p1_store &&
          ephemeral_overrides.find(ctype) == ephemeral_overrides.end()) {
        error_out = "conditions source alias '" + source_alias +
                    "' has no open store for '" + ctype + "'";
        return false;
      }
      if (p1_store == base_store && has_explicit_base &&
          (source_alias.empty() || eff_is_default_src)) {
        if (config.db_path.has_value() && !config.db_path->empty()) {
          source_kind = "db";
          source_target = *config.db_path;
        } else if (config.package_dir.has_value() && !config.package_dir->empty()) {
          source_kind = "package";
          source_target = *config.package_dir;
        }
      }

      ConditionResolutionEntry entry{};
      entry.condition_type = ctype;
      entry.slot_id = slot;
      entry.source_alias = source_alias;
      entry.source_kind = source_kind;
      entry.source_target = source_target;
      entry.condition_set_or_timeline = target_name;
      entry.resolved_explicitly = has_explicit_binding;
      entry.eval_mode = eval_mode;
      entry.max_interp_gap_ns = max_gap_ns;

      auto query_base_for_overridden = [&]() {
        if (p1_store) {
          std::optional<EffectiveWindow> base_win;
          std::string ignore_err;
          if (p1_store->Resolve(ctype, target_name, is_set, utc_ns, base_win, ignore_err) &&
              base_win.has_value()) {
            entry.overridden_store_window = std::move(base_win);
          }
        }
      };

      // Tier P3: Ephemeral Override.
      const auto oit = ephemeral_overrides.find(ctype);
      if (oit != ephemeral_overrides.end()) {
        slice->SetSlotPayload(slot, oit->second.compiled);
        entry.authority_status = AuthorityStatus::kEphemeralOverride;
        entry.source_kind = "override";
        entry.source_target = oit->second.source_target;
        entry.resolved_explicitly = true;
        entry.window_count = 1U;
        entry.payload_sha256s = {oit->second.sha256};
        slice->receipt.reproducible_grade = false;
        query_base_for_overridden();
        slice->receipt.entries.push_back(std::move(entry));
        continue;
      }

      // P0-1 / P0-2 / P1-2: Resolve ConditionSet & timeline targets across Tier P2 overlays
      // and Tier P1 base cleanly before evaluating Pass 1 & Pass 2.
      std::string p1_target = target_name;
      bool p1_is_set = is_set;
      std::string ovl_fallback_tl = target_name;
      bool ovl_fallback_is_set = is_set;
      ConditionSetRecord base_cs{};
      bool p1_has_set = false;
      const std::map<std::string, std::uint64_t>* p1_cut_override = nullptr;

      auto store_has_timeline = [&](const IConditionsStore& s, std::string_view tl_name) -> bool {
        std::vector<TimelineRecord> tls;
        std::string ignore_err;
        if (!s.ListTimelines(ctype, tls, ignore_err)) return false;
        for (const auto& t : tls) {
          if (t.timeline == tl_name) return true;
        }
        return false;
      };

      if (is_set && target_name != kConditionSetLiveOnline) {
        std::string ignore_err;
        p1_has_set = p1_store && p1_store->GetConditionSet(target_name, base_cs, ignore_err);
        if (p1_has_set) {
          // P0-1: Base-defined ConditionSet (e.g. locked V1) absent from sparse Tier P2 overlay:
          // resolve overlay on base_cs's member timeline (falling back to `reconciled`) rather
          // than passing the base ConditionSet name and failing with `unknown condition_set`.
          const auto mit = base_cs.members.find(ctype);
          ovl_fallback_tl =
              (mit != base_cs.members.end()) ? mit->second : std::string(kTimelineReconciled);
          ovl_fallback_is_set = false;
        } else {
          // CS-02 / P1-2 / P2-1 / R25-P1-1: Overlay-defined ConditionSet absent from p1_store.
          ConditionSetRecord top_ovl_cs{};
          const IConditionsStore* defining_ovl = nullptr;
          for (auto oit_s = overlay_stores.rbegin(); oit_s != overlay_stores.rend(); ++oit_s) {
            if (*oit_s && (*oit_s)->GetConditionSet(target_name, top_ovl_cs, ignore_err)) {
              defining_ovl = oit_s->get();
              break;
            }
          }
          if (defining_ovl != nullptr) {
            const auto mit = top_ovl_cs.members.find(ctype);
            if (mit != top_ovl_cs.members.end()) {
              ovl_fallback_tl = mit->second;
              ovl_fallback_is_set = false;
              if ((p1_store && store_has_timeline(*p1_store, ovl_fallback_tl)) ||
                  ovl_fallback_tl == kTimelineOnline) {
                p1_target = ovl_fallback_tl;
                p1_is_set = false;
              } else {
                std::optional<std::string> parent_tl;
                std::vector<TimelineRecord> ovl_tls;
                if (defining_ovl->ListTimelines(ctype, ovl_tls, ignore_err)) {
                  for (const auto& t : ovl_tls) {
                    if (t.timeline == ovl_fallback_tl && t.parent_timeline.has_value()) {
                      parent_tl = t.parent_timeline;
                      break;
                    }
                  }
                }
                p1_target = parent_tl.value_or(std::string(kTimelineOnline));
                p1_is_set = false;
              }
            } else {
              // P2-1 / P1-2: Partial overlay ConditionSet omitting `ctype` falls back to
              // `reconciled` if p1_store defines it, otherwise `online` (e.g. conditions package).
              ovl_fallback_tl = kTimelineReconciled;
              ovl_fallback_is_set = false;
              p1_target = (p1_store && store_has_timeline(*p1_store, kTimelineReconciled))
                              ? std::string(kTimelineReconciled)
                              : std::string(kTimelineOnline);
              p1_is_set = false;
            }
          }
        }
      }

      auto effective_ovl_target = [&](const IConditionsStore& ovl, std::string& st_target,
                                      bool& st_is_set) {
        st_target = target_name;
        st_is_set = is_set;
        if (is_set && target_name != kConditionSetLiveOnline) {
          ConditionSetRecord dummy_cs{};
          std::string ignore_err;
          if (!ovl.GetConditionSet(target_name, dummy_cs, ignore_err)) {
            st_target = ovl_fallback_tl;
            st_is_set = ovl_fallback_is_set;
          }
        }
        if ((st_is_set && st_target == kConditionSetLiveOnline) ||
            (!st_is_set && st_target == kTimelineOnline)) {
          StationMetaRecord ovl_meta{};
          std::string ignore_err;
          if (ovl.ReadStationMeta(ovl_meta, ignore_err) &&
              ovl_meta.deployment_tier == "candidate_overlay") {
            std::vector<EffectiveWindow> on_wins;
            const bool online_empty =
                !ovl.ListWindowsInRange(ctype, kTimelineOnline, 0, kOpenEndedValidToNs, nullptr,
                                        on_wins, ignore_err) ||
                on_wins.empty();
            if (online_empty) {
              ConditionSetRecord ovl_cs{};
              if (st_is_set && ovl.GetConditionSet(kConditionSetLiveOnline, ovl_cs, ignore_err)) {
                const auto mit = ovl_cs.members.find(ctype);
                if (mit != ovl_cs.members.end() && mit->second != kTimelineOnline) {
                  st_target = mit->second;
                  st_is_set = false;
                  return;
                }
              }
              if (store_has_timeline(ovl, kTimelineReconciled)) {
                st_target = st_is_set ? std::string(kConditionSetLatestReconciled)
                                      : std::string(kTimelineReconciled);
              }
            }
          }
        }
      };

      const std::string orig_p1_target = p1_target;
      const bool orig_p1_is_set = p1_is_set;

      // Helper (CS-01 & P1-1 & Round 4 P1-2): check if overlay store has an active revert_range
      // tombstone at `query_ns` on the resolved timeline, suppressing base_store's child timeline
      // and falling back to parent, while clamping [tomb_from, tomb_to) against any higher-
      // precedence windows in the same overlay.
      auto check_overlay_revert_tombstone_at =
          [&](const IConditionsStore& ovl, const std::string& ovl_target, bool ovl_is_set,
              std::int64_t query_ns, std::string& parent_tl_out, std::int64_t& tomb_from_out,
              std::int64_t& tomb_to_out) -> bool {
        std::string tl_name = ovl_target;
        const std::map<std::string, std::uint64_t>* cut_ptr = nullptr;
        ConditionSetRecord cs{};
        std::string ignore_err;
        if (ovl_is_set) {
          if (ovl_target == kConditionSetLiveOnline) {
            return false;
          }
          if (ovl.GetConditionSet(ovl_target, cs, ignore_err)) {
            if (cs.locked) cut_ptr = &cs.cuts;
            const auto mit = cs.members.find(ctype);
            if (mit != cs.members.end()) {
              tl_name = mit->second;
            } else if (ovl_target == kConditionSetLatestReconciled) {
              tl_name = kTimelineReconciled;
            } else {
              return false;
            }
          } else if (ovl_target == kConditionSetLatestReconciled) {
            tl_name = kTimelineReconciled;
          } else {
            return false;
          }
        }
        if (tl_name == kTimelineOnline || tl_name == kTimelineStaged) {
          return false;
        }
        std::vector<EffectiveWindow> wins;
        if (!ovl.ListWindowsInRange(ctype, tl_name, query_ns, query_ns + 1, cut_ptr, wins,
                                    ignore_err) ||
            wins.empty()) {
          return false;
        }
        const EffectiveWindow* best = nullptr;
        for (const auto& w : wins) {
          if (w.raw_valid_from_ns > query_ns) continue;
          if (w.raw_valid_to_ns.has_value() && *w.raw_valid_to_ns <= query_ns) continue;
          if (best == nullptr ||
              std::tie(w.logical_seq, w.origin_db_uuid, w.origin_seq) >
                  std::tie(best->logical_seq, best->origin_db_uuid, best->origin_seq)) {
            best = &w;
          }
        }
        if (best == nullptr || !best->payload_sha256.empty()) {
          return false;
        }
        std::optional<std::string> parent_tl;
        std::vector<TimelineRecord> tls;
        if (ovl.ListTimelines(ctype, tls, ignore_err)) {
          for (const auto& t : tls) {
            if (t.timeline == tl_name && t.parent_timeline.has_value()) {
              parent_tl = t.parent_timeline;
              break;
            }
          }
        }
        if (!parent_tl.has_value() && p1_store && p1_store->ListTimelines(ctype, tls, ignore_err)) {
          for (const auto& t : tls) {
            if (t.timeline == tl_name && t.parent_timeline.has_value()) {
              parent_tl = t.parent_timeline;
              break;
            }
          }
        }
        parent_tl_out = parent_tl.value_or(std::string(kTimelineOnline));
        tomb_from_out = best->raw_valid_from_ns;
        tomb_to_out = best->raw_valid_to_ns.value_or(kOpenEndedValidToNs);

        // P1-1: Clamp tombstone range against any higher-precedence window in the same overlay
        // on tl_name (or any window on parent_tl_out inside the same overlay) so LRU never skips it.
        const auto best_key = std::tie(best->logical_seq, best->origin_db_uuid, best->origin_seq);
        std::vector<EffectiveWindow> span_wins;
        if (ovl.ListWindowsInRange(ctype, tl_name, tomb_from_out, tomb_to_out, cut_ptr, span_wins,
                                   ignore_err)) {
          for (const auto& w : span_wins) {
            if (std::tie(w.logical_seq, w.origin_db_uuid, w.origin_seq) > best_key) {
              if (w.raw_valid_to_ns.has_value() && *w.raw_valid_to_ns <= query_ns) {
                tomb_from_out = std::max(tomb_from_out, *w.raw_valid_to_ns);
              }
              if (w.raw_valid_from_ns > query_ns) {
                tomb_to_out = std::min(tomb_to_out, w.raw_valid_from_ns);
              }
            }
          }
        }
        if (parent_tl_out != tl_name) {
          std::vector<EffectiveWindow> p_wins;
          if (ovl.ListWindowsInRange(ctype, parent_tl_out, tomb_from_out, tomb_to_out, cut_ptr,
                                     p_wins, ignore_err)) {
            for (const auto& w : p_wins) {
              if (w.raw_valid_to_ns.has_value() && *w.raw_valid_to_ns <= query_ns) {
                tomb_from_out = std::max(tomb_from_out, *w.raw_valid_to_ns);
              }
              if (w.raw_valid_from_ns > query_ns) {
                tomb_to_out = std::min(tomb_to_out, w.raw_valid_from_ns);
              }
            }
          }
        }
        return true;
      };

      // Shared pre-IOV grace forward-clamp helper (respects locked cond_set_cuts & tombstones;
      // works for both step_hold and bracketed_interp).
      auto find_grace_forward_window = [&](const IConditionsStore& st,
                                           const std::string& st_target,
                                           bool st_is_set,
                                           const std::map<std::string, std::uint64_t>* cut_override,
                                           bool is_p1,
                                           std::optional<EffectiveWindow>& win_out,
                                           std::int64_t& eff_from_ns_out) {
        win_out.reset();
        eff_from_ns_out = kOpenEndedValidToNs;
        if (pre_iov_grace_s <= 0.0) {
          return;
        }
        const std::int64_t grace_ns =
            static_cast<std::int64_t>(std::llround(pre_iov_grace_s * 1e9));
        std::string tl_to_scan = st_target;
        std::optional<std::string> parent_to_scan;
        ConditionSetRecord cs{};
        const std::map<std::string, std::uint64_t>* cut_ptr = cut_override;
        if (st_is_set) {
          std::string cs_err;
          if (st.GetConditionSet(st_target, cs, cs_err)) {
            if (cut_ptr == nullptr && cs.locked) {
              cut_ptr = &cs.cuts;
            }
            const auto mit = cs.members.find(ctype);
            if (mit != cs.members.end()) {
              tl_to_scan = mit->second;
            } else if (st_target == kConditionSetLatestReconciled) {
              tl_to_scan = kTimelineReconciled;
            } else {
              return;
            }
          } else if (st_target == kConditionSetLiveOnline) {
            tl_to_scan = kTimelineOnline;
          } else if (st_target == kConditionSetLatestReconciled) {
            tl_to_scan = kTimelineReconciled;
          }
        }
        std::vector<TimelineRecord> tls;
        std::string tl_err;
        if (st.ListTimelines(ctype, tls, tl_err)) {
          for (const auto& t : tls) {
            if (t.timeline == tl_to_scan && t.parent_timeline.has_value()) {
              parent_to_scan = t.parent_timeline;
              break;
            }
          }
        }
        if (!parent_to_scan.has_value() && st_is_set &&
            st_target == kConditionSetLatestReconciled &&
            tl_to_scan != kTimelineOnline) {
          parent_to_scan = std::string(kTimelineOnline);
        }

        std::vector<std::int64_t> cand_ts;
        auto collect_cand_ts = [&](const IConditionsStore& scan_st,
                                   const std::string& tl_name,
                                   const std::map<std::string, std::uint64_t>* scan_cut) {
          std::vector<EffectiveWindow> fwd;
          std::string lerr;
          if (scan_st.ListWindowsInRange(ctype, tl_name, utc_ns, utc_ns + grace_ns + 1, scan_cut,
                                         fwd, lerr)) {
            for (const auto& w : fwd) {
              const std::int64_t wf = std::max(w.from_ns, w.raw_valid_from_ns);
              if (wf > utc_ns && wf <= utc_ns + grace_ns) {
                cand_ts.push_back(wf);
              }
              if (w.raw_valid_to_ns.has_value() && *w.raw_valid_to_ns > utc_ns &&
                  *w.raw_valid_to_ns <= utc_ns + grace_ns) {
                cand_ts.push_back(*w.raw_valid_to_ns);
              }
            }
          }
        };
        collect_cand_ts(st, tl_to_scan, cut_ptr);
        if (parent_to_scan.has_value() && *parent_to_scan != tl_to_scan) {
          collect_cand_ts(st, *parent_to_scan, cut_ptr);
        }
        if (is_p1 && !overlay_stores.empty()) {
          for (const auto& ovl_sp : overlay_stores) {
            if (!ovl_sp) continue;
            std::string ovl_t;
            bool ovl_s = false;
            effective_ovl_target(*ovl_sp, ovl_t, ovl_s);
            std::string ovl_tl = ovl_t;
            const std::map<std::string, std::uint64_t>* ovl_cut = nullptr;
            ConditionSetRecord ocs{};
            std::string ignore_err;
            if (ovl_s) {
              if (ovl_t == kConditionSetLiveOnline) {
                ovl_tl = kTimelineOnline;
              } else if (ovl_sp->GetConditionSet(ovl_t, ocs, ignore_err)) {
                if (ocs.locked) ovl_cut = &ocs.cuts;
                const auto mit = ocs.members.find(ctype);
                if (mit != ocs.members.end()) {
                  ovl_tl = mit->second;
                } else if (ovl_t == kConditionSetLatestReconciled) {
                  ovl_tl = kTimelineReconciled;
                } else {
                  continue;
                }
              } else if (ovl_t == kConditionSetLatestReconciled) {
                ovl_tl = kTimelineReconciled;
              } else {
                continue;
              }
            }
            collect_cand_ts(*ovl_sp, ovl_tl, ovl_cut);
            if (ovl_tl != kTimelineOnline && ovl_tl != kTimelineStaged) {
              collect_cand_ts(*ovl_sp, kTimelineOnline, ovl_cut);
            }
          }
        }
        std::sort(cand_ts.begin(), cand_ts.end());
        cand_ts.erase(std::unique(cand_ts.begin(), cand_ts.end()), cand_ts.end());

        for (std::int64_t t_cand : cand_ts) {
          std::optional<EffectiveWindow> cand_win;
          std::string rerr;
          bool handled_by_ovl = false;
          if (is_p1 && !overlay_stores.empty()) {
            for (auto oit_s = overlay_stores.rbegin(); oit_s != overlay_stores.rend(); ++oit_s) {
              if (!*oit_s) continue;
              std::string ovl_t;
              bool ovl_s = false;
              effective_ovl_target(**oit_s, ovl_t, ovl_s);
              std::optional<EffectiveWindow> ovl_w;
              std::string oerr;
              if ((*oit_s)->Resolve(ctype, ovl_t, ovl_s, t_cand, ovl_w, oerr) &&
                  ovl_w.has_value() && !ovl_w->payload_sha256.empty()) {
                // Shadowed by an overlay put_window at t_cand; skip p1 at t_cand.
                handled_by_ovl = true;
                break;
              }
              std::string rev_parent;
              std::int64_t tf = 0, tt = kOpenEndedValidToNs;
              if (check_overlay_revert_tombstone_at(**oit_s, ovl_t, ovl_s, t_cand, rev_parent, tf,
                                                    tt)) {
                const std::map<std::string, std::uint64_t>* eff_cut =
                    (cut_override != nullptr)
                        ? cut_override
                        : ((p1_has_set && base_cs.locked) ? &base_cs.cuts : nullptr);
                if (!detail::ResolveTimelineWithCut(st, ctype, rev_parent, eff_cut, t_cand,
                                                    cand_win, rerr)) {
                  cand_win.reset();
                }
                handled_by_ovl = true;
                break;
              }
            }
          }
          if (!handled_by_ovl) {
            const bool ok =
                (cut_override != nullptr)
                    ? detail::ResolveTimelineWithCut(st, ctype, tl_to_scan, cut_override, t_cand,
                                                     cand_win, rerr)
                    : st.Resolve(ctype, st_target, st_is_set, t_cand, cand_win, rerr);
            if (!ok) {
              cand_win.reset();
            }
          }
          if (cand_win.has_value() && !cand_win->payload_sha256.empty()) {
            eff_from_ns_out = std::max(cand_win->from_ns, t_cand);
            win_out = std::move(cand_win);
            return;
          }
        }
      };

      // P1-3 & Round 7 P1-4: Check whether any higher-precedence Tier P2 overlay has an active,
      // non-reverted window inside (before_ns, after_ns) so kBracketedInterp on p1_store never
      // interpolates across it, while reverted overlay boxcars still preserve Backfill o Revert == Identity.
      auto overlay_intervenes_in_bracket = [&](std::int64_t before_ns,
                                               std::int64_t after_ns) -> bool {
        for (const auto& ovl_sp : overlay_stores) {
          if (!ovl_sp) continue;
          std::string ovl_t;
          bool ovl_s = false;
          effective_ovl_target(*ovl_sp, ovl_t, ovl_s);
          std::string ovl_tl = ovl_t;
          const std::map<std::string, std::uint64_t>* ovl_cut = nullptr;
          ConditionSetRecord ocs{};
          std::string ignore_err;
          if (ovl_s) {
            if (ovl_t == kConditionSetLiveOnline) {
              ovl_tl = kTimelineOnline;
            } else if (ovl_sp->GetConditionSet(ovl_t, ocs, ignore_err)) {
              if (ocs.locked) ovl_cut = &ocs.cuts;
              const auto mit = ocs.members.find(ctype);
              if (mit != ocs.members.end()) {
                ovl_tl = mit->second;
              } else if (ovl_t == kConditionSetLatestReconciled) {
                ovl_tl = kTimelineReconciled;
              } else {
                continue;
              }
            } else if (ovl_t == kConditionSetLatestReconciled) {
              ovl_tl = kTimelineReconciled;
            } else {
              continue;
            }
          }
          auto span_has_active_overlay_window = [&](std::string_view tl_scan) -> bool {
            std::vector<EffectiveWindow> ovl_mid;
            std::string lerr;
            if (!ovl_sp->ListWindowsInRange(ctype, tl_scan, before_ns, after_ns, ovl_cut,
                                            ovl_mid, lerr) ||
                ovl_mid.empty()) {
              return false;
            }
            std::vector<std::int64_t> seg_pts;
            seg_pts.reserve(ovl_mid.size() * 2U + 2U);
            seg_pts.push_back(before_ns);
            seg_pts.push_back(after_ns);
            for (const auto& ow : ovl_mid) {
              const std::int64_t wf = std::max(before_ns, ow.raw_valid_from_ns);
              const std::int64_t wt = std::min(after_ns, ow.raw_valid_to_ns.value_or(after_ns));
              if (wt > wf) {
                seg_pts.push_back(wf);
                seg_pts.push_back(wt);
              }
            }
            std::sort(seg_pts.begin(), seg_pts.end());
            seg_pts.erase(std::unique(seg_pts.begin(), seg_pts.end()), seg_pts.end());
            for (std::size_t pi = 0U; pi + 1U < seg_pts.size(); ++pi) {
              const std::int64_t q = seg_pts[pi];
              const EffectiveWindow* best_ow = nullptr;
              for (const auto& ow : ovl_mid) {
                if (ow.raw_valid_from_ns > q) continue;
                if (ow.raw_valid_to_ns.has_value() && *ow.raw_valid_to_ns <= q) continue;
                if (best_ow == nullptr ||
                    std::tie(ow.logical_seq, ow.origin_db_uuid, ow.origin_seq) >
                        std::tie(best_ow->logical_seq, best_ow->origin_db_uuid,
                                 best_ow->origin_seq)) {
                  best_ow = &ow;
                }
              }
              if (best_ow != nullptr && !best_ow->payload_sha256.empty()) {
                return true;
              }
            }
            return false;
          };
          if (span_has_active_overlay_window(ovl_tl)) {
            return true;
          }
          if (ovl_tl != kTimelineOnline && ovl_tl != kTimelineStaged &&
              span_has_active_overlay_window(kTimelineOnline)) {
            return true;
          }
        }
        return false;
      };

      // Helper to resolve from a store (either Tier P2 overlay or Tier P1 base).
      auto try_resolve_store = [&](const IConditionsStore& st, AuthorityStatus auth,
                                   const std::string& st_target, bool st_is_set,
                                   bool allow_grace,
                                   const std::map<std::string, std::uint64_t>* cut_override,
                                   bool is_p1, bool& resolved_out) -> bool {
        resolved_out = false;
        if (eval_mode == ConditionsEvalMode::kBracketedInterp && codec->Traits().supports_interp &&
            !allow_grace) {
          std::optional<BracketedWindows> bw;
          const bool ok =
              (cut_override != nullptr)
                  ? detail::ResolveBracketedWithCut(st, ctype, st_target, cut_override, utc_ns,
                                                    max_gap_ns, bw, error_out)
                  : st.ResolveBracketed(ctype, st_target, st_is_set, utc_ns, max_gap_ns, bw,
                                        error_out);
          if (!ok) {
            return false;
          }
          if (!bw.has_value()) {
            return true;
          }
          CompiledPayloadPtr before_r2;
          if (!LoadAndCompileWindow(st, *codec, bw->before, before_r2, error_out)) {
            return false;
          }
          CompiledPayloadPtr final_r2 = before_r2;
          entry.payload_sha256s.push_back(bw->before.payload_sha256);
          entry.window_count = 1U;

          bool slot_interpolated = false;
          if (bw->can_interpolate && bw->after.has_value() &&
              bw->after->from_ns > bw->before.from_ns) {
            const bool blocked_by_ovl =
                is_p1 && overlay_intervenes_in_bracket(bw->before.from_ns, bw->after->from_ns);
            if (!blocked_by_ovl) {
              CompiledPayloadPtr after_r2;
              if (!LoadAndCompileWindow(st, *codec, *bw->after, after_r2, error_out)) {
                return false;
              }
              if (codec->DiscreteStateEqual(before_r2.get(), after_r2.get())) {
                const double alpha =
                    static_cast<double>(utc_ns - bw->before.from_ns) /
                    static_cast<double>(bw->after->from_ns - bw->before.from_ns);
                CompiledPayloadPtr interp_r2;
                if (codec->Interpolate(before_r2.get(), after_r2.get(), alpha, interp_r2,
                                       error_out)) {
                  final_r2 = std::move(interp_r2);
                  entry.payload_sha256s.push_back(bw->after->payload_sha256);
                  entry.window_count = 2U;
                  slot_interpolated = true;
                  any_bracket_interpolated = true;
                }
              }
            }
          }
          slice->SetSlotPayload(slot, std::move(final_r2));
          entry.authority_status = auth;
          entry.active_window = bw->before;
          if (!slot_interpolated) {
            slice->slice_from_ns = std::max(slice->slice_from_ns, bw->before.from_ns);
            slice->slice_to_ns = std::min(slice->slice_to_ns, bw->before.to_ns);
          }
          resolved_out = true;
          return true;
        }

        // step_hold exact or grace forward-clamped (Pass 1 only; Pass 2 resolves via
        // find_grace_forward_window directly across all stores).
        std::optional<EffectiveWindow> win;
        if (!allow_grace) {
          const bool ok =
              (cut_override != nullptr)
                  ? detail::ResolveTimelineWithCut(st, ctype, st_target, cut_override, utc_ns, win,
                                                   error_out)
                  : st.Resolve(ctype, st_target, st_is_set, utc_ns, win, error_out);
          if (!ok) {
            return false;
          }
        } else {
          std::int64_t eff_from = kOpenEndedValidToNs;
          find_grace_forward_window(st, st_target, st_is_set, cut_override, is_p1, win, eff_from);
          if (win.has_value()) {
            slice->pre_iov_clamp_status = PreIovClampStatus::kClampedForward;
            slice->receipt.pre_iov_clamp_status = PreIovClampStatus::kClampedForward;
            slice->receipt.reproducible_grade = false;
            slice->slice_from_ns = std::max(slice->slice_from_ns, utc_ns);
            slice->slice_to_ns = std::min(slice->slice_to_ns, eff_from);
            max_clamped_target_from_ns = std::max(max_clamped_target_from_ns, eff_from);
          }
        }
        if (!win.has_value()) {
          return true;
        }
        CompiledPayloadPtr r2;
        if (!LoadAndCompileWindow(st, *codec, *win, r2, error_out)) {
          return false;
        }
        slice->SetSlotPayload(slot, std::move(r2));
        entry.authority_status = auth;
        entry.window_count = 1U;
        entry.payload_sha256s.push_back(win->payload_sha256);
        entry.active_window = win;
        if (win->from_ns <= utc_ns) {
          slice->slice_from_ns = std::max(slice->slice_from_ns, win->from_ns);
          slice->slice_to_ns = std::min(slice->slice_to_ns, win->to_ns);
        }
        resolved_out = true;
        return true;
      };

      auto clamp_against_overlay_bounds = [&](const IConditionsStore& hi_ovl,
                                              const std::string& hi_target,
                                              bool hi_is_set) {
        std::string hi_tl = hi_target;
        const std::map<std::string, std::uint64_t>* cut_ptr = nullptr;
        ConditionSetRecord cs{};
        std::string ignore_err;
        if (hi_is_set) {
          if (hi_target == kConditionSetLiveOnline) {
            hi_tl = kTimelineOnline;
          } else if (hi_ovl.GetConditionSet(hi_target, cs, ignore_err)) {
            if (cs.locked) cut_ptr = &cs.cuts;
            const auto mit = cs.members.find(ctype);
            if (mit != cs.members.end()) {
              hi_tl = mit->second;
            } else if (hi_target == kConditionSetLatestReconciled) {
              hi_tl = kTimelineReconciled;
            } else {
              return;
            }
          } else if (hi_target == kConditionSetLatestReconciled) {
            hi_tl = kTimelineReconciled;
          } else {
            return;
          }
        }
        auto clamp_tl = [&](std::string_view tl_name) {
          std::vector<EffectiveWindow> ovl_wins;
          if (!hi_ovl.ListWindowsInRange(ctype, tl_name, slice->slice_from_ns, slice->slice_to_ns,
                                         cut_ptr, ovl_wins, ignore_err)) {
            return;
          }
          for (const auto& ow : ovl_wins) {
            if (ow.raw_valid_to_ns.has_value() && *ow.raw_valid_to_ns <= utc_ns) {
              slice->slice_from_ns = std::max(slice->slice_from_ns, *ow.raw_valid_to_ns);
            }
            if (ow.raw_valid_from_ns > utc_ns) {
              slice->slice_to_ns = std::min(slice->slice_to_ns, ow.raw_valid_from_ns);
            }
          }
        };
        clamp_tl(hi_tl);
        if (hi_tl != kTimelineOnline && hi_tl != kTimelineStaged) {
          clamp_tl(kTimelineOnline);
        }
      };

      bool resolved = false;
      // Pass 1 (P1-2): Strict in-IOV resolution across Tier P2 overlays -> Tier P1 base first.
      std::size_t winning_or_reverted_rev_idx = overlay_stores.size();
      std::size_t rev_idx = 0U;
      for (auto oit_s = overlay_stores.rbegin(); oit_s != overlay_stores.rend(); ++oit_s, ++rev_idx) {
        if (!*oit_s) continue;
        std::string st_target;
        bool st_is_set = is_set;
        effective_ovl_target(**oit_s, st_target, st_is_set);
        if (!try_resolve_store(**oit_s, AuthorityStatus::kCandidateOverlay, st_target, st_is_set,
                               /*allow_grace=*/false, /*cut_override=*/nullptr, /*is_p1=*/false,
                               resolved)) {
          return false;
        }
        if (resolved) {
          winning_or_reverted_rev_idx = rev_idx;
          ++overlay_winner_count;
          slice->receipt.reproducible_grade = false;
          query_base_for_overridden();
          slice->receipt.entries.push_back(std::move(entry));
          break;
        }
        std::string rev_parent;
        std::int64_t tomb_from = 0, tomb_to = kOpenEndedValidToNs;
        if (check_overlay_revert_tombstone_at(**oit_s, st_target, st_is_set, utc_ns, rev_parent,
                                              tomb_from, tomb_to)) {
          winning_or_reverted_rev_idx = rev_idx;
          any_overlay_tombstone_applied = true;
          p1_target = std::move(rev_parent);
          p1_is_set = false;
          if (p1_has_set && base_cs.locked) {
            p1_cut_override = &base_cs.cuts;
          }
          slice->receipt.reproducible_grade = false;
          slice->slice_from_ns = std::max(slice->slice_from_ns, tomb_from);
          slice->slice_to_ns = std::min(slice->slice_to_ns, tomb_to);
          break;
        }
      }
      // Clamp slice bounds against any higher-precedence overlays that missed at utc_ns
      // so future overlay puts/tombstones inside [slice_from, slice_to) are never shadowed by LRU.
      {
        std::size_t k = 0U;
        for (auto oit_s = overlay_stores.rbegin();
             oit_s != overlay_stores.rend() && k < winning_or_reverted_rev_idx; ++oit_s, ++k) {
          if (!*oit_s) continue;
          std::string st_target;
          bool st_is_set = is_set;
          effective_ovl_target(**oit_s, st_target, st_is_set);
          clamp_against_overlay_bounds(**oit_s, st_target, st_is_set);
        }
      }
      if (resolved) {
        continue;
      }

      // Tier P1 strict in-IOV check
      if (p1_store) {
        if (!try_resolve_store(*p1_store, AuthorityStatus::kAuthoritativeStore, p1_target,
                               p1_is_set, /*allow_grace=*/false, p1_cut_override, /*is_p1=*/true,
                               resolved)) {
          return false;
        }
        if (resolved) {
          slice->receipt.entries.push_back(std::move(entry));
          continue;
        }
      }

      // Pass 2 (Round 4 P1-2, P1-3 & Round 3 P1-4): Only if NO store matched strictly in-IOV,
      // apply pre_iov_grace_s across ALL Tier P2 overlays (even if revert_range covered utc_ns)
      // AND Tier P1 base (checking overlay revert_range tombstones at candidate t_cand), and pick
      // the strictly earliest effective candidate start!
      if (!resolved && pre_iov_grace_s > 0.0) {
        std::optional<EffectiveWindow> best_win;
        std::int64_t best_from_ns = kOpenEndedValidToNs;
        const IConditionsStore* best_store = nullptr;
        AuthorityStatus best_auth = AuthorityStatus::kAuthoritativeStore;
        bool best_is_p1 = true;

        for (auto oit_s = overlay_stores.rbegin(); oit_s != overlay_stores.rend(); ++oit_s) {
          if (!*oit_s) continue;
          std::string st_target;
          bool st_is_set = is_set;
          effective_ovl_target(**oit_s, st_target, st_is_set);
          std::optional<EffectiveWindow> cand_win;
          std::int64_t cand_from = kOpenEndedValidToNs;
          find_grace_forward_window(**oit_s, st_target, st_is_set, nullptr, /*is_p1=*/false,
                                    cand_win, cand_from);
          if (cand_win.has_value() && (!best_win.has_value() || cand_from < best_from_ns)) {
            best_win = std::move(cand_win);
            best_from_ns = cand_from;
            best_store = oit_s->get();
            best_auth = AuthorityStatus::kCandidateOverlay;
            best_is_p1 = false;
          }
        }
        if (p1_store) {
          std::optional<EffectiveWindow> cand_win;
          std::int64_t cand_from = kOpenEndedValidToNs;
          const std::map<std::string, std::uint64_t>* p1_cut =
              (p1_has_set && base_cs.locked) ? &base_cs.cuts : p1_cut_override;
          find_grace_forward_window(*p1_store, orig_p1_target, orig_p1_is_set, p1_cut,
                                    /*is_p1=*/true, cand_win, cand_from);
          if (cand_win.has_value() && (!best_win.has_value() || cand_from < best_from_ns)) {
            best_win = std::move(cand_win);
            best_from_ns = cand_from;
            best_store = p1_store.get();
            best_auth = AuthorityStatus::kAuthoritativeStore;
            best_is_p1 = true;
          }
        }
        if (best_win.has_value() && best_store != nullptr) {
          CompiledPayloadPtr r2;
          if (!LoadAndCompileWindow(*best_store, *codec, *best_win, r2, error_out)) {
            return false;
          }
          slice->SetSlotPayload(slot, std::move(r2));
          slice->pre_iov_clamp_status = PreIovClampStatus::kClampedForward;
          slice->receipt.pre_iov_clamp_status = PreIovClampStatus::kClampedForward;
          slice->receipt.reproducible_grade = false;
          slice->slice_from_ns = std::max(slice->slice_from_ns, utc_ns);
          slice->slice_to_ns = std::min(slice->slice_to_ns, best_from_ns);
          max_clamped_target_from_ns = std::max(max_clamped_target_from_ns, best_from_ns);

          entry.authority_status = best_auth;
          entry.window_count = 1U;
          entry.payload_sha256s.push_back(best_win->payload_sha256);
          entry.active_window = std::move(best_win);
          if (!best_is_p1) {
            ++overlay_winner_count;
            query_base_for_overridden();
          }
          slice->receipt.entries.push_back(std::move(entry));
          continue;
        }
      }

      // Missing policy check
      if (config.spec.defaults.missing_policy == MissingPolicy::kAllowSyntheticDefaults) {
        CompiledPayloadPtr synth;
        std::string synth_sha;
        if (!detail::SynthesizeDefaultCompiled(ctype, synth, synth_sha, error_out)) {
          return false;
        }
        slice->SetSlotPayload(slot, std::move(synth));
        entry.authority_status = AuthorityStatus::kSyntheticUninitialized;
        entry.window_count = 0U;
        entry.payload_sha256s.push_back(synth_sha);
        slice->receipt.reproducible_grade = false;
        slice->receipt.warnings.push_back("synthesized default for missing condition_type '" +
                                          ctype + "'");
        slice->receipt.entries.push_back(std::move(entry));
        continue;
      }

      error_out = "missing authoritative condition window for '" + ctype + "' at utc_ns=" +
                  std::to_string(utc_ns);
      return false;
    }

    if (has_any_overlay_store && overlay_winner_count == 0U && !any_overlay_tombstone_applied) {
      std::ostringstream woss;
      woss << "candidate overlay store configured (" << overlay_stores.size()
           << ") resolved 0 active windows at query_utc_ns=" << utc_ns
           << " (verify overlay IOV valid_from_ns or condition_set)";
      slice->receipt.warnings.push_back(woss.str());
    }

    if (any_bracket_interpolated) {
      slice->slice_from_ns = utc_ns;
      slice->slice_to_ns = (utc_ns < kOpenEndedValidToNs) ? (utc_ns + 1) : kOpenEndedValidToNs;
    } else if (slice->slice_to_ns <= slice->slice_from_ns) {
      slice->slice_from_ns = utc_ns;
      slice->slice_to_ns = (utc_ns < kOpenEndedValidToNs) ? (utc_ns + 1) : kOpenEndedValidToNs;
    }

    // Evaluate all registered derivations once per bracket.
    for (const auto& deriv_id : reg.ListDerivationIds()) {
      const auto deriv = reg.FindDerivation(deriv_id);
      if (!deriv) continue;
      const auto inp_types = deriv->InputTypes();
      std::vector<const void*> ptrs;
      ptrs.reserve(inp_types.size());
      bool has_any = false;
      for (const auto itype : inp_types) {
        const CondSlotId s = reg.SlotForType(itype);
        const auto raw = slice->GetRaw(s);
        if (raw) has_any = true;
        ptrs.push_back(raw.get());
      }
      if (!has_any) continue;

      // Only run built-in derivations when their required primary inputs are present.
      bool can_run = true;
      if (deriv_id == PlanarEffectiveGeometry::kDerivationId && ptrs[0] == nullptr) {
        can_run = false;
      } else if (deriv_id == PlanarGasGainTable::kDerivationId &&
                 (ptrs.size() < 2U || ptrs[0] == nullptr || ptrs[1] == nullptr)) {
        can_run = false;
      } else if (deriv_id == StationFrameChain::kDerivationId &&
                 (ptrs.size() < 2U || (ptrs[0] == nullptr && ptrs[1] == nullptr &&
                                       (ptrs.size() < 3U || ptrs[2] == nullptr)))) {
        can_run = false;
      }
      if (!can_run) continue;

      CompiledPayloadPtr derived_out;
      std::string derr;
      if (deriv->Derive(ptrs, derived_out, derr) && derived_out) {
        slice->SetDerivedPayload(deriv_id, std::move(derived_out));
      }
    }

    // Compute slice digest SHA-256.
    std::ostringstream digest_in;
    for (const auto& e : slice->receipt.entries) {
      digest_in << e.condition_type << '|' << ToString(e.eval_mode) << '|'
                << ToString(e.authority_status);
      for (const auto& s : e.payload_sha256s) {
        digest_in << '|' << s;
      }
      digest_in << '\n';
    }
    (void)Sha256Hex(digest_in.str(), slice->slice_digest_sha256);

    CachedEpoch ce{};
    ce.slice = slice;
    ce.exact_ts_only = any_bracket_interpolated;
    ce.exact_ts_ns = utc_ns;
    ce.max_clamped_target_from_ns = max_clamped_target_from_ns;
    lru.push_front(std::move(ce));
    while (lru.size() > kMaxLruEpochs) {
      lru.pop_back();
    }

    slice_out = std::move(slice);
    return true;
  }
};

ConditionsProvider::ConditionsProvider() : impl_(std::make_unique<Impl>()) {}
ConditionsProvider::~ConditionsProvider() = default;
ConditionsProvider::ConditionsProvider(ConditionsProvider&&) noexcept = default;
ConditionsProvider& ConditionsProvider::operator=(ConditionsProvider&&) noexcept = default;

bool ConditionsProvider::Open(const ConditionsBindingConfig& raw_config,
                              std::unique_ptr<ConditionsProvider>& out,
                              std::string& error_out) {
  error_out.clear();
  out.reset();
  RegisterBuiltinConditionTypes();

  ConditionsBindingConfig config = raw_config;
  if (config.db_path.has_value() && !config.db_path->empty()) {
    config.db_path = ResolveConditionsDbFilePath(*config.db_path, false);
  }
  for (auto& ov : config.candidate_overlay_paths) {
    if (!ov.empty()) {
      ov = ResolveConditionsDbFilePath(ov, false);
    }
  }
  for (auto& kv : config.spec.sources) {
    if (kv.second.kind == "db" && !kv.second.path.empty()) {
      kv.second.path = ResolveConditionsDbFilePath(kv.second.path, false);
    }
  }

  std::shared_ptr<const IConditionsStore> base;
  std::vector<std::shared_ptr<const IConditionsStore>> overlays;
  std::map<std::string, std::shared_ptr<const IConditionsStore>> extra_stores;

  if (config.db_path.has_value() && !config.db_path->empty()) {
    if (!detail::OpenSqliteReadOnly(*config.db_path, base, error_out)) {
      return false;
    }
  } else if (config.mcap_bundle_zstd_bytes.has_value() &&
             !config.mcap_bundle_zstd_bytes->empty()) {
    if (!detail::OpenSqliteInMemoryFromZstd(*config.mcap_bundle_zstd_bytes, base, error_out)) {
      return false;
    }
  } else if (config.package_dir.has_value() && !config.package_dir->empty()) {
    if (!detail::OpenPackageAsInMemoryStore(*config.package_dir, config.station_id, base,
                                            error_out)) {
      return false;
    }
  }

  auto is_effective_default_alias = [&](const std::string& alias) -> bool {
    if (!config.spec.defaults.source.empty()) {
      return alias == config.spec.defaults.source;
    }
    return config.spec.sources.size() <= 1U && alias == "base";
  };
  for (const auto& kv : config.spec.sources) {
    const auto& src = kv.second;
    const bool matches_explicit_base =
        src.path.empty() ||
        (config.db_path.has_value() && !config.db_path->empty() && src.path == *config.db_path) ||
        (config.package_dir.has_value() && !config.package_dir->empty() &&
         src.path == *config.package_dir);
    if (base != nullptr && is_effective_default_alias(src.alias) && matches_explicit_base) {
      extra_stores[src.alias] = base;
      continue;
    }
    std::shared_ptr<const IConditionsStore> s;
    if (src.kind == "db") {
      if (!detail::OpenSqliteReadOnly(src.path, s, error_out)) return false;
      extra_stores[src.alias] = s;
      if (!base && (config.spec.defaults.source == src.alias ||
                    (config.spec.defaults.source.empty() && config.spec.sources.size() == 1U))) {
        base = s;
      }
    } else if (src.kind == "package") {
      if (!detail::OpenPackageAsInMemoryStore(src.path, config.station_id, s, error_out)) {
        return false;
      }
      extra_stores[src.alias] = s;
      if (!base && (config.spec.defaults.source == src.alias ||
                    (config.spec.defaults.source.empty() && config.spec.sources.size() == 1U))) {
        base = s;
      }
    }
  }

  overlays.reserve(config.candidate_overlay_paths.size());
  for (const auto& ovl_path : config.candidate_overlay_paths) {
    if (ovl_path.empty()) continue;
    std::shared_ptr<const IConditionsStore> ovl;
    if (!detail::OpenSqliteReadOnly(ovl_path, ovl, error_out)) {
      return false;
    }
    overlays.push_back(std::move(ovl));
  }

  auto prov = std::make_unique<ConditionsProvider>();
  prov->impl_->config = config;
  prov->impl_->base_store = std::move(base);
  prov->impl_->overlay_stores = std::move(overlays);
  prov->impl_->source_stores = std::move(extra_stores);
  if (!prov->impl_->InitAndValidate(error_out)) {
    return false;
  }
  out = std::move(prov);
  return true;
}

bool ConditionsProvider::OpenFromStores(const ConditionsBindingConfig& raw_config,
                                        std::shared_ptr<const IConditionsStore> base_store,
                                        std::shared_ptr<const IConditionsStore> overlay_store,
                                        std::unique_ptr<ConditionsProvider>& out,
                                        std::string& error_out) {
  error_out.clear();
  out.reset();
  RegisterBuiltinConditionTypes();

  ConditionsBindingConfig config = raw_config;
  if (config.db_path.has_value() && !config.db_path->empty()) {
    config.db_path = ResolveConditionsDbFilePath(*config.db_path, false);
  }
  for (auto& ov : config.candidate_overlay_paths) {
    if (!ov.empty()) {
      ov = ResolveConditionsDbFilePath(ov, false);
    }
  }
  for (auto& kv : config.spec.sources) {
    if (kv.second.kind == "db" && !kv.second.path.empty()) {
      kv.second.path = ResolveConditionsDbFilePath(kv.second.path, false);
    }
  }

  std::shared_ptr<const IConditionsStore> base = std::move(base_store);
  std::map<std::string, std::shared_ptr<const IConditionsStore>> extra_stores;
  const bool has_explicit_base_override =
      (config.db_path.has_value() && !config.db_path->empty()) ||
      (config.mcap_bundle_zstd_bytes.has_value() && !config.mcap_bundle_zstd_bytes->empty()) ||
      (config.package_dir.has_value() && !config.package_dir->empty());

  // Round 7 P1-3: Strict explicit multi-source config (unset db_path/package/mcap,
  // defaults.source="", >=2 sources) must not silently keep base_store fallback, matching Open().
  if (!has_explicit_base_override && config.spec.defaults.source.empty() &&
      config.spec.sources.size() >= 2U) {
    base.reset();
  }

  auto is_effective_default_alias = [&](const std::string& alias) -> bool {
    if (!config.spec.defaults.source.empty()) {
      return alias == config.spec.defaults.source;
    }
    return config.spec.sources.size() <= 1U && alias == "base";
  };
  for (const auto& kv : config.spec.sources) {
    const auto& src = kv.second;
    const bool is_default_alias = is_effective_default_alias(src.alias);
    const bool matches_explicit_base =
        src.path.empty() ||
        (config.db_path.has_value() && !config.db_path->empty() && src.path == *config.db_path) ||
        (config.package_dir.has_value() && !config.package_dir->empty() &&
         src.path == *config.package_dir);
    if (base != nullptr && is_default_alias && matches_explicit_base) {
      extra_stores[src.alias] = base;
      continue;
    }
    std::shared_ptr<const IConditionsStore> s;
    if (src.kind == "db") {
      if (!detail::OpenSqliteReadOnly(src.path, s, error_out)) return false;
      extra_stores[src.alias] = s;
      const bool should_set_base =
          (!base && (config.spec.defaults.source == src.alias ||
                     (config.spec.defaults.source.empty() && config.spec.sources.size() == 1U))) ||
          (base != nullptr && !has_explicit_base_override && !src.path.empty() &&
           is_default_alias);
      if (should_set_base) {
        base = s;
      }
    } else if (src.kind == "package") {
      if (!detail::OpenPackageAsInMemoryStore(src.path, config.station_id, s, error_out)) {
        return false;
      }
      extra_stores[src.alias] = s;
      const bool should_set_base =
          (!base && (config.spec.defaults.source == src.alias ||
                     (config.spec.defaults.source.empty() && config.spec.sources.size() == 1U))) ||
          (base != nullptr && !has_explicit_base_override && !src.path.empty() &&
           is_default_alias);
      if (should_set_base) {
        base = s;
      }
    }
  }

  std::vector<std::shared_ptr<const IConditionsStore>> overlays;
  if (overlay_store != nullptr) {
    overlays.push_back(std::move(overlay_store));
  } else {
    overlays.reserve(config.candidate_overlay_paths.size());
    for (const auto& ovl_path : config.candidate_overlay_paths) {
      if (ovl_path.empty()) continue;
      std::shared_ptr<const IConditionsStore> ovl;
      if (!detail::OpenSqliteReadOnly(ovl_path, ovl, error_out)) {
        return false;
      }
      overlays.push_back(std::move(ovl));
    }
  }
  auto prov = std::make_unique<ConditionsProvider>();
  prov->impl_->config = config;
  prov->impl_->base_store = std::move(base);
  prov->impl_->overlay_stores = std::move(overlays);
  prov->impl_->source_stores = std::move(extra_stores);
  if (!prov->impl_->InitAndValidate(error_out)) {
    return false;
  }
  out = std::move(prov);
  return true;
}

CondSlotId ConditionsProvider::ResolveSlot(std::string_view condition_type) const {
  return ConditionTypeRegistry::Instance().SlotForType(condition_type);
}

bool ConditionsProvider::AcquireSlice(std::int64_t utc_ns,
                                      std::shared_ptr<const ConditionsSlice>& slice_out,
                                      std::string& error_out,
                                      double pre_iov_grace_s) {
  error_out.clear();
  slice_out.reset();
  if (!impl_) {
    error_out = "ConditionsProvider is moved-from";
    return false;
  }

  std::lock_guard<std::mutex> lock(impl_->mu);
  (void)impl_->CheckWalVersionChangedLocked();

  const std::int64_t query_grace_ns =
      (pre_iov_grace_s > 0.0) ? static_cast<std::int64_t>(std::llround(pre_iov_grace_s * 1e9)) : 0;

  for (auto it = impl_->lru.begin(); it != impl_->lru.end(); ++it) {
    const bool hit = it->exact_ts_only ? (it->exact_ts_ns == utc_ns) : it->slice->Covers(utc_ns);
    if (!hit) {
      continue;
    }
    if (it->slice->pre_iov_clamp_status == PreIovClampStatus::kClampedForward) {
      if (pre_iov_grace_s <= 0.0 ||
          (it->max_clamped_target_from_ns - utc_ns) > query_grace_ns) {
        continue;
      }
    }
    ++impl_->hits;
    slice_out = it->slice;
    impl_->lru.splice(impl_->lru.begin(), impl_->lru, it);
    return true;
  }

  ++impl_->misses;
  return impl_->BuildSliceLocked(utc_ns, pre_iov_grace_s, slice_out, error_out);
}

bool ConditionsProvider::ProbeNow(std::string& error_out) {
  error_out.clear();
  if (!impl_) {
    error_out = "ConditionsProvider is moved-from";
    return false;
  }
  std::lock_guard<std::mutex> lock(impl_->mu);
  impl_->probe_forced = true;
  (void)impl_->CheckWalVersionChangedLocked();
  return true;
}

bool ConditionsProvider::ExplainReceipt(std::int64_t utc_ns,
                                        ConditionsReceipt& receipt_out,
                                        std::string& error_out,
                                        double pre_iov_grace_s) {
  std::shared_ptr<const ConditionsSlice> slice;
  if (!AcquireSlice(utc_ns, slice, error_out, pre_iov_grace_s)) {
    return false;
  }
  receipt_out = slice->receipt;
  return true;
}

std::uint64_t ConditionsProvider::cache_hits() const noexcept {
  if (!impl_) return 0U;
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->hits;
}

std::uint64_t ConditionsProvider::cache_misses() const noexcept {
  if (!impl_) return 0U;
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->misses;
}

std::size_t ConditionsProvider::cached_epoch_count() const noexcept {
  if (!impl_) return 0U;
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->lru.size();
}

}  // namespace muon::conditions::v3
