#include "muon/conditions/schema_validator.hh"
#include "muon/conditions/v3/document.hh"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>

#include <jsoncons/json.hpp>
#include <jsoncons_ext/jsonschema/jsonschema.hpp>

namespace muon::conditions {
namespace {

constexpr std::string_view kLocalContractsUriPrefix = "https://muon.local/contracts/";

bool NormalizeRelativePath(std::string_view raw_path, std::string& normalized_out) {
  std::vector<std::string> parts;
  std::size_t pos = 0;
  while (pos < raw_path.size()) {
    const std::size_t slash = raw_path.find('/', pos);
    const std::size_t end = (slash == std::string_view::npos) ? raw_path.size() : slash;
    const std::string_view segment = raw_path.substr(pos, end - pos);
    if (segment.empty() || segment == ".") {
      // Skip empty segments and '.'
    } else if (segment == "..") {
      if (parts.empty()) {
        return false;  // Escapes contracts_root
      }
      parts.pop_back();
    } else if (segment.find('\\') != std::string_view::npos ||
               segment.find('\0') != std::string_view::npos) {
      return false;
    } else {
      parts.emplace_back(segment);
    }
    if (slash == std::string_view::npos) {
      break;
    }
    pos = slash + 1;
  }

  if (parts.empty()) {
    return false;
  }

  normalized_out.clear();
  for (std::size_t i = 0; i < parts.size(); ++i) {
    if (i > 0) {
      normalized_out.push_back('/');
    }
    normalized_out += parts[i];
  }
  return true;
}

std::string JoinPath(const std::string& root, const std::string& rel) {
  if (root.empty()) {
    return rel;
  }
  if (root.back() == '/') {
    return root + rel;
  }
  return root + "/" + rel;
}

bool ReadFileToString(const std::string& path, std::string& out, std::string& error_out) {
  std::ifstream ifs(path, std::ios::binary);
  if (!ifs.is_open()) {
    error_out = "failed to open file: " + path;
    return false;
  }
  std::ostringstream oss;
  oss << ifs.rdbuf();
  if (!ifs.good() && !ifs.eof()) {
    error_out = "failed reading file: " + path;
    return false;
  }
  out = oss.str();
  return true;
}

std::string TrimTrailingSlash(std::string s) {
  while (s.size() > 1 && s.back() == '/') {
    s.pop_back();
  }
  return s;
}

std::string ResolveDefaultInstalledContractsRoot() {
  namespace fs = std::filesystem;
  std::error_code ec;
  if (const char* env_dir = std::getenv("MUON_CORE_CONTRACTS_DIR");
      env_dir != nullptr && env_dir[0] != '\0' && fs::is_directory(env_dir, ec)) {
    return TrimTrailingSlash(fs::absolute(fs::path(env_dir)).lexically_normal().string());
  }
  char buf[4096]{};
  const ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
  if (n > 0) {
    buf[n] = '\0';
    const fs::path cand =
        fs::path(buf).parent_path().parent_path() / "share" / "muon_core" / "contracts";
    if (fs::is_directory(cand, ec)) {
      return TrimTrailingSlash(fs::absolute(cand).lexically_normal().string());
    }
  }
  return {};
}

}  // namespace

struct SchemaValidator::Impl {
  explicit Impl(std::string root)
      : contracts_root(TrimTrailingSlash(root.empty() ? ResolveDefaultInstalledContractsRoot()
                                                      : std::move(root))) {}

  std::string contracts_root;
  mutable std::mutex cache_mu;
  mutable std::unordered_map<std::string, jsoncons::jsonschema::json_schema<jsoncons::json>>
      compiled_cache;

  const jsoncons::jsonschema::json_schema<jsoncons::json>* GetOrCompileSchema(
      const std::string& normalized_rel,
      std::string& error_out) const {
    std::lock_guard<std::mutex> lock(cache_mu);
    auto it = compiled_cache.find(normalized_rel);
    if (it != compiled_cache.end()) {
      return &it->second;
    }

    std::string schema_text;
    const std::string full_path = JoinPath(contracts_root, normalized_rel);
    if (contracts_root.empty() || !ReadFileToString(full_path, schema_text, error_out)) {
      std::string_view key = normalized_rel;
      if (const auto emb = v3::LookupEmbeddedSchema(key)) {
        schema_text.assign(emb->data(), emb->size());
        error_out.clear();
      } else {
        error_out = "schema load error (" + normalized_rel + "): " + error_out;
        return nullptr;
      }
    }

    try {
      jsoncons::json root_schema = jsoncons::json::parse(schema_text);
      const std::string retrieval_uri =
          std::string(kLocalContractsUriPrefix) + normalized_rel;

      auto local_resolver = [this](const jsoncons::uri& uri) -> jsoncons::json {
        const std::string uri_str = uri.base().string();
        if (uri_str.rfind(kLocalContractsUriPrefix.data(), 0, kLocalContractsUriPrefix.size()) !=
            0) {
          throw jsoncons::jsonschema::schema_error(
              "External/network URI resolution is disabled; rejected URI: " + uri_str);
        }
        const std::string_view rel_raw(
            uri_str.data() + kLocalContractsUriPrefix.size(),
            uri_str.size() - kLocalContractsUriPrefix.size());
        std::string rel_norm;
        if (!NormalizeRelativePath(rel_raw, rel_norm)) {
          throw jsoncons::jsonschema::schema_error(
              "Invalid or escaping local schema URI path: " + uri_str);
        }
        const std::string target_path = JoinPath(contracts_root, rel_norm);
        std::string ref_text;
        std::string read_err;
        if (contracts_root.empty() || !ReadFileToString(target_path, ref_text, read_err)) {
          std::string_view rel_key = rel_norm;
          constexpr std::string_view kCondPrefix = "system/conditions/";
          if (rel_key.rfind(kCondPrefix.data(), 0, kCondPrefix.size()) == 0) {
            rel_key.remove_prefix(kCondPrefix.size());
          }
          if (const auto emb = v3::LookupEmbeddedSchema(rel_key)) {
            ref_text.assign(emb->data(), emb->size());
          } else if (const auto emb2 = v3::LookupEmbeddedSchema(rel_norm)) {
            ref_text.assign(emb2->data(), emb2->size());
          } else {
            throw jsoncons::jsonschema::schema_error("Failed to resolve local schema URI " +
                                                     uri_str + ": " + read_err);
          }
        }
        return jsoncons::json::parse(ref_text);
      };

      jsoncons::jsonschema::evaluation_options options;
      options.default_version(jsoncons::jsonschema::schema_version::draft202012());

      auto compiled = jsoncons::jsonschema::make_json_schema(
          std::move(root_schema), retrieval_uri, local_resolver, options);

      auto inserted = compiled_cache.emplace(normalized_rel, std::move(compiled));
      return &inserted.first->second;
    } catch (const std::exception& ex) {
      error_out = "schema compile error (" + normalized_rel + "): " + ex.what();
      return nullptr;
    }
  }
};

SchemaValidator::SchemaValidator(std::string contracts_root)
    : impl_(std::make_unique<Impl>(std::move(contracts_root))) {}

SchemaValidator::~SchemaValidator() = default;
SchemaValidator::SchemaValidator(SchemaValidator&&) noexcept = default;
SchemaValidator& SchemaValidator::operator=(SchemaValidator&&) noexcept = default;

const std::string& SchemaValidator::contracts_root() const noexcept {
  return impl_->contracts_root;
}

bool SchemaValidator::ValidateJsonString(std::string_view schema_rel_path,
                                         std::string_view json_text,
                                         std::string& error_out) const {
  error_out.clear();
  std::string normalized_rel;
  if (!NormalizeRelativePath(schema_rel_path, normalized_rel)) {
    error_out = "invalid schema relative path: " + std::string(schema_rel_path);
    return false;
  }

  const auto* schema = impl_->GetOrCompileSchema(normalized_rel, error_out);
  if (schema == nullptr) {
    return false;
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

    schema->validate(instance, reporter);
    if (!violations.empty()) {
      std::ostringstream oss;
      for (std::size_t i = 0; i < violations.size(); ++i) {
        if (i > 0) {
          oss << "; ";
        }
        oss << violations[i];
      }
      error_out = oss.str();
      return false;
    }
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("JSON parse/validation error: ") + ex.what();
    return false;
  }
}

bool SchemaValidator::ValidateJsonFile(std::string_view schema_rel_path,
                                       const std::string& json_file_path,
                                       std::string& error_out) const {
  std::string content;
  if (!ReadFileToString(json_file_path, content, error_out)) {
    return false;
  }
  return ValidateJsonString(schema_rel_path, content, error_out);
}

}  // namespace muon::conditions
