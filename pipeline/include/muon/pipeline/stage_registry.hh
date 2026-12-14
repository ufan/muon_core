#pragma once

#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "muon/component/component_registry.hh"
#include "muon/component/types.hh"
#include "muon/pipeline/stage.hh"

namespace muon::pipeline {

// Process-wide registry supporting built-in static factories + dynamic `--plugin .so` stages,
// backed by Muon::Component's shared ComponentRegistry<IStage> (IC-10).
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

  // Loads a shared-library plugin via dlopen, checks MuonGetPluginInfo ABI when present,
  // and invokes `MuonRegisterStages(StageRegistry*)`.
  [[nodiscard]] bool LoadPlugin(const std::string& so_path, std::string& error_out);

  [[nodiscard]] const muon::component::ComponentRegistry<IStage>& component_registry() const noexcept {
    return registry_;
  }

  [[nodiscard]] bool ValidateStageParams(
      std::string_view type_name,
      const StageParamMap& params,
      std::string_view subject_id,
      std::vector<muon::component::Diagnostic>& diagnostics_out) const;

 private:
  StageRegistry() : registry_(muon::component::ComponentKind::kPipelineStage) {}

  mutable std::mutex mu_{};
  muon::component::ComponentRegistry<IStage> registry_;
};

// C ABI entry point signature expected from dynamic pipeline stage plugins.
using PluginRegisterFn = void (*)(StageRegistry*);

}  // namespace muon::pipeline

#define MUON_DEFINE_PLUGIN_REGISTRAR(FnName)                                       \
  MUON_DEFINE_PLUGIN_INFO(::muon::component::ComponentKind::kPipelineStage,        \
                          #FnName)                                                 \
  extern "C" __attribute__((visibility("default"))) void                           \
  MuonRegisterStages(muon::pipeline::StageRegistry* registry) {                    \
    if (registry != nullptr) {                                                     \
      FnName(*registry);                                                           \
    }                                                                              \
  }
