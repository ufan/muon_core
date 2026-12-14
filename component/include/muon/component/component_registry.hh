#pragma once

#include <algorithm>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "muon/component/param_validator.hh"
#include "muon/component/plugin_loader.hh"
#include "muon/component/types.hh"

namespace muon::component {

/// Generic thread-safe component registry shared across pipeline stages, recipe steps,
/// coordinator policy plug-ins, and future HAL drivers (IC-10).
template <typename Interface>
class ComponentRegistry {
 public:
  using FactoryFn = std::function<std::unique_ptr<Interface>()>;

  explicit ComponentRegistry(ComponentKind kind = ComponentKind::kUnspecified) noexcept
      : kind_(kind) {}

  ~ComponentRegistry() = default;

  ComponentRegistry(const ComponentRegistry&) = delete;
  ComponentRegistry& operator=(const ComponentRegistry&) = delete;

  void Register(ComponentMeta meta, FactoryFn factory) {
    if (meta.kind == ComponentKind::kUnspecified) {
      meta.kind = kind_;
    }
    std::lock_guard<std::mutex> lock(mu_);
    const std::string key = meta.type_id;
    entries_[key] = Entry{std::move(meta), std::move(factory)};
  }

  [[nodiscard]] ComponentKind kind() const noexcept { return kind_; }

  [[nodiscard]] bool Has(std::string_view type_id) const {
    std::lock_guard<std::mutex> lock(mu_);
    return entries_.find(std::string(type_id)) != entries_.end();
  }

  [[nodiscard]] std::optional<ComponentMeta> FindMeta(std::string_view type_id) const {
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = entries_.find(std::string(type_id));
    if (it == entries_.end()) {
      return std::nullopt;
    }
    return it->second.meta;
  }

  [[nodiscard]] std::unique_ptr<Interface> Create(std::string_view type_id) const {
    FactoryFn fn;
    {
      std::lock_guard<std::mutex> lock(mu_);
      const auto it = entries_.find(std::string(type_id));
      if (it == entries_.end() || !it->second.factory) {
        return nullptr;
      }
      fn = it->second.factory;
    }
    return fn();
  }

  [[nodiscard]] std::vector<ComponentMeta> ListMetadata() const {
    std::vector<ComponentMeta> out;
    {
      std::lock_guard<std::mutex> lock(mu_);
      out.reserve(entries_.size());
      for (const auto& kv : entries_) {
        out.push_back(kv.second.meta);
      }
    }
    std::sort(out.begin(), out.end(), [](const ComponentMeta& a, const ComponentMeta& b) {
      return a.type_id < b.type_id;
    });
    return out;
  }

  [[nodiscard]] bool ValidateJsonParams(std::string_view type_id,
                                        std::string_view instance_json,
                                        std::string_view subject_id,
                                        std::vector<Diagnostic>& diagnostics_out) const {
    const auto meta = FindMeta(type_id);
    if (!meta.has_value()) {
      diagnostics_out.push_back(Diagnostic{
          DiagnosticSeverity::kError,
          "UNKNOWN_COMPONENT_TYPE",
          "Unknown " + std::string(ComponentKindName(kind_)) + " component type '" +
              std::string(type_id) + "'",
          std::string(subject_id),
          "type",
          0U,
          0U,
      });
      return false;
    }
    return muon::component::ValidateJsonParams(
        meta->param_schema.json_schema, instance_json, subject_id, diagnostics_out);
  }

  [[nodiscard]] bool ValidateStringMapParams(
      std::string_view type_id,
      const std::unordered_map<std::string, std::string>& raw_params,
      std::string_view subject_id,
      std::vector<Diagnostic>& diagnostics_out) const {
    const auto meta = FindMeta(type_id);
    if (!meta.has_value()) {
      diagnostics_out.push_back(Diagnostic{
          DiagnosticSeverity::kError,
          "UNKNOWN_COMPONENT_TYPE",
          "Unknown " + std::string(ComponentKindName(kind_)) + " component type '" +
              std::string(type_id) + "'",
          std::string(subject_id),
          "type",
          0U,
          0U,
      });
      return false;
    }
    return muon::component::ValidateStringMapParams(
        meta->param_schema.json_schema, raw_params, subject_id, diagnostics_out);
  }

  [[nodiscard]] bool LoadPlugin(const std::string& so_path,
                                const char* entry_symbol,
                                bool allow_legacy_without_info,
                                const std::function<void(void*)>& invoke_sym,
                                Diagnostic& error_out) {
    const std::string resolved = ResolvePluginPath(so_path);
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (std::find(loaded_paths_.begin(), loaded_paths_.end(), resolved) != loaded_paths_.end()) {
        return true;
      }
    }

    void* sym = nullptr;
    LoadedPluginHandle loaded;
    if (!OpenVerifiedPlugin(
            resolved, kind_, allow_legacy_without_info, entry_symbol, sym, loaded, error_out)) {
      return false;
    }

    if (invoke_sym) {
      invoke_sym(sym);
    }

    {
      std::lock_guard<std::mutex> lock(mu_);
      loaded_paths_.push_back(loaded.path);
      loaded_handles_.push_back(std::move(loaded));
    }
    return true;
  }

 private:
  struct Entry {
    ComponentMeta meta{};
    FactoryFn factory{};
  };

  ComponentKind kind_{ComponentKind::kUnspecified};
  mutable std::mutex mu_{};
  std::unordered_map<std::string, Entry> entries_{};
  std::vector<LoadedPluginHandle> loaded_handles_{};
  std::vector<std::string> loaded_paths_{};
};

}  // namespace muon::component
