#pragma once

#include <cstdint>
#include <string>

#include "muon/component/types.hh"

namespace muon::component {

struct LoadedPluginHandle {
  void* handle{nullptr};
  std::string path{};
  std::string plugin_id{};
  std::uint32_t abi_version{0};
  std::string core_version{};
};

/// Resolves `so_path`, opens it via `dlopen(RTLD_NOW | RTLD_LOCAL)`, verifies the optional/required
/// `MuonGetPluginInfo` ABI handshake, and resolves `entry_symbol`.
[[nodiscard]] bool OpenVerifiedPlugin(const std::string& so_path,
                                      ComponentKind expected_kind,
                                      bool allow_legacy_without_info,
                                      const char* entry_symbol,
                                      void*& symbol_out,
                                      LoadedPluginHandle& handle_out,
                                      Diagnostic& error_out);

/// Returns normalized path resolution matching executable-relative plugin lookup rules.
[[nodiscard]] std::string ResolvePluginPath(const std::string& raw_path);

void ClosePluginHandle(LoadedPluginHandle& handle) noexcept;

}  // namespace muon::component
