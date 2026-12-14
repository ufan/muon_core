#pragma once

#include <cstdint>
#include <string>

#include "muon/component/types.hh"

namespace muon::component {

struct LoadedPluginHandle;
void ClosePluginHandle(LoadedPluginHandle& handle) noexcept;

struct LoadedPluginHandle {
  void* handle{nullptr};
  std::string path{};
  std::string plugin_id{};
  std::uint32_t abi_version{0};
  std::string core_version{};

  LoadedPluginHandle() = default;
  ~LoadedPluginHandle() { ClosePluginHandle(*this); }

  LoadedPluginHandle(const LoadedPluginHandle&) = delete;
  LoadedPluginHandle& operator=(const LoadedPluginHandle&) = delete;

  LoadedPluginHandle(LoadedPluginHandle&& other) noexcept
      : handle(other.handle),
        path(std::move(other.path)),
        plugin_id(std::move(other.plugin_id)),
        abi_version(other.abi_version),
        core_version(std::move(other.core_version)) {
    other.handle = nullptr;
  }

  LoadedPluginHandle& operator=(LoadedPluginHandle&& other) noexcept {
    if (this != &other) {
      ClosePluginHandle(*this);
      handle = other.handle;
      path = std::move(other.path);
      plugin_id = std::move(other.plugin_id);
      abi_version = other.abi_version;
      core_version = std::move(other.core_version);
      other.handle = nullptr;
    }
    return *this;
  }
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

}  // namespace muon::component
