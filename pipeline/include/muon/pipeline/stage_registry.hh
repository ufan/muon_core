#pragma once

#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "muon/pipeline/stage.hh"

namespace muon::pipeline {

// Process-wide registry supporting built-in static factories + dynamic `--plugin .so` stages.
class StageRegistry {
 public:
  using StageFactory = std::function<std::unique_ptr<IStage>()>;

  static StageRegistry& Instance();

  void Register(std::string type_name, StageFactory factory);

  template <typename StageT>
  void RegisterType() {
    auto probe = std::make_unique<StageT>();
    const auto desc = probe->Describe();
    Register(desc.type, []() { return std::make_unique<StageT>(); });
  }

  [[nodiscard]] bool HasStage(std::string_view type_name) const;
  [[nodiscard]] std::unique_ptr<IStage> Create(std::string_view type_name) const;
  [[nodiscard]] std::vector<StageDescriptor> ListDescriptors() const;

  // Loads a shared-library plugin via dlopen and invokes `MuonRegisterStages(StageRegistry*)`.
  [[nodiscard]] bool LoadPlugin(const std::string& so_path, std::string& error_out);

 private:
  StageRegistry() = default;

  mutable std::mutex mu_;
  std::unordered_map<std::string, StageFactory> factories_{};
  std::vector<void*> plugin_handles_{};
  std::vector<std::string> loaded_paths_{};
};

// C ABI entry point signature expected from dynamic pipeline stage plugins.
using PluginRegisterFn = void (*)(StageRegistry*);

}  // namespace muon::pipeline

#define MUON_DEFINE_PLUGIN_REGISTRAR(FnName)                       \
  extern "C" __attribute__((visibility("default"))) void           \
  MuonRegisterStages(muon::pipeline::StageRegistry* registry) {    \
    if (registry != nullptr) {                                     \
      FnName(*registry);                                           \
    }                                                              \
  }
