#pragma once

#include <cstdint>
#include <string>

namespace muon::component {

inline constexpr std::uint32_t kMuonPluginAbiVersion = 1U;
inline constexpr const char* kMuonCoreVersionString = "0.3.0";

enum class ComponentKind : std::uint8_t {
  kUnspecified = 0,
  kPipelineStage = 1,
  kRecipeStep = 2,
  kPolicyPlugin = 3,
  kHalDriver = 4,
};

[[nodiscard]] inline const char* ComponentKindName(ComponentKind kind) noexcept {
  switch (kind) {
    case ComponentKind::kPipelineStage:
      return "pipeline_stage";
    case ComponentKind::kRecipeStep:
      return "recipe_step";
    case ComponentKind::kPolicyPlugin:
      return "policy_plugin";
    case ComponentKind::kHalDriver:
      return "hal_driver";
    case ComponentKind::kUnspecified:
      return "unspecified";
  }
  return "unspecified";
}

enum class DiagnosticSeverity : std::uint8_t {
  kUnspecified = 0,
  kError = 1,
  kWarning = 2,
  kInfo = 3,
};

[[nodiscard]] inline const char* DiagnosticSeverityName(DiagnosticSeverity sev) noexcept {
  switch (sev) {
    case DiagnosticSeverity::kError:
      return "error";
    case DiagnosticSeverity::kWarning:
      return "warning";
    case DiagnosticSeverity::kInfo:
      return "info";
    case DiagnosticSeverity::kUnspecified:
      return "unspecified";
  }
  return "unspecified";
}

struct Diagnostic {
  DiagnosticSeverity severity{DiagnosticSeverity::kError};
  std::string code{};
  std::string message{};
  std::string subject_id{};
  std::string field_path{};
  std::uint32_t line{0};
  std::uint32_t column{0};
};

struct ParamSchemaSpec {
  std::string json_schema{};
  std::string defaults_json{};
  std::string ui_schema_json{};
};

struct ComponentMeta {
  ComponentKind kind{ComponentKind::kUnspecified};
  std::string type_id{};
  std::string display_name{};
  std::string version{kMuonCoreVersionString};
  std::string description{};
  std::string plugin_origin{"builtin"};
  std::uint32_t abi_version{kMuonPluginAbiVersion};
  ParamSchemaSpec param_schema{};
};

}  // namespace muon::component

extern "C" {

struct MuonPluginInfo {
  std::uint32_t abi_version;
  const char* core_version;
  std::uint32_t component_kind;
  const char* plugin_id;
};

using MuonGetPluginInfoFn = const MuonPluginInfo* (*)();

}  // extern "C"

#define MUON_DEFINE_PLUGIN_INFO(KindEnum, PluginIdLiteral)                              \
  extern "C" __attribute__((visibility("default"))) const ::MuonPluginInfo*             \
  MuonGetPluginInfo() {                                                                 \
    static const ::MuonPluginInfo info{                                                 \
        ::muon::component::kMuonPluginAbiVersion,                                       \
        ::muon::component::kMuonCoreVersionString,                                      \
        static_cast<std::uint32_t>(KindEnum),                                           \
        (PluginIdLiteral),                                                              \
    };                                                                                  \
    return &info;                                                                       \
  }
