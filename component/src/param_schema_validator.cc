#include "muon/component/param_validator.hh"

#include <cctype>
#include <cstdlib>
#include <sstream>
#include <string>
#include <string_view>

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#pragma GCC diagnostic ignored "-Wshadow"
#endif
#include <jsoncons/json.hpp>
#include <jsoncons_ext/jsonschema/jsonschema.hpp>
#include <toml.hpp>
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

namespace muon::component {
namespace {

bool ValidateParsedJson(std::string_view json_schema,
                        const jsoncons::json& instance,
                        std::string_view subject_id,
                        std::vector<Diagnostic>& diagnostics_out) {
  if (json_schema.empty()) {
    return true;
  }

  try {
    jsoncons::json root_schema = jsoncons::json::parse(json_schema);
    jsoncons::jsonschema::evaluation_options options;
    options.default_version(jsoncons::jsonschema::schema_version::draft202012());

    auto compiled = jsoncons::jsonschema::make_json_schema(std::move(root_schema), options);
    bool valid = true;
    std::size_t count = 0U;
    auto reporter = [&](const jsoncons::jsonschema::validation_message& msg)
        -> jsoncons::jsonschema::walk_state {
      valid = false;
      std::string loc = msg.instance_location().string();
      if (loc.empty()) {
        loc = "/";
      }
      diagnostics_out.push_back(Diagnostic{
          DiagnosticSeverity::kError,
          "PARAM_SCHEMA_VIOLATION",
          msg.message(),
          std::string(subject_id),
          std::move(loc),
          0U,
          0U,
      });
      if (++count >= 32U) {
        return jsoncons::jsonschema::walk_state::abort;
      }
      return jsoncons::jsonschema::walk_state::advance;
    };

    compiled.validate(instance, reporter);
    return valid;
  } catch (const std::exception& ex) {
    diagnostics_out.push_back(Diagnostic{
        DiagnosticSeverity::kError,
        "PARAM_SCHEMA_ERROR",
        std::string("JSON schema parse/validation failure: ") + ex.what(),
        std::string(subject_id),
        "/",
        0U,
        0U,
    });
    return false;
  }
}

std::string InferSchemaPropertyType(const jsoncons::json& schema, std::string_view key) {
  if (!schema.is_object() || !schema.contains("properties")) {
    return {};
  }
  const auto& props = schema["properties"];
  if (!props.is_object() || !props.contains(key)) {
    return {};
  }
  const auto& prop = props[key];
  if (prop.is_object() && prop.contains("type")) {
    if (prop["type"].is_string()) {
      return prop["type"].as<std::string>();
    }
    if (prop["type"].is_array() && !prop["type"].empty() && prop["type"][0].is_string()) {
      return prop["type"][0].as<std::string>();
    }
  }
  return {};
}

jsoncons::json CoerceStringParamValue(std::string_view expected_type, std::string_view raw) {
  if (expected_type == "string") {
    return jsoncons::json(std::string(raw));
  }
  if (expected_type == "boolean") {
    if (raw == "true" || raw == "1" || raw == "yes") {
      return jsoncons::json(true);
    }
    if (raw == "false" || raw == "0" || raw == "no") {
      return jsoncons::json(false);
    }
    return jsoncons::json(std::string(raw));
  }
  if (expected_type == "integer") {
    std::string s(raw);
    if (!s.empty()) {
      char* endp = nullptr;
      const long long v = std::strtoll(s.c_str(), &endp, 10);
      if (endp != s.c_str() && *endp == '\0') {
        return jsoncons::json(static_cast<std::int64_t>(v));
      }
    }
    return jsoncons::json(std::string(raw));
  }
  if (expected_type == "number") {
    std::string s(raw);
    if (!s.empty()) {
      char* endp = nullptr;
      const double v = std::strtod(s.c_str(), &endp);
      if (endp != s.c_str() && *endp == '\0') {
        return jsoncons::json(v);
      }
    }
    return jsoncons::json(std::string(raw));
  }
  if (expected_type == "array" || expected_type == "object") {
    try {
      return jsoncons::json::parse(raw);
    } catch (...) {
      return jsoncons::json(std::string(raw));
    }
  }

  // Fallback inference when property schema doesn't specify a single scalar type.
  if (raw == "true") return jsoncons::json(true);
  if (raw == "false") return jsoncons::json(false);
  if (!raw.empty() && (raw.front() == '[' || raw.front() == '{')) {
    try {
      return jsoncons::json::parse(raw);
    } catch (...) {
    }
  }
  std::string s(raw);
  if (!s.empty()) {
    char* endi = nullptr;
    const long long iv = std::strtoll(s.c_str(), &endi, 10);
    if (endi != s.c_str() && *endi == '\0') {
      return jsoncons::json(static_cast<std::int64_t>(iv));
    }
    char* endd = nullptr;
    const double dv = std::strtod(s.c_str(), &endd);
    if (endd != s.c_str() && *endd == '\0') {
      return jsoncons::json(dv);
    }
  }
  return jsoncons::json(std::string(raw));
}

jsoncons::json TomlNodeToJson(const toml::node& node) {
  if (const auto* tbl = node.as_table()) {
    jsoncons::json obj = jsoncons::json::object();
    for (const auto& [k, v] : *tbl) {
      obj.insert_or_assign(std::string(k.str()), TomlNodeToJson(v));
    }
    return obj;
  }
  if (const auto* arr = node.as_array()) {
    jsoncons::json jarr = jsoncons::json::array();
    for (const auto& elem : *arr) {
      jarr.push_back(TomlNodeToJson(elem));
    }
    return jarr;
  }
  if (const auto* sv = node.as_string()) {
    return jsoncons::json(sv->get());
  }
  if (const auto* iv = node.as_integer()) {
    return jsoncons::json(static_cast<std::int64_t>(iv->get()));
  }
  if (const auto* fv = node.as_floating_point()) {
    return jsoncons::json(fv->get());
  }
  if (const auto* bv = node.as_boolean()) {
    return jsoncons::json(bv->get());
  }
  if (const auto* dv = node.as_date()) {
    std::ostringstream oss;
    oss << *dv;
    return jsoncons::json(oss.str());
  }
  if (const auto* tv = node.as_time()) {
    std::ostringstream oss;
    oss << *tv;
    return jsoncons::json(oss.str());
  }
  if (const auto* dtv = node.as_date_time()) {
    std::ostringstream oss;
    oss << *dtv;
    return jsoncons::json(oss.str());
  }
  return jsoncons::json::null();
}

}  // namespace

bool ValidateJsonParams(std::string_view json_schema,
                        std::string_view instance_json,
                        std::string_view subject_id,
                        std::vector<Diagnostic>& diagnostics_out) {
  try {
    const std::string_view eff = instance_json.empty() ? std::string_view("{}") : instance_json;
    const jsoncons::json instance = jsoncons::json::parse(eff);
    if (!instance.is_object()) {
      diagnostics_out.push_back(Diagnostic{
          DiagnosticSeverity::kError,
          "PARAM_JSON_NOT_OBJECT",
          "Component parameter JSON root must be a JSON object",
          std::string(subject_id),
          "/",
          0U,
          0U,
      });
      return false;
    }
    if (json_schema.empty()) {
      return true;
    }
    return ValidateParsedJson(json_schema, instance, subject_id, diagnostics_out);
  } catch (const std::exception& ex) {
    diagnostics_out.push_back(Diagnostic{
        DiagnosticSeverity::kError,
        "PARAM_JSON_PARSE_ERROR",
        std::string("Invalid JSON parameter payload: ") + ex.what(),
        std::string(subject_id),
        "/",
        0U,
        0U,
    });
    return false;
  }
}

bool ValidateStringMapParams(
    std::string_view json_schema,
    const std::unordered_map<std::string, std::string>& raw_params,
    std::string_view subject_id,
    std::vector<Diagnostic>& diagnostics_out) {
  if (json_schema.empty()) {
    return true;
  }
  try {
    const jsoncons::json schema = jsoncons::json::parse(json_schema);
    jsoncons::json instance = jsoncons::json::object();
    for (const auto& [k, v] : raw_params) {
      const std::string expected_type = InferSchemaPropertyType(schema, k);
      instance.insert_or_assign(k, CoerceStringParamValue(expected_type, v));
    }
    return ValidateParsedJson(json_schema, instance, subject_id, diagnostics_out);
  } catch (const std::exception& ex) {
    diagnostics_out.push_back(Diagnostic{
        DiagnosticSeverity::kError,
        "PARAM_SCHEMA_ERROR",
        std::string("Failed to evaluate parameter map against schema: ") + ex.what(),
        std::string(subject_id),
        "/",
        0U,
        0U,
    });
    return false;
  }
}

bool ValidateTomlParams(std::string_view json_schema,
                        std::string_view toml_text,
                        std::string_view subject_id,
                        std::vector<Diagnostic>& diagnostics_out) {
  try {
    const toml::table tbl = toml::parse(toml_text);
    const jsoncons::json instance = TomlNodeToJson(tbl);
    return ValidateParsedJson(json_schema, instance, subject_id, diagnostics_out);
  } catch (const toml::parse_error& ex) {
    diagnostics_out.push_back(Diagnostic{
        DiagnosticSeverity::kError,
        "TOML_PARSE_ERROR",
        std::string("TOML parse error: ") + std::string(ex.description()),
        std::string(subject_id),
        "/",
        static_cast<std::uint32_t>(ex.source().begin.line),
        static_cast<std::uint32_t>(ex.source().begin.column),
    });
    return false;
  } catch (const std::exception& ex) {
    diagnostics_out.push_back(Diagnostic{
        DiagnosticSeverity::kError,
        "PARAM_SCHEMA_ERROR",
        std::string("TOML validation failure: ") + ex.what(),
        std::string(subject_id),
        "/",
        0U,
        0U,
    });
    return false;
  }
}

}  // namespace muon::component
