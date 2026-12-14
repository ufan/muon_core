#include "muon/component/plugin_loader.hh"

#include <dlfcn.h>
#include <unistd.h>

#include <filesystem>
#include <string>
#include <string_view>

namespace muon::component {
namespace {

bool IsCompatibleCoreVersion(std::string_view got, std::string_view expected) noexcept {
  if (got.empty()) return false;
  // Compare major.minor prefix (e.g. "0.3.") so patch bumps stay compatible while major/minor mismatches fail.
  const auto dot1_e = expected.find('.');
  const auto dot2_e = (dot1_e == std::string_view::npos) ? std::string_view::npos
                                                         : expected.find('.', dot1_e + 1U);
  const std::string_view prefix =
      (dot2_e == std::string_view::npos) ? expected : expected.substr(0U, dot2_e + 1U);
  return got.compare(0U, prefix.size(), prefix) == 0;
}

}  // namespace

std::string ResolvePluginPath(const std::string& raw_path) {
  if (raw_path.empty()) {
    return raw_path;
  }
  namespace fs = std::filesystem;
  if (fs::exists(raw_path)) {
    return fs::path(raw_path).lexically_normal().string();
  }
  char exe_buf[4096]{};
  const ssize_t n = ::readlink("/proc/self/exe", exe_buf, sizeof(exe_buf) - 1);
  if (n > 0) {
    const fs::path exe_dir =
        fs::path(std::string(exe_buf, static_cast<std::size_t>(n))).parent_path();
    const std::string name = fs::path(raw_path).filename().string();
    for (const fs::path& cand : {
             exe_dir / name,
             exe_dir / raw_path,
             exe_dir / "plugins" / name,
             exe_dir / "../lib" / name,
             exe_dir / "../../lib" / name,
         }) {
      std::error_code ec;
      if (fs::exists(cand, ec)) {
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
  return raw_path;
}

bool OpenVerifiedPlugin(const std::string& so_path,
                        ComponentKind expected_kind,
                        bool allow_legacy_without_info,
                        const char* entry_symbol,
                        void*& symbol_out,
                        LoadedPluginHandle& handle_out,
                        Diagnostic& error_out) {
  symbol_out = nullptr;
  handle_out = LoadedPluginHandle{};

  if (so_path.empty()) {
    error_out = Diagnostic{
        DiagnosticSeverity::kError,
        "PLUGIN_PATH_EMPTY",
        "Empty plugin path",
        so_path,
        "plugin",
        0U,
        0U,
    };
    return false;
  }

  const std::string resolved_path = ResolvePluginPath(so_path);

  ::dlerror();
  void* handle = ::dlopen(resolved_path.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (handle == nullptr) {
    const char* err = ::dlerror();
    error_out = Diagnostic{
        DiagnosticSeverity::kError,
        "PLUGIN_DLOPEN_FAILED",
        "dlopen('" + resolved_path + "') failed: " + (err != nullptr ? err : "unknown error"),
        resolved_path,
        "plugin",
        0U,
        0U,
    };
    return false;
  }

  LoadedPluginHandle meta_handle{};
  meta_handle.handle = handle;
  meta_handle.path = resolved_path;

  ::dlerror();
  void* info_sym = ::dlsym(handle, "MuonGetPluginInfo");
  const char* info_err = ::dlerror();
  if (info_sym != nullptr && info_err == nullptr) {
    auto info_fn = reinterpret_cast<MuonGetPluginInfoFn>(info_sym);
    const MuonPluginInfo* info = info_fn();
    if (info == nullptr) {
      error_out = Diagnostic{
          DiagnosticSeverity::kError,
          "PLUGIN_ABI_MISMATCH",
          "Plugin '" + resolved_path + "' MuonGetPluginInfo() returned nullptr",
          resolved_path,
          "abi_version",
          0U,
          0U,
      };
      return false;
    }
    if (info->struct_size < sizeof(MuonPluginInfo)) {
      const std::uint32_t got_sz = info->struct_size;
      error_out = Diagnostic{
          DiagnosticSeverity::kError,
          "PLUGIN_ABI_MISMATCH",
          "Plugin '" + resolved_path + "' MuonPluginInfo struct_size too small: expected >=" +
              std::to_string(sizeof(MuonPluginInfo)) + ", got " + std::to_string(got_sz),
          resolved_path,
          "struct_size",
          0U,
          0U,
      };
      return false;
    }
    if (info->abi_version != kMuonPluginAbiVersion) {
      const std::uint32_t got_abi = info->abi_version;
      error_out = Diagnostic{
          DiagnosticSeverity::kError,
          "PLUGIN_ABI_MISMATCH",
          "Plugin '" + resolved_path + "' ABI version mismatch: expected " +
              std::to_string(kMuonPluginAbiVersion) + ", got " + std::to_string(got_abi),
          resolved_path,
          "abi_version",
          0U,
          0U,
      };
      return false;
    }
    if (info->core_version == nullptr ||
        !IsCompatibleCoreVersion(info->core_version, kMuonCoreVersionString)) {
      const std::string got_ver = info->core_version != nullptr ? info->core_version : "<null>";
      error_out = Diagnostic{
          DiagnosticSeverity::kError,
          "PLUGIN_ABI_MISMATCH",
          "Plugin '" + resolved_path + "' core_version mismatch: expected compatible with " +
              std::string(kMuonCoreVersionString) + ", got " + got_ver,
          resolved_path,
          "core_version",
          0U,
          0U,
      };
      return false;
    }
    if (info->plugin_id == nullptr || *info->plugin_id == '\0') {
      error_out = Diagnostic{
          DiagnosticSeverity::kError,
          "PLUGIN_ABI_MISMATCH",
          "Plugin '" + resolved_path + "' has empty or null plugin_id",
          resolved_path,
          "plugin_id",
          0U,
          0U,
      };
      return false;
    }
    if (info->cxx_abi_tag == nullptr ||
        std::string_view(info->cxx_abi_tag) != std::string_view(kMuonCxxAbiTag)) {
      const std::string got_tag = info->cxx_abi_tag != nullptr ? info->cxx_abi_tag : "<null>";
      error_out = Diagnostic{
          DiagnosticSeverity::kError,
          "PLUGIN_ABI_MISMATCH",
          "Plugin '" + resolved_path + "' C++ ABI tag mismatch: expected " +
              std::string(kMuonCxxAbiTag) + ", got " + got_tag,
          resolved_path,
          "cxx_abi_tag",
          0U,
          0U,
      };
      return false;
    }
    if (expected_kind != ComponentKind::kUnspecified && info->component_kind != 0U &&
        info->component_kind != static_cast<std::uint32_t>(expected_kind)) {
      const std::uint32_t got_kind = info->component_kind;
      error_out = Diagnostic{
          DiagnosticSeverity::kError,
          "PLUGIN_KIND_MISMATCH",
          "Plugin '" + resolved_path + "' component kind mismatch: expected " +
              std::to_string(static_cast<std::uint32_t>(expected_kind)) + ", got " +
              std::to_string(got_kind),
          resolved_path,
          "component_kind",
          0U,
          0U,
      };
      return false;
    }
    meta_handle.abi_version = info->abi_version;
    meta_handle.core_version = info->core_version;
    meta_handle.plugin_id = info->plugin_id;
  } else if (!allow_legacy_without_info) {
    error_out = Diagnostic{
        DiagnosticSeverity::kError,
        "PLUGIN_INFO_MISSING",
        "Plugin '" + resolved_path + "' is missing required C ABI symbol 'MuonGetPluginInfo'",
        resolved_path,
        "plugin",
        0U,
        0U,
    };
    return false;
  }

  if (entry_symbol != nullptr && *entry_symbol != '\0') {
    ::dlerror();
    void* sym = ::dlsym(handle, entry_symbol);
    const char* sym_err = ::dlerror();
    if (sym == nullptr || sym_err != nullptr) {
      error_out = Diagnostic{
          DiagnosticSeverity::kError,
          "PLUGIN_SYMBOL_MISSING",
          "Plugin '" + resolved_path + "' missing symbol '" + std::string(entry_symbol) +
              "': " + (sym_err != nullptr ? sym_err : "null"),
          resolved_path,
          "entry_symbol",
          0U,
          0U,
      };
      return false;
    }
    symbol_out = sym;
  }

  handle_out = std::move(meta_handle);
  return true;
}

void ClosePluginHandle(LoadedPluginHandle& handle) noexcept {
  if (handle.handle != nullptr) {
    ::dlclose(handle.handle);
    handle.handle = nullptr;
  }
}

}  // namespace muon::component
