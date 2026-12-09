#include "muon/pipeline/stage.hh"
#include "muon/pipeline/stage_registry.hh"

#include <dlfcn.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <string>

namespace muon::pipeline {

bool StageParamMap::Has(std::string_view key) const {
  return values_.find(std::string(key)) != values_.end();
}

std::string StageParamMap::GetString(std::string_view key,
                                     std::string_view fallback) const {
  const auto it = values_.find(std::string(key));
  if (it == values_.end()) {
    return std::string(fallback);
  }
  return it->second;
}

double StageParamMap::GetDouble(std::string_view key, double fallback) const {
  const auto it = values_.find(std::string(key));
  if (it == values_.end() || it->second.empty()) {
    return fallback;
  }
  char* endp = nullptr;
  const double v = std::strtod(it->second.c_str(), &endp);
  if (endp == it->second.c_str() || *endp != '\0') {
    return fallback;
  }
  return v;
}

std::int64_t StageParamMap::GetInt(std::string_view key, std::int64_t fallback) const {
  const auto it = values_.find(std::string(key));
  if (it == values_.end() || it->second.empty()) {
    return fallback;
  }
  char* endp = nullptr;
  const long long v = std::strtoll(it->second.c_str(), &endp, 10);
  if (endp == it->second.c_str() || *endp != '\0') {
    return fallback;
  }
  return static_cast<std::int64_t>(v);
}

bool StageParamMap::GetBool(std::string_view key, bool fallback) const {
  const auto it = values_.find(std::string(key));
  if (it == values_.end()) {
    return fallback;
  }
  if (it->second == "true" || it->second == "1" || it->second == "yes") {
    return true;
  }
  if (it->second == "false" || it->second == "0" || it->second == "no") {
    return false;
  }
  return fallback;
}

bool IStage::Process(muon::edm::BatchFrame& /*frame*/,
                     StageExecContext& /*ctx*/,
                     std::string& error_out) {
  error_out = "Stage '" + Describe().type + "' does not support Process()";
  return false;
}

bool IStage::ProcessWindowed(const muon::edm::FrameLease& /*in_lease*/,
                             std::vector<muon::edm::FrameLease>& /*out_leases*/,
                             StageExecContext& /*ctx*/,
                             std::string& error_out) {
  error_out = "Stage '" + Describe().type + "' does not support ProcessWindowed()";
  return false;
}

bool IStage::FlushWindowed(std::vector<muon::edm::FrameLease>& /*out_leases*/,
                           StageExecContext& /*ctx*/,
                           std::string& /*error_out*/) {
  return true;
}

std::uint64_t IStage::ExtractJoinKey(const muon::edm::FrameLease& lease,
                                     std::size_t /*input_idx*/) const {
  return lease.batch_id();
}

bool IStage::ProcessJoin(const std::vector<muon::edm::FrameLease>& /*inputs*/,
                         muon::edm::FrameLease& /*out_lease*/,
                         StageExecContext& /*ctx*/,
                         std::string& error_out) {
  error_out = "Stage '" + Describe().type + "' does not support ProcessJoin()";
  return false;
}

bool IStage::Accumulate(const muon::edm::BatchFrame& /*frame*/,
                        StageExecContext& /*ctx*/,
                        std::string& error_out) {
  error_out = "Stage '" + Describe().type + "' does not support Accumulate()";
  return false;
}

bool IStage::FinalizeRun(muon::edm::FrameLease& /*out_lease*/,
                         StageExecContext& /*ctx*/,
                         std::string& /*error_out*/) {
  return true;
}

std::string ResolveEffectivePortTag(const StageConfig& cfg,
                                    const StageDescriptor& desc,
                                    std::string_view port_name) {
  const auto cfg_it = cfg.port_tags.find(std::string(port_name));
  if (cfg_it != cfg.port_tags.end() && !cfg_it->second.empty()) {
    return cfg_it->second;
  }
  for (const auto& p : desc.ports) {
    if (p.port == port_name) {
      return p.default_tag;
    }
  }
  return std::string(port_name);
}

muon::edm::SlotId ResolveConfiguredSlot(const StageConfig& cfg,
                                        const StageDescriptor& desc,
                                        std::string_view port_name,
                                        const muon::edm::BatchSchema& schema,
                                        bool required,
                                        std::string& error_out) {
  const std::string tag = ResolveEffectivePortTag(cfg, desc, port_name);
  const auto slot = schema.FindSlot(tag);
  if (slot == muon::edm::kInvalidSlotId) {
    if (required) {
      error_out = "Stage '" + cfg.id + "' (" + desc.type + ") missing column tag '" + tag +
                  "' for port '" + std::string(port_name) + "'";
    }
    return muon::edm::kInvalidSlotId;
  }
  for (const auto& p : desc.ports) {
    if (p.port == port_name && !p.type_name.empty()) {
      const auto* spec = schema.Spec(slot);
      if (spec != nullptr && spec->type_name != p.type_name) {
        error_out = "Stage '" + cfg.id + "' port '" + std::string(port_name) + "' expects '" +
                    p.type_name + "', got '" + spec->type_name + "' on tag '" + tag + "'";
        return muon::edm::kInvalidSlotId;
      }
    }
  }
  return slot;
}

StageRegistry& StageRegistry::Instance() {
  static StageRegistry instance;
  return instance;
}

void StageRegistry::Register(std::string type_name, StageFactory factory) {
  std::lock_guard<std::mutex> lock(mu_);
  factories_[std::move(type_name)] = std::move(factory);
}

bool StageRegistry::HasStage(std::string_view type_name) const {
  std::lock_guard<std::mutex> lock(mu_);
  return factories_.find(std::string(type_name)) != factories_.end();
}

std::unique_ptr<IStage> StageRegistry::Create(std::string_view type_name) const {
  StageFactory fn;
  {
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = factories_.find(std::string(type_name));
    if (it == factories_.end() || !it->second) {
      return nullptr;
    }
    fn = it->second;
  }
  return fn();
}

std::vector<StageDescriptor> StageRegistry::ListDescriptors() const {
  std::vector<StageFactory> fns;
  {
    std::lock_guard<std::mutex> lock(mu_);
    fns.reserve(factories_.size());
    for (const auto& kv : factories_) {
      if (kv.second) {
        fns.push_back(kv.second);
      }
    }
  }
  std::vector<StageDescriptor> out;
  out.reserve(fns.size());
  for (const auto& fn : fns) {
    auto s = fn();
    if (s) {
      out.push_back(s->Describe());
    }
  }
  std::sort(out.begin(), out.end(), [](const StageDescriptor& a, const StageDescriptor& b) {
    return a.type < b.type;
  });
  return out;
}

bool StageRegistry::LoadPlugin(const std::string& so_path, std::string& error_out) {
  if (so_path.empty()) {
    error_out = "Empty plugin path";
    return false;
  }
  namespace fs = std::filesystem;
  auto resolve_plugin = [](const std::string& raw) -> std::string {
    if (fs::exists(raw)) return raw;
    char exe_buf[4096]{};
    const ssize_t n = ::readlink("/proc/self/exe", exe_buf, sizeof(exe_buf) - 1);
    if (n > 0) {
      const fs::path exe_dir = fs::path(std::string(exe_buf, static_cast<std::size_t>(n))).parent_path();
      const std::string name = fs::path(raw).filename().string();
      for (const fs::path& cand : {
               exe_dir / name,
               exe_dir / raw,
               exe_dir / "plugins" / name,
               exe_dir / "../lib" / name,
               exe_dir / "../../lib" / name,
           }) {
        if (fs::exists(cand)) {
          return cand.lexically_normal().string();
        }
      }
      for (const fs::path& plugins_root :
           {exe_dir / "plugins", exe_dir / "../plugins", exe_dir / "../../plugins"}) {
        std::error_code ec;
        if (!fs::is_directory(plugins_root, ec)) {
          continue;
        }
        for (const auto& entry : fs::directory_iterator(plugins_root, ec)) {
          if (!entry.is_directory(ec)) {
            continue;
          }
          const fs::path cand = entry.path() / name;
          if (fs::exists(cand, ec)) {
            return cand.lexically_normal().string();
          }
        }
      }
    }
    return raw;
  };
  const std::string resolved_path = resolve_plugin(so_path);
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (std::find(loaded_paths_.begin(), loaded_paths_.end(), resolved_path) !=
        loaded_paths_.end()) {
      return true;
    }
  }

  ::dlerror();
  void* handle = ::dlopen(resolved_path.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (handle == nullptr) {
    const char* err = ::dlerror();
    error_out = "dlopen('" + resolved_path + "') failed: " + (err != nullptr ? err : "unknown error");
    return false;
  }

  ::dlerror();
  void* sym = ::dlsym(handle, "MuonRegisterStages");
  const char* sym_err = ::dlerror();
  if (sym == nullptr || sym_err != nullptr) {
    error_out = "Plugin '" + resolved_path + "' missing symbol 'MuonRegisterStages': " +
                (sym_err != nullptr ? sym_err : "null");
    ::dlclose(handle);
    return false;
  }

  auto reg_fn = reinterpret_cast<PluginRegisterFn>(sym);
  reg_fn(this);

  {
    std::lock_guard<std::mutex> lock(mu_);
    plugin_handles_.push_back(handle);
    loaded_paths_.push_back(resolved_path);
  }
  return true;
}

}  // namespace muon::pipeline
