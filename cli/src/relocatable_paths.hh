#pragma once

#include <cstdlib>
#include <filesystem>
#include <sstream>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

namespace muon::cli {

inline std::string& StoredArgv0() {
  static std::string s_argv0;
  return s_argv0;
}

inline void InitCliExecutablePath(const char* argv0) {
  if (argv0 != nullptr && argv0[0] != '\0') {
    StoredArgv0() = argv0;
  }
}

inline std::filesystem::path ResolveExecutableFilePath() {
  namespace fs = std::filesystem;
  char buf[4096]{};
  const ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
  if (n > 0) {
    buf[n] = '\0';
    std::error_code ec;
    const fs::path p = fs::weakly_canonical(fs::path(buf), ec);
    return ec ? fs::path(buf).lexically_normal() : p;
  }

  const std::string& argv0 = StoredArgv0();
  if (argv0.empty()) {
    return {};
  }
  std::error_code ec;
  const fs::path raw(argv0);
  if (raw.has_parent_path()) {
    if (fs::exists(raw, ec)) {
      const fs::path can = fs::weakly_canonical(raw, ec);
      return ec ? fs::absolute(raw).lexically_normal() : can;
    }
    return {};
  }
  if (const char* path_env = std::getenv("PATH"); path_env != nullptr) {
    std::stringstream ss(path_env);
    std::string dir;
    while (std::getline(ss, dir, ':')) {
      if (dir.empty()) continue;
      const fs::path cand = fs::path(dir) / raw;
      if (fs::is_regular_file(cand, ec)) {
        const fs::path can = fs::weakly_canonical(cand, ec);
        return ec ? fs::absolute(cand).lexically_normal() : can;
      }
    }
  }
  return {};
}

inline std::filesystem::path ResolveExecutablePrefixDir() {
  const auto exe = ResolveExecutableFilePath();
  if (exe.empty() || !exe.has_parent_path()) {
    return {};
  }
  const auto exe_dir = exe.parent_path();
  if (!exe_dir.has_parent_path()) {
    return {};
  }
  return exe_dir.parent_path().lexically_normal();
}

inline std::string ResolveShareMuonCoreSubdir(std::string_view subdir) {
  namespace fs = std::filesystem;
  const auto prefix = ResolveExecutablePrefixDir();
  if (prefix.empty()) {
    return {};
  }
  const fs::path cand = prefix / "share" / "muon_core" / std::string(subdir);
  std::error_code ec;
  if (fs::is_directory(cand, ec)) {
    return fs::absolute(cand).lexically_normal().string();
  }
  return {};
}

inline bool IsBareAssetName(std::string_view s) noexcept {
  return !s.empty() && s != "." && s != ".." &&
         s.find('/') == std::string_view::npos &&
         s.find('\\') == std::string_view::npos;
}

inline std::string ResolveTopologyConfigPath(const std::string& requested) {
  namespace fs = std::filesystem;
  std::error_code ec;
  const bool is_default = requested.empty();
  if (!is_default) {
    if (fs::is_regular_file(requested, ec)) {
      return requested;
    }
    if (!IsBareAssetName(requested)) {
      return requested;
    }
  }

  std::vector<std::string> candidate_names;
  if (is_default) {
    candidate_names.emplace_back("T1_standard_muon.toml");
  } else if (requested.size() >= 5U &&
             requested.compare(requested.size() - 5U, 5U, ".toml") == 0) {
    candidate_names.push_back(requested);
  } else {
    candidate_names.push_back(requested + ".toml");
    candidate_names.push_back(requested);
  }

  std::vector<std::string> search_dirs;
  if (const char* env_dir = std::getenv("MUON_CORE_TOPOLOGIES_DIR");
      env_dir != nullptr && env_dir[0] != '\0') {
    search_dirs.emplace_back(env_dir);
  }
  if (const std::string reloc = ResolveShareMuonCoreSubdir("topologies"); !reloc.empty()) {
    search_dirs.push_back(reloc);
  }
  search_dirs.emplace_back("configs/topologies");
  search_dirs.emplace_back("core/configs/topologies");
#ifdef MUON_DEFAULT_TOPOLOGIES_DIR
  search_dirs.emplace_back(MUON_DEFAULT_TOPOLOGIES_DIR);
#endif
  search_dirs.emplace_back("/usr/local/share/muon_core/topologies");
  search_dirs.emplace_back("/usr/share/muon_core/topologies");

  for (const auto& dir : search_dirs) {
    if (dir.empty()) continue;
    for (const auto& name : candidate_names) {
      const fs::path cand = fs::path(dir) / name;
      if (fs::is_regular_file(cand, ec)) {
        return fs::absolute(cand).lexically_normal().string();
      }
    }
  }
  return is_default ? std::string("core/configs/topologies/T1_standard_muon.toml") : requested;
}

inline std::string ResolveConditionsPackagePath(const std::string& model_or_pkg) {
  namespace fs = std::filesystem;
  std::error_code ec;
  if (!model_or_pkg.empty()) {
    const fs::path direct(model_or_pkg);
    if (fs::is_directory(direct, ec) &&
        fs::is_regular_file(direct / "condition_package.toml", ec)) {
      return fs::absolute(direct).lexically_normal().string();
    }
    if (!IsBareAssetName(model_or_pkg)) {
      return {};
    }
  }

  const std::string pkg_name = model_or_pkg.empty() ? std::string("shentie") : model_or_pkg;
  std::vector<std::string> search_dirs;
  if (const char* env_dir = std::getenv("MUON_CORE_CONDITIONS_DIR");
      env_dir != nullptr && env_dir[0] != '\0') {
    search_dirs.emplace_back(env_dir);
  }
  if (const std::string reloc = ResolveShareMuonCoreSubdir("conditions"); !reloc.empty()) {
    search_dirs.push_back(reloc);
  }
  search_dirs.emplace_back("configs/conditions");
  search_dirs.emplace_back("core/configs/conditions");
#ifdef MUON_DEFAULT_CONDITIONS_DIR
  search_dirs.emplace_back(MUON_DEFAULT_CONDITIONS_DIR);
#endif
  search_dirs.emplace_back("/usr/local/share/muon_core/conditions");
  search_dirs.emplace_back("/usr/share/muon_core/conditions");

  for (const auto& dir : search_dirs) {
    if (dir.empty()) continue;
    const fs::path cand = fs::path(dir) / pkg_name;
    if (fs::is_directory(cand, ec)) {
      return fs::absolute(cand).lexically_normal().string();
    }
  }
  return {};
}

inline std::string ResolveQcConfigsDir() {
  namespace fs = std::filesystem;
  std::error_code ec;
  std::vector<std::string> search_dirs;
  if (const char* env_dir = std::getenv("MUON_CORE_QC_DIR");
      env_dir != nullptr && env_dir[0] != '\0') {
    search_dirs.emplace_back(env_dir);
  }
  if (const std::string reloc = ResolveShareMuonCoreSubdir("qc"); !reloc.empty()) {
    search_dirs.push_back(reloc);
  }
  search_dirs.emplace_back("configs/qc");
  search_dirs.emplace_back("core/configs/qc");
#ifdef MUON_DEFAULT_QC_CONFIGS_DIR
  search_dirs.emplace_back(MUON_DEFAULT_QC_CONFIGS_DIR);
#endif
  search_dirs.emplace_back("/usr/local/share/muon_core/qc");
  search_dirs.emplace_back("/usr/share/muon_core/qc");

  for (const auto& dir : search_dirs) {
    if (!dir.empty() && fs::is_directory(dir, ec)) {
      return fs::absolute(fs::path(dir)).lexically_normal().string();
    }
  }
  return {};
}

inline std::string ResolveContractsDir() {
  namespace fs = std::filesystem;
  std::error_code ec;
  std::vector<std::string> search_dirs;
  if (const char* env_dir = std::getenv("MUON_CORE_CONTRACTS_DIR");
      env_dir != nullptr && env_dir[0] != '\0') {
    search_dirs.emplace_back(env_dir);
  }
  if (const std::string reloc = ResolveShareMuonCoreSubdir("contracts"); !reloc.empty()) {
    search_dirs.push_back(reloc);
  }
  search_dirs.emplace_back("contracts");
  search_dirs.emplace_back("core/contracts");
#ifdef MUON_DEFAULT_CONTRACTS_DIR
  search_dirs.emplace_back(MUON_DEFAULT_CONTRACTS_DIR);
#endif
  search_dirs.emplace_back("/usr/local/share/muon_core/contracts");
  search_dirs.emplace_back("/usr/share/muon_core/contracts");

  for (const auto& dir : search_dirs) {
    if (!dir.empty() && fs::is_directory(dir, ec)) {
      return fs::absolute(fs::path(dir)).lexically_normal().string();
    }
  }
  return {};
}

}  // namespace muon::cli
