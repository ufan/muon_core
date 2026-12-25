#include "muon/conditions/v3/document.hh"

#include <cmath>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <jsoncons/json.hpp>
#include <jsoncons_ext/jsonschema/jsonschema.hpp>
#include <toml.hpp>

#include "embedded_conditions_schemas.hh"

namespace muon::conditions::v3 {
namespace detail {

struct ArrowTableHolder;
bool CreateArrowTableHolder(ArrowSchema* in_schema,
                            ArrowArray* in_array,
                            std::shared_ptr<const ArrowTableHolder>& out,
                            std::string& error_out);
bool ExportArrowTableHolderCData(const std::shared_ptr<const ArrowTableHolder>& holder,
                                 ArrowSchema* out_schema,
                                 ArrowArray* out_array,
                                 std::string& error_out);
std::size_t ArrowTableHolderRowCount(
    const std::shared_ptr<const ArrowTableHolder>& holder) noexcept;
bool CheckArrowTableColumnAndRowValues(const ConditionDocument& doc,
                                       std::string_view schema_json_text,
                                       std::string& error_out);

namespace {

constexpr std::string_view kLocalContractsUriPrefix = "https://muon.local/contracts/";

bool NormalizeEmbeddedRelPath(std::string_view raw, std::string& out) {
  constexpr std::string_view kSysCondPrefix = "system/conditions/";
  constexpr std::string_view kCondPrefix = "conditions/";
  if (raw.size() >= kSysCondPrefix.size() &&
      raw.substr(0U, kSysCondPrefix.size()) == kSysCondPrefix) {
    raw.remove_prefix(kSysCondPrefix.size());
  } else if (raw.size() >= kCondPrefix.size() &&
             raw.substr(0U, kCondPrefix.size()) == kCondPrefix) {
    raw.remove_prefix(kCondPrefix.size());
  }
  while (!raw.empty() && raw.front() == '/') {
    raw.remove_prefix(1U);
  }
  if (raw.empty() || raw.find("..") != std::string_view::npos ||
      raw.find('\\') != std::string_view::npos) {
    return false;
  }
  out.assign(raw);
  return true;
}

class EmbeddedSchemaCache {
 public:
  static EmbeddedSchemaCache& Instance() {
    static EmbeddedSchemaCache inst;
    return inst;
  }

  bool Validate(std::string_view rel_path,
                std::string_view json_text,
                std::string& error_out) {
    std::string norm;
    if (!NormalizeEmbeddedRelPath(rel_path, norm)) {
      error_out = "invalid embedded schema path: " + std::string(rel_path);
      return false;
    }

    const jsoncons::jsonschema::json_schema<jsoncons::json>* compiled = nullptr;
    {
      std::lock_guard<std::mutex> lock(mu_);
      auto it = cache_.find(norm);
      if (it == cache_.end()) {
        const auto schema_sv = LookupEmbeddedSchema(norm);
        if (!schema_sv.has_value()) {
          error_out = "embedded schema not found: " + norm;
          return false;
        }
        try {
          jsoncons::json root_schema = jsoncons::json::parse(*schema_sv);
          const std::string retrieval_uri =
              std::string(kLocalContractsUriPrefix) + "system/conditions/" + norm;

          auto resolver = [](const jsoncons::uri& uri) -> jsoncons::json {
            const std::string uri_str = uri.base().string();
            if (uri_str.rfind(kLocalContractsUriPrefix.data(), 0U,
                              kLocalContractsUriPrefix.size()) != 0U) {
              throw jsoncons::jsonschema::schema_error(
                  "External URI resolution disabled in embedded schema validator: " + uri_str);
            }
            const std::string_view rel(
                uri_str.data() + kLocalContractsUriPrefix.size(),
                uri_str.size() - kLocalContractsUriPrefix.size());
            std::string rel_norm;
            if (!NormalizeEmbeddedRelPath(rel, rel_norm)) {
              throw jsoncons::jsonschema::schema_error("Invalid embedded schema URI: " + uri_str);
            }
            const auto target = LookupEmbeddedSchema(rel_norm);
            if (!target.has_value()) {
              throw jsoncons::jsonschema::schema_error(
                  "Embedded schema target not found: " + rel_norm);
            }
            return jsoncons::json::parse(*target);
          };

          jsoncons::jsonschema::evaluation_options options;
          options.default_version(jsoncons::jsonschema::schema_version::draft202012());
          auto schema = jsoncons::jsonschema::make_json_schema(
              std::move(root_schema), retrieval_uri, resolver, options);
          it = cache_.emplace(norm, std::move(schema)).first;
        } catch (const std::exception& ex) {
          error_out = "embedded schema compile failed (" + norm + "): " + ex.what();
          return false;
        }
      }
      compiled = &it->second;
    }

    try {
      const jsoncons::json instance = jsoncons::json::parse(json_text);
      std::vector<std::string> violations;
      auto reporter = [&violations](const jsoncons::jsonschema::validation_message& msg)
          -> jsoncons::jsonschema::walk_state {
        std::string loc = msg.instance_location().string();
        if (loc.empty()) {
          loc = "/";
        }
        violations.push_back(loc + ": " + msg.message());
        if (violations.size() >= 16U) {
          return jsoncons::jsonschema::walk_state::abort;
        }
        return jsoncons::jsonschema::walk_state::advance;
      };
      compiled->validate(instance, reporter);
      if (!violations.empty()) {
        std::ostringstream oss;
        for (std::size_t i = 0U; i < violations.size(); ++i) {
          if (i > 0U) oss << "; ";
          oss << violations[i];
        }
        error_out = oss.str();
        return false;
      }
      return true;
    } catch (const std::exception& ex) {
      error_out = std::string("embedded schema JSON validation error: ") + ex.what();
      return false;
    }
  }

 private:
  EmbeddedSchemaCache() = default;
  std::mutex mu_{};
  std::unordered_map<std::string, jsoncons::jsonschema::json_schema<jsoncons::json>> cache_{};
};

jsoncons::ojson MetaToOjson(const ConditionMeta& meta) {
  jsoncons::ojson obj(jsoncons::json_object_arg);
  obj.insert_or_assign("author", meta.author);
  obj.insert_or_assign("created_utc", meta.created_utc);
  obj.insert_or_assign("detector_model", meta.detector_model);
  obj.insert_or_assign("pedigree", meta.pedigree.empty() ? std::string("CALIBRATED") : meta.pedigree);
  if (!meta.label.empty()) {
    obj.insert_or_assign("label", meta.label);
  }
  if (!meta.description.empty()) {
    obj.insert_or_assign("description", meta.description);
  }
  if (!meta.notes.empty()) {
    obj.insert_or_assign("notes", meta.notes);
  }
  return obj;
}

bool OjsonToMeta(const jsoncons::ojson& m, ConditionMeta& out, std::string& error_out) {
  if (!m.is_object()) {
    error_out = "[meta] must be an object";
    return false;
  }
  auto get_opt_str = [&](const char* key) -> std::string {
    if (m.contains(key) && m[key].is_string()) {
      return m[key].as_string();
    }
    return {};
  };
  out.author = get_opt_str("author");
  out.created_utc = get_opt_str("created_utc");
  out.detector_model = get_opt_str("detector_model");
  out.pedigree = get_opt_str("pedigree");
  if (out.pedigree.empty()) {
    out.pedigree = "CALIBRATED";
  }
  out.label = get_opt_str("label");
  out.description = get_opt_str("description");
  out.notes = get_opt_str("notes");
  return true;
}

bool CalibrationToOjson(const CalibrationCertificate& cert,
                        jsoncons::ojson& out,
                        std::string& error_out) {
  try {
    jsoncons::ojson root(jsoncons::json_object_arg);

    jsoncons::ojson inputs(jsoncons::json_object_arg);
    jsoncons::ojson runs(jsoncons::json_array_arg);
    for (const auto& sr : cert.inputs.source_runs) {
      jsoncons::ojson r(jsoncons::json_object_arg);
      r.insert_or_assign("run_id", sr.run_id);
      jsoncons::ojson segs(jsoncons::json_array_arg);
      for (const auto& sf : sr.segment_files) {
        segs.push_back(sf);
      }
      r.insert_or_assign("segment_files", std::move(segs));
      r.insert_or_assign("sha256", sr.sha256);
      runs.push_back(std::move(r));
    }
    inputs.insert_or_assign("source_runs", std::move(runs));

    jsoncons::ojson up(jsoncons::json_object_arg);
    for (const auto& kv : cert.inputs.upstream_conditions) {
      up.insert_or_assign(kv.first, kv.second);
    }
    inputs.insert_or_assign("upstream_conditions", std::move(up));
    root.insert_or_assign("inputs", std::move(inputs));

    jsoncons::ojson method(jsoncons::json_object_arg);
    method.insert_or_assign("solver", cert.method.solver);
    method.insert_or_assign("core_git_sha", cert.method.core_git_sha);
    const std::string_view sp =
        cert.method.solver_params_json.empty() ? std::string_view("{}")
                                               : std::string_view(cert.method.solver_params_json);
    method.insert_or_assign("solver_params", jsoncons::ojson::parse(sp));
    root.insert_or_assign("method", std::move(method));

    const std::string_view dg =
        cert.diagnostics_json.empty() ? std::string_view("{}")
                                      : std::string_view(cert.diagnostics_json);
    jsoncons::ojson diag = jsoncons::ojson::parse(dg);
    if (!diag.is_object()) {
      diag = jsoncons::ojson(jsoncons::json_object_arg);
    }
    if (!cert.quality_grade.empty()) {
      diag.insert_or_assign("quality_grade", cert.quality_grade);
    }
    if (!cert.residual_warnings.empty() || !diag.contains("residual_warnings")) {
      jsoncons::ojson warns(jsoncons::json_array_arg);
      for (const auto& w : cert.residual_warnings) {
        warns.push_back(w);
      }
      diag.insert_or_assign("residual_warnings", std::move(warns));
    }
    root.insert_or_assign("diagnostics", std::move(diag));
    out = std::move(root);
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("CalibrationCertificate serialization error: ") + ex.what();
    return false;
  }
}

bool OjsonToCalibration(const jsoncons::ojson& c,
                        CalibrationCertificate& out,
                        std::string& error_out) {
  if (!c.is_object()) {
    error_out = "[calibration] must be an object";
    return false;
  }
  auto get_str = [](const jsoncons::ojson& obj, const char* key) -> std::string {
    if (obj.contains(key) && obj[key].is_string()) {
      return obj[key].as_string();
    }
    return {};
  };
  if (c.contains("inputs") && c["inputs"].is_object()) {
    const auto& inp = c["inputs"];
    if (inp.contains("source_runs") && inp["source_runs"].is_array()) {
      for (const auto& sr : inp["source_runs"].array_range()) {
        CalibrationSourceRun r{};
        r.run_id = get_str(sr, "run_id");
        r.sha256 = get_str(sr, "sha256");
        if (sr.contains("segment_files") && sr["segment_files"].is_array()) {
          for (const auto& sf : sr["segment_files"].array_range()) {
            if (sf.is_string()) {
              r.segment_files.push_back(sf.as_string());
            }
          }
        }
        out.inputs.source_runs.push_back(std::move(r));
      }
    }
    if (inp.contains("upstream_conditions") && inp["upstream_conditions"].is_object()) {
      for (const auto& kv : inp["upstream_conditions"].object_range()) {
        if (kv.value().is_string()) {
          out.inputs.upstream_conditions[kv.key()] = kv.value().as_string();
        }
      }
    }
  }
  if (c.contains("method") && c["method"].is_object()) {
    const auto& meth = c["method"];
    out.method.solver = get_str(meth, "solver");
    out.method.core_git_sha = get_str(meth, "core_git_sha");
    if (meth.contains("solver_params")) {
      out.method.solver_params_json.clear();
      meth["solver_params"].dump(out.method.solver_params_json);
    }
  }
  if (c.contains("diagnostics") && c["diagnostics"].is_object()) {
    const auto& diag = c["diagnostics"];
    out.quality_grade = get_str(diag, "quality_grade");
    if (diag.contains("residual_warnings") && diag["residual_warnings"].is_array()) {
      for (const auto& w : diag["residual_warnings"].array_range()) {
        if (w.is_string()) {
          out.residual_warnings.push_back(w.as_string());
        }
      }
    }
    out.diagnostics_json.clear();
    diag.dump(out.diagnostics_json);
  }
  return true;
}

bool TomlNodeToOjson(const toml::node& node,
                     jsoncons::ojson& out,
                     std::string& error_out) {
  if (node.is_table()) {
    jsoncons::ojson obj(jsoncons::json_object_arg);
    const auto* tbl = node.as_table();
    for (const auto& kv : *tbl) {
      jsoncons::ojson child;
      if (!TomlNodeToOjson(kv.second, child, error_out)) {
        return false;
      }
      obj.insert_or_assign(std::string(kv.first.str()), std::move(child));
    }
    out = std::move(obj);
    return true;
  }
  if (node.is_array()) {
    jsoncons::ojson arr(jsoncons::json_array_arg);
    const auto* tarr = node.as_array();
    for (const auto& elem : *tarr) {
      jsoncons::ojson child;
      if (!TomlNodeToOjson(elem, child, error_out)) {
        return false;
      }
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
    const std::int64_t iv = static_cast<std::int64_t>(node.as_integer()->get());
    constexpr std::int64_t kMaxSafe = 9007199254740991LL;
    if (iv < -kMaxSafe || iv > kMaxSafe) {
      error_out = "TOML integer outside IEEE-754 53-bit safe range";
      return false;
    }
    out = iv;
    return true;
  }
  if (node.is_floating_point()) {
    const double d = node.as_floating_point()->get();
    if (!std::isfinite(d)) {
      error_out = "TOML contains non-finite NaN/Inf floating-point number";
      return false;
    }
    out = d;
    return true;
  }
  if (node.is_boolean()) {
    out = node.as_boolean()->get();
    return true;
  }
  if (node.is_date_time()) {
    const auto& dt = node.as_date_time()->get();
    std::ostringstream oss;
    oss << std::setfill('0') << std::setw(4) << dt.date.year << '-'
        << std::setw(2) << dt.date.month << '-' << std::setw(2) << dt.date.day << 'T'
        << std::setw(2) << dt.time.hour << ':' << std::setw(2) << dt.time.minute << ':'
        << std::setw(2) << dt.time.second;
    if (dt.time.nanosecond > 0U) {
      std::ostringstream ns_oss;
      ns_oss << std::setfill('0') << std::setw(9) << dt.time.nanosecond;
      std::string frac = ns_oss.str();
      while (!frac.empty() && frac.back() == '0') {
        frac.pop_back();
      }
      oss << '.' << frac;
    }
    if (dt.offset.has_value() && dt.offset->minutes == 0) {
      oss << 'Z';
    } else if (dt.offset.has_value()) {
      const int mins = dt.offset->minutes;
      const char sign = mins >= 0 ? '+' : '-';
      const int abs_m = std::abs(mins);
      oss << sign << std::setw(2) << (abs_m / 60) << ':' << std::setw(2) << (abs_m % 60);
    }
    out = oss.str();
    return true;
  }
  error_out = "unsupported TOML node type in condition document";
  return false;
}

bool OjsonToTomlNode(const jsoncons::ojson& val,
                     toml::node_view<toml::node> target_unused,
                     std::unique_ptr<toml::node>& node_out,
                     std::string& error_out);

bool PopulateTomlTable(const jsoncons::ojson& obj,
                       toml::table& tbl_out,
                       std::string& error_out) {
  for (const auto& kv : obj.object_range()) {
    const auto& v = kv.value();
    if (v.is_null()) {
      error_out = "cannot serialize null value to TOML";
      return false;
    }
    if (v.is_string()) {
      tbl_out.insert_or_assign(kv.key(), v.as_string());
    } else if (v.is_bool()) {
      tbl_out.insert_or_assign(kv.key(), v.as_bool());
    } else if (v.is_int64()) {
      tbl_out.insert_or_assign(kv.key(), v.as_integer<std::int64_t>());
    } else if (v.is_uint64()) {
      const auto uv = v.as_integer<std::uint64_t>();
      if (uv > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        error_out = "uint64 exceeds TOML int64 range";
        return false;
      }
      tbl_out.insert_or_assign(kv.key(), static_cast<std::int64_t>(uv));
    } else if (v.is_double()) {
      const double d = v.as_double();
      if (!std::isfinite(d)) {
        error_out = "cannot serialize non-finite double to TOML";
        return false;
      }
      tbl_out.insert_or_assign(kv.key(), d);
    } else if (v.is_object()) {
      toml::table sub;
      if (!PopulateTomlTable(v, sub, error_out)) {
        return false;
      }
      tbl_out.insert_or_assign(kv.key(), std::move(sub));
    } else if (v.is_array()) {
      toml::array arr;
      std::unique_ptr<toml::node> dummy;
      for (const auto& elem : v.array_range()) {
        if (elem.is_null()) {
          error_out = "cannot serialize null array element to TOML";
          return false;
        }
        if (elem.is_string()) {
          arr.push_back(elem.as_string());
        } else if (elem.is_bool()) {
          arr.push_back(elem.as_bool());
        } else if (elem.is_int64()) {
          arr.push_back(elem.as_integer<std::int64_t>());
        } else if (elem.is_uint64()) {
          arr.push_back(static_cast<std::int64_t>(elem.as_integer<std::uint64_t>()));
        } else if (elem.is_double()) {
          arr.push_back(elem.as_double());
        } else if (elem.is_object()) {
          toml::table sub;
          if (!PopulateTomlTable(elem, sub, error_out)) {
            return false;
          }
          arr.push_back(std::move(sub));
        } else if (elem.is_array()) {
          toml::array nested;
          if (!OjsonToTomlNode(elem, toml::node_view<toml::node>{}, dummy, error_out)) {
            return false;
          }
          if (dummy && dummy->is_array()) {
            arr.push_back(*dummy->as_array());
          }
        }
      }
      tbl_out.insert_or_assign(kv.key(), std::move(arr));
    }
  }
  return true;
}

bool OjsonToTomlNode(const jsoncons::ojson& val,
                     toml::node_view<toml::node> /*unused*/,
                     std::unique_ptr<toml::node>& node_out,
                     std::string& error_out) {
  if (!val.is_array()) {
    error_out = "unexpected non-array in nested TOML conversion";
    return false;
  }
  auto arr = std::make_unique<toml::array>();
  for (const auto& elem : val.array_range()) {
    if (elem.is_string()) {
      arr->push_back(elem.as_string());
    } else if (elem.is_bool()) {
      arr->push_back(elem.as_bool());
    } else if (elem.is_int64()) {
      arr->push_back(elem.as_integer<std::int64_t>());
    } else if (elem.is_uint64()) {
      arr->push_back(static_cast<std::int64_t>(elem.as_integer<std::uint64_t>()));
    } else if (elem.is_double()) {
      arr->push_back(elem.as_double());
    } else if (elem.is_object()) {
      toml::table sub;
      if (!PopulateTomlTable(elem, sub, error_out)) {
        return false;
      }
      arr->push_back(std::move(sub));
    } else if (elem.is_array()) {
      std::unique_ptr<toml::node> sub_node;
      if (!OjsonToTomlNode(elem, toml::node_view<toml::node>{}, sub_node, error_out)) {
        return false;
      }
      if (sub_node && sub_node->is_array()) {
        arr->push_back(*sub_node->as_array());
      }
    } else {
      error_out = "unsupported nested JSON element for TOML";
      return false;
    }
  }
  node_out = std::move(arr);
  return true;
}

}  // namespace

bool ValidateJsonAgainstEmbeddedSchema(std::string_view schema_rel_path,
                                       std::string_view json_text,
                                       std::string& error_out) {
  return EmbeddedSchemaCache::Instance().Validate(schema_rel_path, json_text, error_out);
}

}  // namespace detail

struct ConditionDocument::Impl {
  bool valid{false};
  std::string format{kConditionFormatV1};
  std::string condition_type{};
  std::string schema_id{};
  ConditionReprKind repr_kind{ConditionReprKind::kJsonTree};
  ConditionMeta meta{};
  std::optional<CalibrationCertificate> calibration{};
  std::string params_jcs_json{"{}"};
  std::shared_ptr<const detail::ArrowTableHolder> arrow_holder{};
};

ConditionDocument::ConditionDocument() : impl_(std::make_unique<Impl>()) {}
ConditionDocument::~ConditionDocument() = default;

ConditionDocument::ConditionDocument(const ConditionDocument& other)
    : impl_(other.impl_ ? std::make_unique<Impl>(*other.impl_) : std::make_unique<Impl>()) {}

ConditionDocument& ConditionDocument::operator=(const ConditionDocument& other) {
  if (this != &other) {
    if (!other.impl_) {
      impl_ = std::make_unique<Impl>();
    } else if (!impl_) {
      impl_ = std::make_unique<Impl>(*other.impl_);
    } else {
      *impl_ = *other.impl_;
    }
  }
  return *this;
}

ConditionDocument::ConditionDocument(ConditionDocument&& other) noexcept = default;
ConditionDocument& ConditionDocument::operator=(ConditionDocument&& other) noexcept = default;

bool ConditionDocument::FromJsonTreeString(std::string_view condition_type,
                                           std::string_view schema_id,
                                           ConditionMeta meta,
                                           std::optional<CalibrationCertificate> calibration,
                                           std::string_view params_json,
                                           ConditionDocument& out,
                                           std::string& error_out) {
  error_out.clear();
  out = ConditionDocument();
  if (condition_type.empty() || schema_id.empty()) {
    error_out = "condition_type and schema_id must be non-empty";
    return false;
  }
  std::string jcs_params;
  if (!CanonicalizeJcsJson(params_json.empty() ? std::string_view("{}") : params_json, jcs_params,
                           error_out)) {
    return false;
  }
  try {
    jsoncons::json_options opts;
    opts.lossless_bignum(true);
    const jsoncons::ojson p = jsoncons::ojson::parse(jcs_params, opts);
    if (!p.is_object()) {
      error_out = "ConditionDocument params must be a JSON object";
      return false;
    }
  } catch (const std::exception& ex) {
    error_out = std::string("params JSON parse error: ") + ex.what();
    return false;
  }

  if (calibration.has_value()) {
    std::string tmp_jcs;
    if (!calibration->method.solver_params_json.empty() &&
        !CanonicalizeJcsJson(calibration->method.solver_params_json, tmp_jcs, error_out)) {
      error_out = "invalid [calibration.method.solver_params]: " + error_out;
      return false;
    }
    if (!calibration->diagnostics_json.empty() &&
        !CanonicalizeJcsJson(calibration->diagnostics_json, tmp_jcs, error_out)) {
      error_out = "invalid [calibration.diagnostics]: " + error_out;
      return false;
    }
  }

  out.impl_->valid = true;
  out.impl_->format = kConditionFormatV1;
  out.impl_->condition_type.assign(condition_type);
  out.impl_->schema_id.assign(schema_id);
  out.impl_->repr_kind = ConditionReprKind::kJsonTree;
  out.impl_->meta = std::move(meta);
  out.impl_->calibration = std::move(calibration);
  out.impl_->params_jcs_json = std::move(jcs_params);
  out.impl_->arrow_holder.reset();
  return true;
}

bool ConditionDocument::FromEnvelopeJsonString(std::string_view envelope_json,
                                               ConditionDocument& out,
                                               std::string& error_out) {
  error_out.clear();
  out = ConditionDocument();
  try {
    jsoncons::json_options opts;
    opts.lossless_bignum(true);
    const jsoncons::ojson env = jsoncons::ojson::parse(envelope_json, opts);
    if (!env.is_object()) {
      error_out = "condition envelope must be a JSON object";
      return false;
    }
    if (!env.contains("format") || !env["format"].is_string() ||
        env["format"].as_string_view() != kConditionFormatV1) {
      error_out = "condition envelope format must be 'muon.condition.v1'";
      return false;
    }
    if (!env.contains("condition_type") || !env["condition_type"].is_string() ||
        !env.contains("schema_id") || !env["schema_id"].is_string() ||
        !env.contains("meta") || !env.contains("params")) {
      error_out = "condition envelope missing required keys (condition_type, schema_id, meta, params)";
      return false;
    }

    ConditionMeta meta{};
    if (!detail::OjsonToMeta(env["meta"], meta, error_out)) {
      return false;
    }

    std::optional<CalibrationCertificate> calib{};
    if (env.contains("calibration")) {
      CalibrationCertificate cert{};
      if (!detail::OjsonToCalibration(env["calibration"], cert, error_out)) {
        return false;
      }
      calib = std::move(cert);
    }

    std::string raw_params;
    env["params"].dump(raw_params);
    if (!FromJsonTreeString(env["condition_type"].as_string_view(),
                            env["schema_id"].as_string_view(), std::move(meta), std::move(calib),
                            raw_params, out, error_out)) {
      return false;
    }

    if (env.contains("canonical_sha256") && env["canonical_sha256"].is_string()) {
      std::string actual;
      if (!out.ComputeParamsCanonicalSha256(actual, error_out)) {
        out = ConditionDocument();
        return false;
      }
      if (actual != env["canonical_sha256"].as_string_view()) {
        error_out = "condition envelope canonical_sha256 mismatch: expected " +
                    env["canonical_sha256"].as_string() + ", computed " + actual;
        out = ConditionDocument();
        return false;
      }
    }
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("FromEnvelopeJsonString parse error: ") + ex.what();
    return false;
  }
}

bool ConditionDocument::FromArrowCData(std::string_view condition_type,
                                         std::string_view schema_id,
                                         ConditionMeta meta,
                                         std::optional<CalibrationCertificate> calibration,
                                         std::string_view params_json,
                                         ArrowSchema* in_schema,
                                         ArrowArray* in_array,
                                         ConditionDocument& out,
                                         std::string& error_out) {
  error_out.clear();
  out = ConditionDocument();

  std::shared_ptr<const detail::ArrowTableHolder> holder;
  if (!detail::CreateArrowTableHolder(in_schema, in_array, holder, error_out)) {
    return false;
  }

  if (condition_type.empty() || schema_id.empty()) {
    error_out = "condition_type and schema_id must be non-empty";
    return false;
  }

  std::string jcs_params;
  if (!CanonicalizeJcsJson(params_json.empty() ? std::string_view("{}") : params_json, jcs_params,
                           error_out)) {
    return false;
  }
  if (calibration.has_value()) {
    std::string tmp_jcs;
    if (!calibration->method.solver_params_json.empty() &&
        !CanonicalizeJcsJson(calibration->method.solver_params_json, tmp_jcs, error_out)) {
      error_out = "invalid [calibration.method.solver_params]: " + error_out;
      return false;
    }
    if (!calibration->diagnostics_json.empty() &&
        !CanonicalizeJcsJson(calibration->diagnostics_json, tmp_jcs, error_out)) {
      error_out = "invalid [calibration.diagnostics]: " + error_out;
      return false;
    }
  }

  out.impl_->valid = true;
  out.impl_->format = kConditionFormatV1;
  out.impl_->condition_type.assign(condition_type);
  out.impl_->schema_id.assign(schema_id);
  out.impl_->repr_kind = ConditionReprKind::kArrowTable;
  out.impl_->meta = std::move(meta);
  out.impl_->calibration = std::move(calibration);
  out.impl_->params_jcs_json = std::move(jcs_params);
  out.impl_->arrow_holder = std::move(holder);
  return true;
}

bool ConditionDocument::IsValid() const noexcept { return impl_ && impl_->valid; }
const std::string& ConditionDocument::format() const noexcept { return impl_->format; }
const std::string& ConditionDocument::condition_type() const noexcept {
  return impl_->condition_type;
}
const std::string& ConditionDocument::schema_id() const noexcept { return impl_->schema_id; }
ConditionReprKind ConditionDocument::repr_kind() const noexcept { return impl_->repr_kind; }
const ConditionMeta& ConditionDocument::meta() const noexcept { return impl_->meta; }
void ConditionDocument::set_meta(ConditionMeta meta) { impl_->meta = std::move(meta); }
const std::optional<CalibrationCertificate>& ConditionDocument::calibration() const noexcept {
  return impl_->calibration;
}
void ConditionDocument::set_calibration(std::optional<CalibrationCertificate> calibration) {
  impl_->calibration = std::move(calibration);
}

bool ConditionDocument::ComputeParamsCanonicalSha256(std::string& sha256_out,
                                                     std::string& error_out) const {
  return v3::ComputeParamsCanonicalSha256(*this, sha256_out, error_out);
}

bool ConditionDocument::ExportParamsJsonString(std::string& params_json_out,
                                               std::string& error_out) const {
  error_out.clear();
  if (!IsValid()) {
    error_out = "ExportParamsJsonString called on invalid ConditionDocument";
    return false;
  }
  params_json_out = impl_->params_jcs_json;
  return true;
}

bool ConditionDocument::ExportMetaJsonString(std::string& meta_json_out,
                                             std::string& error_out) const {
  error_out.clear();
  if (!IsValid()) {
    error_out = "ExportMetaJsonString called on invalid ConditionDocument";
    return false;
  }
  try {
    std::string raw;
    detail::MetaToOjson(impl_->meta).dump(raw);
    return CanonicalizeJcsJson(raw, meta_json_out, error_out);
  } catch (const std::exception& ex) {
    error_out = std::string("ExportMetaJsonString error: ") + ex.what();
    return false;
  }
}

bool ConditionDocument::ExportCalibrationJsonString(std::string& calib_json_out,
                                                    std::string& error_out) const {
  error_out.clear();
  if (!IsValid()) {
    error_out = "ExportCalibrationJsonString called on invalid ConditionDocument";
    return false;
  }
  if (!impl_->calibration.has_value()) {
    calib_json_out = "{}";
    return true;
  }
  jsoncons::ojson obj;
  if (!detail::CalibrationToOjson(*impl_->calibration, obj, error_out)) {
    return false;
  }
  std::string raw;
  obj.dump(raw);
  return CanonicalizeJcsJson(raw, calib_json_out, error_out);
}

bool ConditionDocument::ExportJsonTreeString(std::string& json_out,
                                             std::string& error_out) const {
  json_out.clear();
  error_out.clear();
  if (!IsValid()) {
    error_out = "ExportJsonTreeString called on invalid ConditionDocument";
    return false;
  }
  std::string sha256;
  if (!ComputeParamsCanonicalSha256(sha256, error_out)) {
    return false;
  }
  try {
    jsoncons::ojson root(jsoncons::json_object_arg);
    root.insert_or_assign("format", impl_->format);
    root.insert_or_assign("condition_type", impl_->condition_type);
    root.insert_or_assign("schema_id", impl_->schema_id);
    root.insert_or_assign("canonical_sha256", sha256);
    root.insert_or_assign("meta", detail::MetaToOjson(impl_->meta));
    if (impl_->calibration.has_value()) {
      jsoncons::ojson cal_obj;
      if (!detail::CalibrationToOjson(*impl_->calibration, cal_obj, error_out)) {
        return false;
      }
      root.insert_or_assign("calibration", std::move(cal_obj));
    }
    root.insert_or_assign("params", jsoncons::ojson::parse(impl_->params_jcs_json));

    std::string raw;
    root.dump(raw);
    return CanonicalizeJcsJson(raw, json_out, error_out);
  } catch (const std::exception& ex) {
    error_out = std::string("ExportJsonTreeString error: ") + ex.what();
    return false;
  }
}

bool ConditionDocument::ExportArrowCData(ArrowSchema* out_schema,
                                         ArrowArray* out_array,
                                         std::string& error_out) const {
  error_out.clear();
  if (!IsValid() || impl_->repr_kind != ConditionReprKind::kArrowTable) {
    error_out = "ExportArrowCData requires a valid arrow_table ConditionDocument";
    return false;
  }
  return detail::ExportArrowTableHolderCData(impl_->arrow_holder, out_schema, out_array,
                                             error_out);
}

std::size_t ConditionDocument::ArrowRowCount() const noexcept {
  if (!impl_ || !impl_->valid || impl_->repr_kind != ConditionReprKind::kArrowTable) {
    return 0U;
  }
  return detail::ArrowTableHolderRowCount(impl_->arrow_holder);
}

bool ParseCondToml(std::string_view toml_text,
                   ConditionDocument& out,
                   std::string& error_out) {
  error_out.clear();
  out = ConditionDocument();
  try {
    const toml::table tbl = toml::parse(toml_text);
    jsoncons::ojson obj;
    if (!detail::TomlNodeToOjson(tbl, obj, error_out)) {
      return false;
    }
    std::string json_raw;
    obj.dump(json_raw);
    return ConditionDocument::FromEnvelopeJsonString(json_raw, out, error_out);
  } catch (const toml::parse_error& err) {
    error_out = std::string("TOML parse error: ") + std::string(err.description());
    return false;
  } catch (const std::exception& ex) {
    error_out = std::string("ParseCondToml error: ") + ex.what();
    return false;
  }
}

bool ParseCondTomlFile(const std::string& file_path,
                       ConditionDocument& out,
                       std::string& error_out) {
  std::ifstream ifs(file_path, std::ios::binary);
  if (!ifs.is_open()) {
    error_out = "failed to open TOML condition file: " + file_path;
    return false;
  }
  std::ostringstream oss;
  oss << ifs.rdbuf();
  if (!ifs.good() && !ifs.eof()) {
    error_out = "failed reading TOML condition file: " + file_path;
    return false;
  }
  return ParseCondToml(oss.str(), out, error_out);
}

bool FormatCondToml(const ConditionDocument& doc,
                    std::string& toml_out,
                    std::string& error_out) {
  toml_out.clear();
  error_out.clear();
  if (!doc.IsValid()) {
    error_out = "FormatCondToml called on invalid ConditionDocument";
    return false;
  }

  std::string env_json;
  if (!doc.ExportJsonTreeString(env_json, error_out)) {
    return false;
  }
  try {
    const jsoncons::ojson env = jsoncons::ojson::parse(env_json);
    toml::table root;
    root.insert_or_assign("format", env["format"].as_string());
    root.insert_or_assign("condition_type", env["condition_type"].as_string());
    root.insert_or_assign("schema_id", env["schema_id"].as_string());
    root.insert_or_assign("canonical_sha256", env["canonical_sha256"].as_string());

    toml::table meta_tbl;
    if (!detail::PopulateTomlTable(env["meta"], meta_tbl, error_out)) {
      return false;
    }
    root.insert_or_assign("meta", std::move(meta_tbl));

    if (env.contains("calibration")) {
      toml::table cal_tbl;
      if (!detail::PopulateTomlTable(env["calibration"], cal_tbl, error_out)) {
        return false;
      }
      root.insert_or_assign("calibration", std::move(cal_tbl));
    }

    toml::table params_tbl;
    if (!detail::PopulateTomlTable(env["params"], params_tbl, error_out)) {
      return false;
    }
    root.insert_or_assign("params", std::move(params_tbl));

    std::ostringstream oss;
    oss << root << '\n';
    toml_out = oss.str();
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("FormatCondToml error: ") + ex.what();
    return false;
  }
}

bool ParseConditionFile(const std::string& file_path,
                        ConditionDocument& out,
                        std::string& error_out) {
  auto ends_with = [](std::string_view s, std::string_view suf) -> bool {
    return s.size() >= suf.size() && s.substr(s.size() - suf.size()) == suf;
  };
  if (ends_with(file_path, ".cond.ecsv") || ends_with(file_path, ".ecsv")) {
    return ParseCondEcsvFile(file_path, out, error_out);
  }
  if (ends_with(file_path, ".cond.toml") || ends_with(file_path, ".toml")) {
    return ParseCondTomlFile(file_path, out, error_out);
  }

  std::ifstream ifs(file_path, std::ios::binary);
  if (!ifs.is_open()) {
    error_out = "failed to open condition file: " + file_path;
    return false;
  }
  std::ostringstream oss;
  oss << ifs.rdbuf();
  if (!ifs.good() && !ifs.eof()) {
    error_out = "failed reading condition file: " + file_path;
    return false;
  }
  const std::string text = oss.str();
  for (char c : text) {
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
    if (c == '#') {
      if (text.find("%ECSV 1.0") != std::string::npos) {
        return ParseCondEcsv(text, out, error_out);
      }
      return ParseCondToml(text, out, error_out);
    }
    if (c == '{') {
      return ConditionDocument::FromEnvelopeJsonString(text, out, error_out);
    }
    return ParseCondToml(text, out, error_out);
  }
  error_out = "empty condition file: " + file_path;
  return false;
}

std::optional<std::string_view> LookupEmbeddedSchema(std::string_view rel_path) noexcept {
  constexpr std::string_view kCondPrefix = "conditions/";
  if (rel_path.size() >= kCondPrefix.size() &&
      rel_path.substr(0U, kCondPrefix.size()) == kCondPrefix) {
    rel_path.remove_prefix(kCondPrefix.size());
  }
  return embedded::FindEmbeddedSchema(rel_path);
}

std::string_view EmbeddedConditionsDbV3SchemaSql() noexcept {
  return embedded::ConditionsDbV3SchemaSql();
}

bool ValidateEnvelopeAgainstEmbeddedSchema(std::string_view envelope_json,
                                           std::string& error_out) {
  error_out.clear();
  if (!detail::ValidateJsonAgainstEmbeddedSchema("condition_envelope.schema.json", envelope_json,
                                                  error_out)) {
    return false;
  }
  try {
    const jsoncons::ojson env = jsoncons::ojson::parse(envelope_json);
    const std::string ctype = env["condition_type"].as_string();
    const std::string v1_rel = "v1/" + ctype + ".v1.schema.json";
    if (LookupEmbeddedSchema(v1_rel).has_value()) {
      std::string params_json;
      env["params"].dump(params_json);
      if (!detail::ValidateJsonAgainstEmbeddedSchema(v1_rel, params_json, error_out)) {
        error_out = ctype + " params schema violation: " + error_out;
        return false;
      }
    }
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("ValidateEnvelopeAgainstEmbeddedSchema error: ") + ex.what();
    return false;
  }
}

bool ValidateDocumentAgainstEmbeddedSchema(const ConditionDocument& doc,
                                           std::string& error_out) {
  error_out.clear();
  if (!doc.IsValid()) {
    error_out = "cannot validate invalid ConditionDocument";
    return false;
  }
  std::string env_json;
  if (!doc.ExportJsonTreeString(env_json, error_out)) {
    return false;
  }
  if (!ValidateEnvelopeAgainstEmbeddedSchema(env_json, error_out)) {
    return false;
  }
  if (doc.repr_kind() == ConditionReprKind::kArrowTable) {
    const std::string v1_rel = "v1/" + doc.condition_type() + ".v1.schema.json";
    const auto schema_sv = LookupEmbeddedSchema(v1_rel);
    if (schema_sv.has_value()) {
      if (!detail::CheckArrowTableColumnAndRowValues(doc, *schema_sv, error_out)) {
        return false;
      }
    }
  }
  return true;
}

}  // namespace muon::conditions::v3
