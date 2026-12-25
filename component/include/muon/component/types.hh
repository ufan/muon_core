#pragma once

#include <cstdint>
#include <string>
#include <vector>

#ifndef MUON_PLUGIN_EXPORT
#if defined(_WIN32)
#define MUON_PLUGIN_EXPORT __declspec(dllexport)
#else
#define MUON_PLUGIN_EXPORT __attribute__((visibility("default")))
#endif
#endif

namespace muon::component {

inline constexpr std::uint32_t kMuonPluginAbiVersion = 2U;
inline constexpr const char* kMuonCoreVersionString = "0.3.0";

#if defined(_GLIBCXX_USE_CXX11_ABI) && (_GLIBCXX_USE_CXX11_ABI == 0)
inline constexpr const char* kMuonCxxAbiTag = "cxx17-libstdcxx-oldabi";
#elif defined(_GLIBCXX_RELEASE) || defined(__GLIBCXX__)
inline constexpr const char* kMuonCxxAbiTag = "cxx17-libstdcxx-cxx11abi";
#elif defined(_LIBCPP_ABI_VERSION)
inline constexpr const char* kMuonCxxAbiTag = "cxx17-libcxx";
#elif defined(_MSC_VER)
inline constexpr const char* kMuonCxxAbiTag = "cxx17-msvc";
#else
inline constexpr const char* kMuonCxxAbiTag = "cxx17-generic";
#endif

enum class ComponentKind : std::uint8_t {
  kUnspecified = 0,
  kPipelineStage = 1,
  kRecipeStep = 2,
  kPolicyPlugin = 3,
  kHalDriver = 4,
  kBoardAdapter = 5,
  kConditionType = 6,
  kConditionDerivation = 7,
  kAcceptanceModel = 8,
  kDomainBackend = 9,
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
    case ComponentKind::kBoardAdapter:
      return "board_adapter";
    case ComponentKind::kConditionType:
      return "condition_type";
    case ComponentKind::kConditionDerivation:
      return "condition_derivation";
    case ComponentKind::kAcceptanceModel:
      return "acceptance_model";
    case ComponentKind::kDomainBackend:
      return "domain_backend";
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
  std::string default_toml{};
  std::string ui_schema_json{};
};

struct ComponentPortMeta {
  std::string port_name{};
  std::string type_name{};
  std::string direction{};
  bool required{true};
};

struct ComponentMeta {
  ComponentKind kind{ComponentKind::kUnspecified};
  std::string type_id{};
  std::string display_name{};
  std::string category{};
  std::string version{kMuonCoreVersionString};
  std::string description{};
  std::string plugin_id{};
  std::string plugin_origin{"builtin"};
  bool is_dynamic_plugin{false};
  std::uint32_t abi_version{kMuonPluginAbiVersion};
  std::string core_version{kMuonCoreVersionString};
  ParamSchemaSpec param_schema{};
  std::vector<ComponentPortMeta> ports{};
};

}  // namespace muon::component

#ifndef MUON_DEFINE_PLUGIN_INFO
extern "C" {

struct MuonPluginInfo {
  std::uint32_t struct_size;
  std::uint32_t abi_version;
  const char* core_version;
  std::uint32_t component_kind;
  const char* plugin_id;
  const char* cxx_abi_tag;
};

using MuonGetPluginInfoFn = const MuonPluginInfo* (*)();

}  // extern "C"

#define MUON_DEFINE_PLUGIN_INFO(KindEnum, PluginIdLiteral)                              \
  extern "C" MUON_PLUGIN_EXPORT const ::MuonPluginInfo*                                 \
  MuonGetPluginInfo() {                                                                 \
    static const ::MuonPluginInfo info{                                                 \
        static_cast<std::uint32_t>(sizeof(::MuonPluginInfo)),                           \
        ::muon::component::kMuonPluginAbiVersion,                                       \
        ::muon::component::kMuonCoreVersionString,                                      \
        static_cast<std::uint32_t>(KindEnum),                                           \
        (PluginIdLiteral),                                                              \
        ::muon::component::kMuonCxxAbiTag,                                              \
    };                                                                                  \
    return &info;                                                                       \
  }
#endif
