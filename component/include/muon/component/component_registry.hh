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
/// coordinator policy plug-ins, board adapters, and HAL drivers (IC-10).
template <typename Interface, typename... FactoryArgs>
class ComponentRegistry {
 public:
  using FactoryFn = std::function<std::unique_ptr<Interface>(FactoryArgs...)>;

  explicit ComponentRegistry(ComponentKind kind = ComponentKind::kUnspecified) noexcept
      : kind_(kind) {}

  ~ComponentRegistry() {
    // Clear entries_ explicitly before loaded_handles_ runs dlclose() so any std::function
    // targets or deleter thunks residing in dynamic plugin .so images are destroyed safely.
    {
      std::lock_guard<std::mutex> lock(mu_);
      entries_.clear();
    }
    loaded_handles_.clear();
  }

  ComponentRegistry(const ComponentRegistry&) = delete;
  ComponentRegistry& operator=(const ComponentRegistry&) = delete;

  bool Register(ComponentMeta meta, FactoryFn factory) {
    if (meta.type_id.empty() || !factory) {
      return false;
    }
    if (meta.kind == ComponentKind::kUnspecified) {
      meta.kind = kind_;
    }
    std::lock_guard<std::mutex> lock(mu_);
    if (active_plugin_ctx_.has_value()) {
      meta.is_dynamic_plugin = true;
      meta.plugin_origin = active_plugin_ctx_->path;
      meta.plugin_id = active_plugin_ctx_->plugin_id;
      meta.abi_version = active_plugin_ctx_->abi_version;
      if (!active_plugin_ctx_->core_version.empty()) {
        meta.core_version = active_plugin_ctx_->core_version;
      }
    }
    const std::string key = meta.type_id;
    const auto existing = entries_.find(key);
    if (existing != entries_.end() && !existing->second.meta.is_dynamic_plugin &&
        meta.is_dynamic_plugin) {
      // Prevent external dynamic plugins from hijacking compiled built-in component IDs.
      return false;
    }
    entries_[key] = Entry{std::move(meta), std::move(factory)};
    return true;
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

  [[nodiscard]] std::unique_ptr<Interface> Create(std::string_view type_id,
                                                  FactoryArgs... args) const {
    FactoryFn fn;
    {
      std::lock_guard<std::mutex> lock(mu_);
      const auto it = entries_.find(std::string(type_id));
      if (it == entries_.end() || !it->second.factory) {
        return nullptr;
      }
      fn = it->second.factory;
    }
    return fn(std::forward<FactoryArgs>(args)...);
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
    // Serialize LoadPlugin operations on load_mu_ to prevent concurrent TOCTOU double-loads
    // while keeping mu_ unlocked across invoke_sym(sym) -> Register(...).
    std::lock_guard<std::mutex> load_lk(load_mu_);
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

    {
      std::lock_guard<std::mutex> lock(mu_);
      active_plugin_ctx_ = ActivePluginContext{
          loaded.path, loaded.plugin_id, loaded.abi_version, loaded.core_version};
    }
    struct ScopedClearActive {
      std::mutex& mu;
      std::optional<ActivePluginContext>& ctx;
      ~ScopedClearActive() {
        std::lock_guard<std::mutex> lk(mu);
        ctx.reset();
      }
    } clear_guard{mu_, active_plugin_ctx_};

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

  struct ActivePluginContext {
    std::string path{};
    std::string plugin_id{};
    std::uint32_t abi_version{0};
    std::string core_version{};
  };

  ComponentKind kind_{ComponentKind::kUnspecified};
  mutable std::mutex load_mu_{};
  mutable std::mutex mu_{};
  // Declare loaded_handles_ BEFORE entries_ so reverse member destruction order also guarantees
  // entries_ is destroyed prior to dlclose().
  std::vector<LoadedPluginHandle> loaded_handles_{};
  std::vector<std::string> loaded_paths_{};
  std::optional<ActivePluginContext> active_plugin_ctx_{};
  std::unordered_map<std::string, Entry> entries_{};
};

}  // namespace muon::component
