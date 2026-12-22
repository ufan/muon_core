#include "muon/conditions/v3/provider.hh"

#include <dlfcn.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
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

// Dynamic late-binding bridge to S1-W1 (store.cc) and S1-W3 (baseline_generator.cc) inside
// libmuon_core_conditions.so so S1-W2 builds and tests cleanly both standalone and merged.
struct StoreRuntimeBridge {
  using OpenReadOnlyFn = bool (*)(const std::string&,
                                  std::unique_ptr<SqliteConditionsStoreV3>&,
                                  std::string&,
                                  bool);
  using OpenInMemoryFromZstdFn = bool (*)(std::string_view,
                                          std::unique_ptr<SqliteConditionsStoreV3>&,
                                          std::string&);
  using CreateInMemoryWriterFn = bool (*)(const StationMetaRecord&,
                                          std::unique_ptr<SqliteConditionsStoreV3>&,
                                          std::string&);
  using EnsureTypeRegisteredFn = bool (*)(SqliteConditionsStoreV3*,
                                          const ConditionTypeTraits&,
                                          std::string_view,
                                          std::int64_t,
                                          std::string&);
  using EnsureTimelineFn = bool (*)(SqliteConditionsStoreV3*,
                                    const TimelineRecord&,
                                    std::string&);
  using PutPayloadFn = bool (*)(SqliteConditionsStoreV3*,
                                const ConditionDocument&,
                                PayloadFormat,
                                std::int64_t,
                                std::string&,
                                std::string&);
  using InsertWindowFn = bool (*)(SqliteConditionsStoreV3*,
                                  const WindowInsertSpec&,
                                  std::uint64_t&,
                                  std::uint64_t&,
                                  std::string&);
  using UpsertConditionSetFn = bool (*)(SqliteConditionsStoreV3*,
                                        const ConditionSetRecord&,
                                        bool,
                                        std::string&);
  using ExpandPlanarPackageFn = bool (*)(const std::string&,
                                         std::vector<ConditionDocument>&,
                                         std::string&);

  OpenReadOnlyFn open_read_only{nullptr};
  OpenInMemoryFromZstdFn open_in_memory_from_zstd{nullptr};
  CreateInMemoryWriterFn create_in_memory_writer{nullptr};
  EnsureTypeRegisteredFn ensure_type_registered{nullptr};
  EnsureTimelineFn ensure_timeline{nullptr};
  PutPayloadFn put_payload{nullptr};
  InsertWindowFn insert_window{nullptr};
  UpsertConditionSetFn upsert_condition_set{nullptr};
  ExpandPlanarPackageFn expand_planar_package{nullptr};

  static const StoreRuntimeBridge& Get() {
    static const StoreRuntimeBridge inst = Init();
    return inst;
  }

 private:
  static StoreRuntimeBridge Init() {
    StoreRuntimeBridge b{};
    void* handle = nullptr;
    Dl_info dl_info{};
    if (::dladdr(reinterpret_cast<const void*>(&StoreRuntimeBridge::Get), &dl_info) != 0 &&
        dl_info.dli_fname != nullptr) {
      handle = ::dlopen(dl_info.dli_fname, RTLD_NOLOAD | RTLD_LAZY);
    }
    if (handle == nullptr) {
      handle = ::dlopen(nullptr, RTLD_LAZY);
    }
    if (handle == nullptr) {
      return b;
    }

    auto resolve = [&](const char* sym) -> void* {
      void* p = ::dlsym(handle, sym);
      if (p == nullptr) {
        p = ::dlsym(RTLD_DEFAULT, sym);
      }
      return p;
    };

    b.open_read_only = reinterpret_cast<OpenReadOnlyFn>(resolve(
        "_ZN4muon10conditions2v323SqliteConditionsStoreV312OpenReadOnlyERKNSt7__cxx1112basic_"
        "stringIcSt11char_traitsIcESaIcEEERSt10unique_ptrIS2_St14default_deleteIS2_EERS8_b"));
    b.open_in_memory_from_zstd = reinterpret_cast<OpenInMemoryFromZstdFn>(resolve(
        "_ZN4muon10conditions2v323SqliteConditionsStoreV320OpenInMemoryFromZstdESt17basic_"
        "string_viewIcSt11char_traitsIcEERSt10unique_ptrIS2_St14default_deleteIS2_EERNSt7__cxx1112"
        "basic_stringIcS5_SaIcEEE"));
    b.create_in_memory_writer = reinterpret_cast<CreateInMemoryWriterFn>(resolve(
        "_ZN4muon10conditions2v323SqliteConditionsStoreV320CreateInMemoryWriterERKNS1_"
        "17StationMetaRecordERSt10unique_ptrIS2_St14default_deleteIS2_EERNSt7__cxx1112basic_"
        "stringIcSt11char_traitsIcESaIcEEE"));
    b.ensure_type_registered = reinterpret_cast<EnsureTypeRegisteredFn>(resolve(
        "_ZN4muon10conditions2v323SqliteConditionsStoreV320EnsureTypeRegisteredERKNS1_"
        "19ConditionTypeTraitsESt17basic_string_viewIcSt11char_traitsIcEElRNSt7__cxx1112basic_"
        "stringIcS8_SaIcEEE"));
    b.ensure_timeline = reinterpret_cast<EnsureTimelineFn>(resolve(
        "_ZN4muon10conditions2v323SqliteConditionsStoreV314EnsureTimelineERKNS1_14TimelineRecordE"
        "RNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEE"));
    b.put_payload = reinterpret_cast<PutPayloadFn>(resolve(
        "_ZN4muon10conditions2v323SqliteConditionsStoreV310PutPayloadERKNS1_17ConditionDocumentENS1_"
        "13PayloadFormatElRNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEESD_"));
    b.insert_window = reinterpret_cast<InsertWindowFn>(resolve(
        "_ZN4muon10conditions2v323SqliteConditionsStoreV312InsertWindowERKNS1_16WindowInsertSpecE"
        "RmS6_RNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEE"));
    b.upsert_condition_set = reinterpret_cast<UpsertConditionSetFn>(resolve(
        "_ZN4muon10conditions2v323SqliteConditionsStoreV318UpsertConditionSetERKNS1_"
        "18ConditionSetRecordEbRNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEE"));
    b.expand_planar_package = reinterpret_cast<ExpandPlanarPackageFn>(resolve(
        "_ZN4muon10conditions2v317BaselineGenerator19ExpandPlanarPackageERKNSt7__cxx1112basic_"
        "stringIcSt11char_traitsIcESaIcEEERSt6vectorINS1_17ConditionDocumentESaISC_EERS8_"));

    // Balance RTLD_NOLOAD refcount cleanly; the library remains mapped via link dependency.
    ::dlclose(handle);
    return b;
  }
};

struct RawSqliteStoreHolder {
  alignas(std::unique_ptr<SqliteConditionsStoreV3>)
      unsigned char storage[sizeof(std::unique_ptr<SqliteConditionsStoreV3>)]{};

  std::unique_ptr<SqliteConditionsStoreV3>& AsUniquePtr() noexcept {
    return *reinterpret_cast<std::unique_ptr<SqliteConditionsStoreV3>*>(storage);
  }

  std::shared_ptr<const IConditionsStore> ReleaseAsSharedBase() noexcept {
    SqliteConditionsStoreV3* raw = AsUniquePtr().release();
    return std::shared_ptr<const IConditionsStore>(static_cast<IConditionsStore*>(raw));
  }
};

bool OpenSqliteReadOnly(const std::string& path,
                        std::shared_ptr<const IConditionsStore>& out,
                        std::string& error_out) {
  out.reset();
  const auto& br = StoreRuntimeBridge::Get();
  if (br.open_read_only == nullptr) {
    error_out = "SqliteConditionsStoreV3::OpenReadOnly symbol not available in this build";
    return false;
  }
  RawSqliteStoreHolder holder{};
  if (!br.open_read_only(path, holder.AsUniquePtr(), error_out, false)) {
    return false;
  }
  out = holder.ReleaseAsSharedBase();
  return out != nullptr;
}

bool OpenSqliteInMemoryFromZstd(std::string_view zstd_bytes,
                                std::shared_ptr<const IConditionsStore>& out,
                                std::string& error_out) {
  out.reset();
  const auto& br = StoreRuntimeBridge::Get();
  if (br.open_in_memory_from_zstd == nullptr) {
    error_out =
        "SqliteConditionsStoreV3::OpenInMemoryFromZstd symbol not available in this build";
    return false;
  }
  RawSqliteStoreHolder holder{};
  if (!br.open_in_memory_from_zstd(zstd_bytes, holder.AsUniquePtr(), error_out)) {
    return false;
  }
  out = holder.ReleaseAsSharedBase();
  return out != nullptr;
}

bool OpenPackageAsInMemoryStore(const std::string& package_dir,
                                const std::string& station_id,
                                std::shared_ptr<const IConditionsStore>& out,
                                std::string& error_out) {
  out.reset();
  const auto& br = StoreRuntimeBridge::Get();
  if (br.expand_planar_package == nullptr || br.create_in_memory_writer == nullptr ||
      br.ensure_type_registered == nullptr || br.ensure_timeline == nullptr ||
      br.put_payload == nullptr || br.insert_window == nullptr ||
      br.upsert_condition_set == nullptr) {
    error_out =
        "BaselineGenerator / SqliteConditionsStoreV3 symbols not available in this build";
    return false;
  }
  std::vector<ConditionDocument> docs;
  if (!br.expand_planar_package(package_dir, docs, error_out)) {
    return false;
  }

  StationMetaRecord sm{};
  sm.station_id = station_id.empty() ? "package_station" : station_id;
  sm.db_instance_uuid = "00000000-0000-4000-8000-000000000001";
  sm.deployment_tier = "standalone";
  sm.created_utc_ns = 1;

  RawSqliteStoreHolder holder{};
  if (!br.create_in_memory_writer(sm, holder.AsUniquePtr(), error_out)) {
    return false;
  }
  SqliteConditionsStoreV3* raw = holder.AsUniquePtr().get();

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
      delete static_cast<IConditionsStore*>(holder.AsUniquePtr().release());
      return false;
    }
    if (!br.ensure_type_registered(raw, codec->Traits(), codec->Traits().schema_json, 1,
                                   error_out)) {
      delete static_cast<IConditionsStore*>(holder.AsUniquePtr().release());
      return false;
    }
    TimelineRecord tl{};
    tl.condition_type = doc.condition_type();
    tl.timeline = kTimelineOnline;
    tl.timeline_policy = "since_stream";
    tl.created_utc_ns = 1;
    if (!br.ensure_timeline(raw, tl, error_out)) {
      delete static_cast<IConditionsStore*>(holder.AsUniquePtr().release());
      return false;
    }
    const PayloadFormat fmt = (doc.repr_kind() == ConditionReprKind::kArrowTable)
                                  ? PayloadFormat::kArrowZst
                                  : PayloadFormat::kJsonZst;
    std::string sha;
    if (!br.put_payload(raw, doc, fmt, 1, sha, error_out)) {
      delete static_cast<IConditionsStore*>(holder.AsUniquePtr().release());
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
    if (!br.insert_window(raw, ws, oseq, lseq, error_out)) {
      delete static_cast<IConditionsStore*>(holder.AsUniquePtr().release());
      return false;
    }
    cs_live.members[doc.condition_type()] = kTimelineOnline;
    cs_rec.members[doc.condition_type()] = kTimelineOnline;
  }

  if (!cs_live.members.empty()) {
    if (!br.upsert_condition_set(raw, cs_live, false, error_out) ||
        !br.upsert_condition_set(raw, cs_rec, false, error_out)) {
      delete static_cast<IConditionsStore*>(holder.AsUniquePtr().release());
      return false;
    }
  }

  out = holder.ReleaseAsSharedBase();
  return true;
}

bool LoadOverrideDocument(std::string_view condition_type,
                          std::string_view src,
                          ConditionDocument& out,
                          std::string& error_out) {
  std::string trimmed(src);
  while (!trimmed.empty() &&
         (trimmed.front() == ' ' || trimmed.front() == '\t' || trimmed.front() == '\n')) {
    trimmed.erase(trimmed.begin());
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
  return codec->Compile(doc, out, error_out);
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
  return ParseConditionsBindingToml(oss.str(), out, error_out);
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
  };

  static constexpr std::size_t kMaxLruEpochs = 4U;
  static constexpr std::int64_t kWalCooldownNs = 250LL * 1000LL * 1000LL;  // <= 4 Hz

  ConditionsBindingConfig config{};
  std::shared_ptr<const IConditionsStore> base_store{};
  std::shared_ptr<const IConditionsStore> overlay_store{};
  std::map<std::string, std::shared_ptr<const IConditionsStore>> source_stores{};
  std::map<std::string, EphemeralOverride> ephemeral_overrides{};
  std::vector<std::string> active_types{};
  std::map<std::string, CondSlotId> type_slots{};

  mutable std::mutex mu{};
  std::list<CachedEpoch> lru{};
  std::int64_t last_base_data_version{0};
  std::int64_t last_overlay_data_version{0};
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

    for (const auto& kv : config.spec.bindings) {
      const auto& rule = kv.second;
      const auto codec = reg.FindCodec(rule.condition_type);
      if (!codec) {
        error_out = "binding references unknown condition_type '" + rule.condition_type + "'";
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
    if (overlay_store) {
      std::vector<ConditionTypeTraits> ts;
      if (!overlay_store->ListRegisteredTypes(ts, error_out)) return false;
      for (const auto& t : ts) type_set.insert(t.condition_type);
      last_overlay_data_version = overlay_store->DataVersion();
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
                            std::string& error_out) const {
    ConditionDocument doc;
    if (!store.LoadDocument(win.payload_sha256, win.calibration_json, doc, error_out)) {
      return false;
    }
    if (!codec.Compile(doc, out, error_out)) {
      return false;
    }
    // `doc` (R1) is immediately destroyed on return.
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
    if (overlay_store) {
      const std::int64_t dv = overlay_store->DataVersion();
      if (dv != last_overlay_data_version) {
        last_overlay_data_version = dv;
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

      std::shared_ptr<const IConditionsStore> p1_store = base_store;
      std::string source_kind = "db";
      std::string source_target = config.db_path.value_or("");
      if (!source_alias.empty()) {
        const auto ssit = source_stores.find(source_alias);
        if (ssit != source_stores.end() && ssit->second) {
          p1_store = ssit->second;
        }
        const auto sit = config.spec.sources.find(source_alias);
        if (sit != config.spec.sources.end()) {
          source_kind = sit->second.kind;
          source_target = sit->second.path;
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

      // Helper to resolve from a store (either Tier P2 overlay or Tier P1 base).
      auto try_resolve_store = [&](const IConditionsStore& st, AuthorityStatus auth,
                                   bool& resolved_out) -> bool {
        resolved_out = false;
        if (eval_mode == ConditionsEvalMode::kBracketedInterp && codec->Traits().supports_interp) {
          std::optional<BracketedWindows> bw;
          if (!st.ResolveBracketed(ctype, target_name, is_set, utc_ns, max_gap_ns, bw,
                                   error_out)) {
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

          if (bw->can_interpolate && bw->after.has_value() &&
              bw->after->from_ns > bw->before.from_ns) {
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
                any_bracket_interpolated = true;
              }
            }
          }
          slice->SetSlotPayload(slot, std::move(final_r2));
          entry.authority_status = auth;
          entry.active_window = bw->before;
          if (!any_bracket_interpolated) {
            slice->slice_from_ns = std::max(slice->slice_from_ns, bw->before.from_ns);
            slice->slice_to_ns = std::min(slice->slice_to_ns, bw->before.to_ns);
          }
          resolved_out = true;
          return true;
        }

        // step_hold resolution
        std::optional<EffectiveWindow> win;
        if (!st.Resolve(ctype, target_name, is_set, utc_ns, win, error_out)) {
          return false;
        }
        if (!win.has_value() && pre_iov_grace_s > 0.0) {
          const std::int64_t grace_ns =
              static_cast<std::int64_t>(std::llround(pre_iov_grace_s * 1e9));
          std::string tl_to_scan = target_name;
          if (is_set) {
            ConditionSetRecord cs{};
            std::string cs_err;
            if (st.GetConditionSet(target_name, cs, cs_err)) {
              const auto mit = cs.members.find(ctype);
              if (mit != cs.members.end()) tl_to_scan = mit->second;
            }
          }
          std::vector<EffectiveWindow> fwd;
          if (st.ListWindowsInRange(ctype, tl_to_scan, utc_ns, utc_ns + grace_ns + 1, nullptr,
                                    fwd, error_out) &&
              !fwd.empty()) {
            // Find earliest window starting after utc_ns within grace window.
            const EffectiveWindow* earliest = nullptr;
            for (const auto& w : fwd) {
              if (w.from_ns > utc_ns && w.from_ns <= utc_ns + grace_ns) {
                if (earliest == nullptr || w.from_ns < earliest->from_ns) {
                  earliest = &w;
                }
              }
            }
            if (earliest != nullptr) {
              win = *earliest;
              slice->pre_iov_clamp_status = PreIovClampStatus::kClampedForward;
              slice->receipt.pre_iov_clamp_status = PreIovClampStatus::kClampedForward;
              slice->slice_from_ns = std::max(slice->slice_from_ns, utc_ns);
              slice->slice_to_ns = std::min(slice->slice_to_ns, win->to_ns);
            }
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

      bool resolved = false;
      // Tier P2: Sparse Candidate Overlay
      if (overlay_store) {
        if (!try_resolve_store(*overlay_store, AuthorityStatus::kCandidateOverlay, resolved)) {
          return false;
        }
        if (resolved) {
          slice->receipt.reproducible_grade = false;
          query_base_for_overridden();
          slice->receipt.entries.push_back(std::move(entry));
          continue;
        }
      }

      // Tier P1: Base Store
      if (p1_store) {
        if (!try_resolve_store(*p1_store, AuthorityStatus::kAuthoritativeStore, resolved)) {
          return false;
        }
        if (resolved) {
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

bool ConditionsProvider::Open(const ConditionsBindingConfig& config,
                              std::unique_ptr<ConditionsProvider>& out,
                              std::string& error_out) {
  error_out.clear();
  out.reset();
  RegisterBuiltinConditionTypes();

  std::shared_ptr<const IConditionsStore> base;
  std::shared_ptr<const IConditionsStore> overlay;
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

  for (const auto& kv : config.spec.sources) {
    const auto& src = kv.second;
    std::shared_ptr<const IConditionsStore> s;
    if (src.kind == "db") {
      if (!detail::OpenSqliteReadOnly(src.path, s, error_out)) return false;
      extra_stores[src.alias] = s;
      if (!base && (config.spec.defaults.source == src.alias || config.spec.sources.size() == 1U)) {
        base = s;
      }
    } else if (src.kind == "package") {
      if (!detail::OpenPackageAsInMemoryStore(src.path, config.station_id, s, error_out)) {
        return false;
      }
      extra_stores[src.alias] = s;
      if (!base && (config.spec.defaults.source == src.alias || config.spec.sources.size() == 1U)) {
        base = s;
      }
    }
  }

  if (!config.candidate_overlay_paths.empty()) {
    if (!detail::OpenSqliteReadOnly(config.candidate_overlay_paths.back(), overlay, error_out)) {
      return false;
    }
  }

  auto prov = std::make_unique<ConditionsProvider>();
  prov->impl_->config = config;
  prov->impl_->base_store = std::move(base);
  prov->impl_->overlay_store = std::move(overlay);
  prov->impl_->source_stores = std::move(extra_stores);
  if (!prov->impl_->InitAndValidate(error_out)) {
    return false;
  }
  out = std::move(prov);
  return true;
}

bool ConditionsProvider::OpenFromStores(const ConditionsBindingConfig& config,
                                        std::shared_ptr<const IConditionsStore> base_store,
                                        std::shared_ptr<const IConditionsStore> overlay_store,
                                        std::unique_ptr<ConditionsProvider>& out,
                                        std::string& error_out) {
  error_out.clear();
  out.reset();
  auto prov = std::make_unique<ConditionsProvider>();
  prov->impl_->config = config;
  prov->impl_->base_store = std::move(base_store);
  prov->impl_->overlay_store = std::move(overlay_store);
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

  for (auto it = impl_->lru.begin(); it != impl_->lru.end(); ++it) {
    const bool hit = it->exact_ts_only ? (it->exact_ts_ns == utc_ns) : it->slice->Covers(utc_ns);
    if (hit) {
      ++impl_->hits;
      slice_out = it->slice;
      impl_->lru.splice(impl_->lru.begin(), impl_->lru, it);
      return true;
    }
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
                                        std::string& error_out) {
  std::shared_ptr<const ConditionsSlice> slice;
  if (!AcquireSlice(utc_ns, slice, error_out)) {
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
