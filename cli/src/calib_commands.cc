#include "calib_commands.hh"
#include "relocatable_paths.hh"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/document.hh"
#include "muon/conditions/v3/provider.hh"
#include "muon/conditions/v3/registry.hh"
#include "muon/conditions/v3/store.hh"
#include "muon/conditions/v3/types.hh"
#include "muon/edm/sha256.hh"
#include "muon/io/data_sources.hh"
#include "muon/io/mcap_io.hh"
#include "muon/preprocess/raw_chunk_source.hh"

namespace muon::cli {
namespace {

namespace v3 = muon::conditions::v3;
constexpr std::int64_t kMinValidUtcEpochNs = 946'684'800'000'000'000LL;

std::int64_t NowUtcNs() noexcept {
  return static_cast<std::int64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
}

bool NaturalPathLessCalib(const std::string& a, const std::string& b) {
  const std::string na = std::filesystem::path(a).filename().string();
  const std::string nb = std::filesystem::path(b).filename().string();
  std::size_t ia = 0U, ib = 0U;
  while (ia < na.size() && ib < nb.size()) {
    const bool da = std::isdigit(static_cast<unsigned char>(na[ia])) != 0;
    const bool db = std::isdigit(static_cast<unsigned char>(nb[ib])) != 0;
    if (da && db) {
      std::size_t ja = ia, jb = ib;
      while (ja < na.size() && std::isdigit(static_cast<unsigned char>(na[ja])) != 0) ++ja;
      while (jb < nb.size() && std::isdigit(static_cast<unsigned char>(nb[jb])) != 0) ++jb;
      std::uint64_t va = 0U, vb = 0U;
      try {
        va = std::stoull(na.substr(ia, ja - ia));
        vb = std::stoull(nb.substr(ib, jb - ib));
      } catch (...) {
      }
      if (va != vb) return va < vb;
      if ((ja - ia) != (jb - ib)) return (ja - ia) < (jb - ib);
      ia = ja;
      ib = jb;
    } else {
      if (na[ia] != nb[ib]) return na[ia] < nb[ib];
      ++ia;
      ++ib;
    }
  }
  return (na.size() != nb.size()) ? (na.size() < nb.size()) : (a < b);
}

bool ExpandCalibrateInputSegments(const std::vector<std::string>& raw_inputs,
                                  std::vector<std::string>& segments_out,
                                  std::string& error_out) {
  segments_out.clear();
  error_out.clear();
  namespace fs = std::filesystem;
  std::error_code ec;
  for (const auto& raw : raw_inputs) {
    if (raw.empty()) continue;
    const fs::path p(raw);
    if (!fs::exists(p, ec)) {
      error_out = "input path does not exist: '" + raw + "'";
      return false;
    }
    if (fs::is_regular_file(p, ec)) {
      segments_out.push_back(p.string());
      continue;
    }
    if (fs::is_directory(p, ec)) {
      std::vector<std::string> mcaps;
      std::vector<std::string> dats;
      for (const auto& entry :
           fs::recursive_directory_iterator(p, fs::directory_options::follow_directory_symlink, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        std::string ext = entry.path().extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (ext == ".mcap") {
          mcaps.push_back(entry.path().string());
        } else if (ext == ".dat") {
          dats.push_back(entry.path().string());
        }
      }
      std::sort(mcaps.begin(), mcaps.end(), NaturalPathLessCalib);
      std::sort(dats.begin(), dats.end(), NaturalPathLessCalib);
      const auto& chosen = !mcaps.empty() ? mcaps : dats;
      if (chosen.empty()) {
        error_out = "no .mcap or .dat segment files found in run directory '" + raw + "'";
        return false;
      }
      segments_out.insert(segments_out.end(), chosen.begin(), chosen.end());
      continue;
    }
    error_out = "unsupported input path (expected .mcap/.dat file or run directory): '" + raw + "'";
    return false;
  }
  if (segments_out.empty()) {
    error_out = "--input and --output/-o are required";
    return false;
  }
  return true;
}

std::optional<std::int64_t> ProbeSegmentsEarliestUtcNs(const std::vector<std::string>& segments) {
  std::optional<std::int64_t> best;
  auto consider = [&](std::optional<std::int64_t> cand) {
    if (cand.has_value() && *cand >= kMinValidUtcEpochNs &&
        (!best.has_value() || *cand < *best)) {
      best = *cand;
    }
  };
  for (const auto& seg : segments) {
    std::string ext = std::filesystem::path(seg).extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (ext == ".mcap") {
      muon::io::McapFileSource src(seg);
      consider(src.InitialTimestampUtcNs());
    } else {
      muon::io::RawDatFileSource src(seg);
      consider(src.InitialTimestampUtcNs());
    }
  }
  return best;
}

bool OverlayPrefersLatestReconciledCli(const std::string& ovl_path) {
  std::unique_ptr<v3::SqliteConditionsStoreV3> ovl;
  std::string oerr;
  if (!v3::SqliteConditionsStoreV3::OpenReadOnly(ovl_path, ovl, oerr) || !ovl) {
    return false;
  }
  v3::StationMetaRecord sm{};
  const bool is_cand_tier =
      ovl->ReadStationMeta(sm, oerr) && sm.deployment_tier == "candidate_overlay";
  std::vector<v3::ConditionSetRecord> sets;
  if (!ovl->ListConditionSets(sets, oerr)) {
    return false;
  }
  bool has_live_online_only_online = false;
  bool has_latest_reconciled = false;
  for (const auto& s : sets) {
    if (s.condition_set == v3::kConditionSetLiveOnline && !s.members.empty()) {
      bool all_online = true;
      for (const auto& [_, tl] : s.members) {
        if (tl != v3::kTimelineOnline) {
          all_online = false;
          break;
        }
      }
      if (all_online && !is_cand_tier) {
        has_live_online_only_online = true;
      }
    }
    if (s.condition_set == v3::kConditionSetLatestReconciled && !s.members.empty()) {
      has_latest_reconciled = true;
    }
  }
  if (has_live_online_only_online) {
    return false;
  }
  if (has_latest_reconciled) {
    return true;
  }
  std::vector<v3::ConditionTypeTraits> types;
  if (ovl->ListRegisteredTypes(types, oerr)) {
    for (const auto& t : types) {
      std::vector<v3::TimelineRecord> tls;
      if (ovl->ListTimelines(t.condition_type, tls, oerr)) {
        for (const auto& tl : tls) {
          if (tl.timeline == v3::kTimelineReconciled) {
            return true;
          }
        }
      }
    }
  }
  return false;
}

bool IsCanonicalDetectorModelNameCli(std::string_view bn) noexcept {
  return bn == "shentie" || bn == "150only" || bn == "150fullsys" || bn == "nankeda";
}

bool IsDirectory(const std::string& path) {
  std::error_code ec;
  return std::filesystem::is_directory(path, ec);
}

bool EndsWith(std::string_view str, std::string_view suffix) {
  return str.size() >= suffix.size() &&
         str.substr(str.size() - suffix.size()) == suffix;
}

bool ReadFileToString(const std::string& path, std::string& out, std::string& error_out) {
  std::ifstream ifs(path, std::ios::binary);
  if (!ifs.is_open()) {
    error_out = "failed to open file: " + path;
    return false;
  }
  std::ostringstream oss;
  oss << ifs.rdbuf();
  out = oss.str();
  return true;
}

bool WriteStringToFile(const std::string& path,
                       std::string_view content,
                       std::string& error_out) {
  const auto parent = std::filesystem::path(path).parent_path();
  if (!parent.empty()) {
    std::error_code ec;
    std::filesystem::create_directories(parent, ec);
  }
  std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
  if (!ofs.is_open()) {
    error_out = "failed to open file for write: " + path;
    return false;
  }
  ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
  if (!ofs.good()) {
    error_out = "failed writing file: " + path;
    return false;
  }
  return true;
}

bool ParseInt64Simple(std::string_view sv, std::int64_t& out) noexcept {
  std::string s(sv);
  char* endp = nullptr;
  const long long v = std::strtoll(s.c_str(), &endp, 10);
  if (endp == s.c_str()) return false;
  while (*endp != '\0' && std::isspace(static_cast<unsigned char>(*endp)) != 0) ++endp;
  if (*endp != '\0') return false;
  out = static_cast<std::int64_t>(v);
  return true;
}

bool ParseHotMaskArg(std::string_view arg,
                     std::vector<muon::calibration::ChannelAddress>& out,
                     std::string& error_out) {
  std::set<std::tuple<std::uint8_t, std::uint8_t, std::uint8_t>> seen;
  for (const auto& existing : out) {
    seen.emplace(existing.adm, existing.chip, existing.ch);
  }
  auto add_entry = [&](std::int64_t adm, std::int64_t chip, std::int64_t ch) -> bool {
    if (adm < 0 || adm > 7 || chip < 0 || chip > 23 || ch < 0 || ch > 127) {
      return false;
    }
    const auto key = std::make_tuple(static_cast<std::uint8_t>(adm),
                                     static_cast<std::uint8_t>(chip),
                                     static_cast<std::uint8_t>(ch));
    if (seen.insert(key).second) {
      out.push_back(muon::calibration::ChannelAddress{
          std::get<0>(key),
          std::get<1>(key),
          std::get<2>(key),
      });
    }
    return true;
  };

  auto trim_sv = [](std::string_view s) -> std::string_view {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())) != 0) s.remove_prefix(1U);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())) != 0) s.remove_suffix(1U);
    return s;
  };

  // Support CSV file path emitted by `muon-pipe qc --emit-hot-mask <csv>` (8-col or 3-col).
  std::error_code ec;
  const std::filesystem::path maybe_path{std::string(trim_sv(arg))};
  if (!maybe_path.empty() && std::filesystem::is_regular_file(maybe_path, ec)) {
    std::string content;
    if (!ReadFileToString(maybe_path.string(), content, error_out)) {
      return false;
    }
    std::istringstream iss(content);
    std::string line;
    bool checked_header = false;
    int col_adm = 0;
    int col_chip = 1;
    int col_ch = 2;
    std::size_t line_no = 0U;
    while (std::getline(iss, line)) {
      ++line_no;
      if (!line.empty() && line.back() == '\r') line.pop_back();
      const std::string_view trimmed = trim_sv(line);
      if (trimmed.empty() || trimmed.front() == '#') continue;

      std::vector<std::string_view> cells;
      std::size_t cpos = 0U;
      while (true) {
        const std::size_t c = trimmed.find(',', cpos);
        if (c == std::string_view::npos) {
          cells.push_back(trim_sv(trimmed.substr(cpos)));
          break;
        }
        cells.push_back(trim_sv(trimmed.substr(cpos, c - cpos)));
        cpos = c + 1U;
      }

      if (!checked_header) {
        checked_header = true;
        bool has_alpha = false;
        for (const auto cell : cells) {
          for (char ch_c : cell) {
            if (std::isalpha(static_cast<unsigned char>(ch_c)) != 0) {
              has_alpha = true;
              break;
            }
          }
          if (has_alpha) break;
        }
        if (has_alpha) {
          col_adm = -1;
          col_chip = -1;
          col_ch = -1;
          for (std::size_t idx = 0U; idx < cells.size(); ++idx) {
            std::string low(cells[idx]);
            std::transform(low.begin(), low.end(), low.begin(),
                           [](unsigned char ch_c) { return static_cast<char>(std::tolower(ch_c)); });
            if (low == "adm") col_adm = static_cast<int>(idx);
            else if (low == "chip") col_chip = static_cast<int>(idx);
            else if (low == "ch" || low == "channel") col_ch = static_cast<int>(idx);
          }
          if (col_adm < 0 || col_chip < 0 || col_ch < 0) {
            error_out = "invalid --hot-mask CSV header in '" + maybe_path.string() +
                        "' (expected columns 'adm', 'chip', 'ch')";
            return false;
          }
          continue;
        }
        // Headerless CSV: support 8-col (layer,axis,strip,occupancy,count,adm,chip,ch) or 3-col (adm,chip,ch).
        if (cells.size() >= 8U) {
          col_adm = 5;
          col_chip = 6;
          col_ch = 7;
        } else if (cells.size() == 3U) {
          col_adm = 0;
          col_chip = 1;
          col_ch = 2;
        } else {
          error_out = "malformed --hot-mask CSV row at line " + std::to_string(line_no) +
                      " in '" + maybe_path.string() + "'";
          return false;
        }
      }

      const int max_col = std::max({col_adm, col_chip, col_ch});
      if (static_cast<int>(cells.size()) <= max_col) {
        error_out = "short --hot-mask CSV row at line " + std::to_string(line_no) + " in '" +
                    maybe_path.string() + "'";
        return false;
      }
      std::int64_t adm = 0, chip = 0, ch = 0;
      if (!ParseInt64Simple(cells[static_cast<std::size_t>(col_adm)], adm) ||
          !ParseInt64Simple(cells[static_cast<std::size_t>(col_chip)], chip) ||
          !ParseInt64Simple(cells[static_cast<std::size_t>(col_ch)], ch) ||
          !add_entry(adm, chip, ch)) {
        error_out = "invalid or out-of-range --hot-mask CSV entry at line " +
                    std::to_string(line_no) + " in '" + maybe_path.string() + "'";
        return false;
      }
    }
    return true;
  }

  std::size_t pos = 0;
  while (pos < arg.size()) {
    const std::size_t comma = arg.find(',', pos);
    const std::string_view token = trim_sv(
        (comma == std::string_view::npos) ? arg.substr(pos) : arg.substr(pos, comma - pos));
    if (!token.empty()) {
      const std::size_t c1 = token.find(':');
      const std::size_t c2 = (c1 == std::string_view::npos) ? c1 : token.find(':', c1 + 1U);
      if (c1 == std::string_view::npos || c2 == std::string_view::npos ||
          token.find(':', c2 + 1U) != std::string_view::npos) {
        error_out = "invalid --hot-mask entry '" + std::string(token) +
                    "' (expected adm:chip:ch or path to hot-mask CSV)";
        return false;
      }
      std::int64_t adm = 0, chip = 0, ch = 0;
      if (!ParseInt64Simple(token.substr(0, c1), adm) ||
          !ParseInt64Simple(token.substr(c1 + 1U, c2 - c1 - 1U), chip) ||
          !ParseInt64Simple(token.substr(c2 + 1U), ch) || !add_entry(adm, chip, ch)) {
        error_out = "out-of-range --hot-mask entry '" + std::string(token) + "'";
        return false;
      }
    }
    if (comma == std::string_view::npos) break;
    pos = comma + 1U;
  }
  return true;
}

void PrintErrorJson(std::string_view subcommand, std::string_view error) {
  const nlohmann::json j{
      {"ok", false},
      {"command", subcommand},
      {"error", error},
  };
  std::cout << j.dump(2) << "\n";
}

bool ParseVec3Csv(const std::string& csv, std::array<double, 3>& out, std::string& perr) {
  std::vector<double> vals;
  if (!csv.empty()) {
    std::size_t pos = 0U;
    while (true) {
      const std::size_t comma = csv.find(',', pos);
      const std::string tok =
          (comma == std::string::npos) ? csv.substr(pos) : csv.substr(pos, comma - pos);
      if (tok.empty()) {
        perr = "empty numeric token in '" + csv + "'";
        return false;
      }
      try {
        std::size_t idx = 0;
        const double v = std::stod(tok, &idx);
        if (idx != tok.size() || !std::isfinite(v)) {
          perr = "invalid numeric token '" + tok + "'";
          return false;
        }
        vals.push_back(v);
      } catch (...) {
        perr = "invalid numeric token '" + tok + "'";
        return false;
      }
      if (comma == std::string::npos) break;
      pos = comma + 1U;
    }
  }
  if (vals.size() != 3U) {
    perr = "expected 3 comma-separated numbers (got '" + csv + "')";
    return false;
  }
  out = {vals[0], vals[1], vals[2]};
  return true;
}

std::string FormatUtcRfc3339Z(std::int64_t utc_ns) {
  const std::time_t sec =
      (utc_ns > 0)
          ? static_cast<std::time_t>(utc_ns / 1000000000LL)
          : std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
  std::tm utc_tm{};
  ::gmtime_r(&sec, &utc_tm);
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ",
                utc_tm.tm_year + 1900, utc_tm.tm_mon + 1, utc_tm.tm_mday,
                utc_tm.tm_hour, utc_tm.tm_min, utc_tm.tm_sec);
  return std::string(buf);
}

std::string ResolveDefaultConditionsPackageDir(const std::string& model) {
  return ResolveConditionsPackagePath(model);
}

bool LoadV3ChannelMapAndLogic(
    const std::string& channel_map_path,
    const std::string& db_path,
    const std::string& package_dir,
    const std::vector<std::string>& overlays,
    const std::vector<std::string>& overrides,
    const std::string& bind_file,
    const std::string& condition_set,
    const std::string& detector_model,
    std::int64_t at_utc_ns,
    std::shared_ptr<const v3::PlanarChannelMap>& map_out,
    std::shared_ptr<const v3::PlanarTriggerLogic>& logic_out,
    std::map<std::string, std::string>& upstream_out,
    std::string& error_out) {
  v3::RegisterBuiltinConditionTypes();
  map_out.reset();
  logic_out.reset();

  if (!channel_map_path.empty() && !IsDirectory(channel_map_path)) {
    v3::ConditionDocument doc;
    if (!v3::ParseCondEcsvFile(channel_map_path, doc, error_out)) {
      return false;
    }
    const auto codec = v3::ConditionTypeRegistry::Instance().FindCodec("planar.channel_map");
    if (!codec) {
      error_out = "missing codec for planar.channel_map";
      return false;
    }
    v3::CompiledPayloadPtr compiled;
    if (!codec->Compile(doc, compiled, error_out)) {
      return false;
    }
    std::string sha;
    (void)doc.ComputeParamsCanonicalSha256(sha, error_out);
    if (sha.size() == 64U) upstream_out["planar.channel_map"] = sha;
    map_out = std::static_pointer_cast<const v3::PlanarChannelMap>(compiled);
    return true;
  }

  v3::ConditionsBindingConfig cfg{};
  if (!bind_file.empty()) {
    if (!v3::ParseConditionsBindingTomlFile(bind_file, cfg, error_out)) {
      return false;
    }
  }
  if (!db_path.empty()) cfg.db_path = v3::ResolveConditionsDbFilePath(db_path, false);
  if (!package_dir.empty()) {
    const std::string resolved_pkg = ResolveConditionsPackagePath(package_dir);
    cfg.package_dir = resolved_pkg.empty() ? package_dir : resolved_pkg;
  } else if (!channel_map_path.empty() && IsDirectory(channel_map_path)) {
    cfg.package_dir = channel_map_path;
  } else if (!cfg.db_path.has_value() && !cfg.package_dir.has_value()) {
    const std::string def_pkg = ResolveDefaultConditionsPackageDir(detector_model);
    if (!def_pkg.empty()) cfg.package_dir = def_pkg;
  }
  if (!overlays.empty()) {
    for (const auto& ov : overlays) {
      cfg.candidate_overlay_paths.push_back(v3::ResolveConditionsDbFilePath(ov, false));
    }
  }
  if (!overrides.empty()) cfg.cli_overrides = overrides;
  if (!condition_set.empty()) cfg.spec.defaults.condition_set = condition_set;
  if (!cfg.candidate_overlay_paths.empty() &&
      (cfg.spec.defaults.condition_set.empty() ||
       cfg.spec.defaults.condition_set == v3::kConditionSetLiveOnline)) {
    for (const auto& ovl_p : cfg.candidate_overlay_paths) {
      if (OverlayPrefersLatestReconciledCli(ovl_p)) {
        cfg.spec.defaults.condition_set = v3::kConditionSetLatestReconciled;
        break;
      }
    }
  }
  cfg.spec.defaults.missing_policy = v3::MissingPolicy::kAllowSyntheticDefaults;

  if (!cfg.db_path.has_value() && !cfg.package_dir.has_value() && cfg.spec.sources.empty()) {
    return true;
  }

  std::unique_ptr<v3::ConditionsProvider> prov;
  if (!v3::ConditionsProvider::Open(cfg, prov, error_out)) {
    return false;
  }
  std::int64_t q_ns = (at_utc_ns >= 0) ? at_utc_ns : NowUtcNs();
  std::shared_ptr<const v3::ConditionsSlice> slice;
  if (!prov->AcquireSlice(q_ns, slice, error_out)) {
    if (q_ns == 0) {
      std::string fallback_err;
      const std::int64_t now_ns = NowUtcNs();
      if (prov->AcquireSlice(now_ns, slice, fallback_err)) {
        q_ns = now_ns;
        error_out.clear();
      } else {
        return false;
      }
    } else {
      return false;
    }
  }
  if (!cfg.candidate_overlay_paths.empty() && slice) {
    bool any_ovl_used = false;
    for (const auto& re : slice->receipt.entries) {
      if (re.authority_status == v3::AuthorityStatus::kCandidateOverlay) {
        any_ovl_used = true;
        break;
      }
    }
    if (!any_ovl_used) {
      std::cerr << "WARN: --overlay resolved 0 active candidate windows at query_utc_ns=" << q_ns
                << " (verify overlay IOV valid_from_ns or condition_set)\n";
    }
  }
  const auto cmap_slot = prov->ResolveSlot(v3::PlanarChannelMap::kTypeId);
  if (cmap_slot != v3::kInvalidCondSlotId) {
    map_out = slice->Get<v3::PlanarChannelMap>(cmap_slot);
  }
  const auto logic_slot = prov->ResolveSlot(v3::PlanarTriggerLogic::kTypeId);
  if (logic_slot != v3::kInvalidCondSlotId) {
    logic_out = slice->Get<v3::PlanarTriggerLogic>(logic_slot);
  }
  for (const auto& re : slice->receipt.entries) {
    if (!re.payload_sha256s.empty() && re.payload_sha256s.front().size() == 64U) {
      upstream_out[re.condition_type] = re.payload_sha256s.front();
    }
  }
  return true;
}

std::string InferCliDetectorModel(const std::string& explicit_model,
                                  const std::string& conditions_db_path,
                                  const std::string& conditions_package_dir,
                                  const v3::PlanarChannelMap* cmap,
                                  const v3::PlanarGeometry* geom = nullptr) {
  if (!explicit_model.empty()) {
    return explicit_model;
  }
  if (!conditions_package_dir.empty()) {
    std::filesystem::path pkg_p = std::filesystem::path(conditions_package_dir).lexically_normal();
    if (pkg_p.filename().empty() || pkg_p.filename() == ".") {
      pkg_p = pkg_p.parent_path();
    }
    std::error_code ec;
    for (const char* fname : {"condition_package.toml", "planar.geometry.cond.toml"}) {
      const auto manifest_p = pkg_p / fname;
      if (std::filesystem::is_regular_file(manifest_p, ec)) {
        std::string manifest_text, perr;
        if (ReadFileToString(manifest_p.string(), manifest_text, perr)) {
          std::istringstream iss(manifest_text);
          std::string line;
          while (std::getline(iss, line)) {
            const auto hash = line.find('#');
            if (hash != std::string::npos) line.resize(hash);
            const auto pos = line.find("detector_model");
            if (pos == std::string::npos) continue;
            const auto eq = line.find('=', pos);
            const auto q1 = (eq != std::string::npos) ? line.find('"', eq) : std::string::npos;
            const auto q2 =
                (q1 != std::string::npos) ? line.find('"', q1 + 1U) : std::string::npos;
            if (q1 != std::string::npos && q2 != std::string::npos && q2 > q1 + 1U) {
              return line.substr(q1 + 1U, q2 - q1 - 1U);
            }
          }
        }
      }
    }
    const std::string bn = pkg_p.filename().string();
    if (IsCanonicalDetectorModelNameCli(bn)) {
      return bn;
    }
  }
  std::string db_station_fallback;
  if (!conditions_db_path.empty()) {
    std::unique_ptr<v3::SqliteConditionsStoreV3> ro;
    std::string e;
    if (v3::SqliteConditionsStoreV3::OpenReadOnly(conditions_db_path, ro, e) && ro) {
      v3::StationMetaRecord sm{};
      if (ro->ReadStationMeta(sm, e)) {
        if (!sm.detector_serial.empty()) {
          return sm.detector_serial;
        }
        db_station_fallback = sm.station_id;
      }
    }
  }
  if (cmap != nullptr && !cmap->entries.empty()) {
    std::size_t connected_count = 0U;
    std::set<std::int16_t> connected_chambers;
    for (const auto& e : cmap->entries) {
      if (e.connected && e.channel_idx >= 0) {
        ++connected_count;
        if (e.chamber >= 0) {
          connected_chambers.insert(e.chamber);
        }
      }
    }
    const std::size_t n_ch =
        (geom != nullptr && !geom->chambers.empty()) ? geom->chambers.size()
                                                     : connected_chambers.size();
    if (n_ch >= 4U) {
      return (connected_count >= 2944U) ? "nankeda" : "150fullsys";
    }
    if (n_ch == 3U) {
      return (connected_count >= 2048U) ? "150only" : "shentie";
    }
  }
  if (!db_station_fallback.empty()) {
    return db_station_fallback;
  }
  return "shentie";
}

}  // namespace

int RunCalibExtract(const ExtractCliOptions& opt) {
  muon::calibration::BaselineExtractorConfig cfg = opt.cfg;
  cfg.num_threads = opt.threads;

  if (!opt.regime_str.empty() &&
      !muon::calibration::ParseOperatingRegime(opt.regime_str, cfg.regime)) {
    PrintErrorJson("extract", "invalid --regime (expected QUIET or EXCAVATING): " + opt.regime_str);
    return kCalibExitUsage;
  }
  if (!opt.hv_str.empty() && !muon::calibration::ParseHvState(opt.hv_str, cfg.hv_state)) {
    PrintErrorJson("extract", "invalid --hv: " + opt.hv_str);
    return kCalibExitUsage;
  }
  const std::string primary_out = !opt.out_file.empty() ? opt.out_file : opt.out_csv;
  std::vector<std::string> raw_inputs = opt.input_paths;
  if (raw_inputs.empty() && !opt.input_path.empty()) {
    raw_inputs.push_back(opt.input_path);
  }
  if (raw_inputs.empty() || primary_out.empty()) {
    PrintErrorJson("extract", "--input and --output/-o are required");
    return kCalibExitUsage;
  }
  std::vector<std::string> segments;
  std::string err;
  if (!ExpandCalibrateInputSegments(raw_inputs, segments, err)) {
    PrintErrorJson("extract", err);
    return kCalibExitFail;
  }

  const std::optional<std::int64_t> probed_utc_ns = ProbeSegmentsEarliestUtcNs(segments);
  const std::int64_t eff_valid_from_ns =
      (opt.valid_from_utc_ns >= 0) ? opt.valid_from_utc_ns : probed_utc_ns.value_or(0);
  const std::int64_t query_utc_ns = eff_valid_from_ns;

  std::shared_ptr<const v3::PlanarChannelMap> cmap;
  std::shared_ptr<const v3::PlanarTriggerLogic> tlogic;
  std::map<std::string, std::string> upstream;
  if (!LoadV3ChannelMapAndLogic(
          opt.channel_map_path, opt.conditions_db_path, opt.conditions_package_dir,
          opt.candidate_overlays, opt.cli_overrides, opt.bind_file, opt.condition_set,
          opt.detector_model, query_utc_ns, cmap, tlogic, upstream, err)) {
    PrintErrorJson("extract", err);
    return kCalibExitFail;
  }

  auto source = std::make_unique<muon::io::MultiSegmentChunkSource>(
      segments, opt.cfg.source_baseline_run_id_override);

  const muon::calibration::BaselineExtractor extractor(cfg);
  const std::string map_sha =
      upstream.count(v3::PlanarChannelMap::kTypeId) ? upstream[v3::PlanarChannelMap::kTypeId] : "";
  const auto res = extractor.Extract(*source, cmap.get(), true, map_sha);
  if (!res.ok) {
    PrintErrorJson("extract", res.error);
    return kCalibExitFail;
  }

  upstream.erase(v3::PlanarPedestal::kTypeId);
  const std::string eff_detector_model = InferCliDetectorModel(
      opt.detector_model, opt.conditions_db_path,
      !opt.conditions_package_dir.empty()
          ? opt.conditions_package_dir
          : (IsDirectory(opt.channel_map_path) ? opt.channel_map_path : std::string{}),
      cmap.get());

  v3::ConditionDocument ped_doc;
  if (!muon::calibration::ToPlanarPedestalConditionDocument(
          res.snapshot, segments, upstream, eff_detector_model, opt.polarity, ped_doc,
          err)) {
    PrintErrorJson("extract", err);
    return kCalibExitFail;
  }

  const std::string resolved_out_cand =
      opt.out_candidate_db.empty() ? std::string{}
                                   : v3::ResolveConditionsDbFilePath(opt.out_candidate_db, true);
  std::string written_file;
  std::string written_sha;
  if (!muon::calibration::WriteCandidatePedestalDocument(
          ped_doc, primary_out, resolved_out_cand, eff_valid_from_ns, written_file,
          written_sha, err)) {
    PrintErrorJson("extract", err);
    return kCalibExitFail;
  }

  if (!opt.out_csv.empty() && opt.out_csv != primary_out) {
    std::string meta_json, csv_payload;
    if (!muon::calibration::SerializePedestalCalibration(
            res.snapshot, false, meta_json, csv_payload, err) ||
        !WriteStringToFile(opt.out_csv, csv_payload, err)) {
      PrintErrorJson("extract", err);
      return kCalibExitFail;
    }
    if (!opt.out_meta.empty() && !WriteStringToFile(opt.out_meta, meta_json, err)) {
      PrintErrorJson("extract", err);
      return kCalibExitFail;
    }
  } else if (!opt.out_meta.empty()) {
    std::string meta_json, csv_payload;
    if (!muon::calibration::SerializePedestalCalibration(
            res.snapshot, false, meta_json, csv_payload, err) ||
        !WriteStringToFile(opt.out_meta, meta_json, err)) {
      PrintErrorJson("extract", err);
      return kCalibExitFail;
    }
  }

  const nlohmann::json summary{
      {"ok", true},
      {"command", "extract"},
      {"snapshot_id", res.snapshot.meta.snapshot_id},
      {"source_baseline_run_id", res.snapshot.meta.source_baseline_run_id},
      {"hv_state", muon::calibration::ToString(res.snapshot.meta.hv_state)},
      {"regime", muon::calibration::ToString(res.snapshot.meta.regime)},
      {"estimator", muon::calibration::ToString(res.snapshot.meta.estimator)},
      {"decoded_frames", res.preprocess_summary.decoded_frames},
      {"frames_per_adm_min", res.snapshot.meta.frames_per_adm_min},
      {"channel_count", res.snapshot.meta.channel_count},
      {"good_count", res.snapshot.meta.good_count},
      {"unconnected_count", res.snapshot.meta.unconnected_count},
      {"masked_candidate_count", res.snapshot.meta.masked_candidate_count},
      {"possible_open_bond_count", res.snapshot.meta.possible_open_bond_count},
      {"unexpected_unconnected_noise_count",
       res.snapshot.meta.unexpected_unconnected_noise_count},
      {"payload_sha256", written_sha},
      {"segments_processed", segments.size()},
      {"out", written_file},
      {"out_candidate", resolved_out_cand},
      {"quality_grade",
       ped_doc.calibration().has_value() ? ped_doc.calibration()->quality_grade : "PASS"},
  };
  std::cout << summary.dump(2) << "\n";
  return kCalibExitOk;
}

int RunCalibBuildThresholds(const BuildThresholdsCliOptions& opt) {
  muon::calibration::ThresholdBuilderOptions opts = opt.opts;
  std::string err;
  std::string eff_policy_preset = opt.policy_preset;
  if (eff_policy_preset != "field_tbm_4sigma" && eff_policy_preset != "lab_3sigma") {
    PrintErrorJson(
        "build-thresholds",
        "invalid --policy: '" + eff_policy_preset + "' (expected field_tbm_4sigma or lab_3sigma)");
    return kCalibExitUsage;
  }
  if (!opt.convention_str.empty()) {
    if (opt.convention_str != "field_relative" && opt.convention_str != "lab_absolute") {
      PrintErrorJson("build-thresholds",
                     "invalid --convention: '" + opt.convention_str +
                         "' (expected field_relative or lab_absolute)");
      return kCalibExitUsage;
    }
    const std::string implied_policy =
        (opt.convention_str == "lab_absolute") ? "lab_3sigma" : "field_tbm_4sigma";
    if (opt.has_explicit_policy && eff_policy_preset != implied_policy) {
      PrintErrorJson("build-thresholds",
                     "conflicting --policy '" + eff_policy_preset + "' and --convention '" +
                         opt.convention_str + "'");
      return kCalibExitUsage;
    }
    if (!opt.has_explicit_policy) {
      eff_policy_preset = implied_policy;
    }
  }
  const bool explicit_k_sigma = opt.has_k_sigma_override || (opt.k_sigma_override != -1.0);
  if (explicit_k_sigma && (!std::isfinite(opt.k_sigma_override) || opt.k_sigma_override <= 0.0)) {
    PrintErrorJson("build-thresholds", "--k-sigma must be a finite positive number (> 0)");
    return kCalibExitUsage;
  }
  if (!opt.field_relative_mode_str.empty() &&
      !muon::calibration::ParseFieldRelativeMode(opt.field_relative_mode_str,
                                                 opts.field_relative_mode)) {
    PrintErrorJson("build-thresholds",
                   "invalid --field-relative-mode: " + opt.field_relative_mode_str);
    return kCalibExitUsage;
  }
  const std::string primary_out = !opt.out_file.empty() ? opt.out_file : opt.out_csv;
  if (opt.pedestal_path.empty() || primary_out.empty()) {
    PrintErrorJson("build-thresholds", "--pedestal and --output/-o are required");
    return kCalibExitUsage;
  }
  if (!opt.hot_mask_arg.empty() && !ParseHotMaskArg(opt.hot_mask_arg, opts.hot_strip_mask_overlay, err)) {
    PrintErrorJson("build-thresholds", err);
    return kCalibExitUsage;
  }

  muon::calibration::ThresholdPolicyConfig policy =
      (eff_policy_preset == "lab_3sigma")
          ? muon::calibration::MakeDefaultLab3SigmaPolicy()
          : muon::calibration::MakeDefaultFieldTbm4SigmaPolicy();
  if (explicit_k_sigma) {
    policy.k_sigma = opt.k_sigma_override;
  }

  std::string ped_doc_detector_model;
  std::optional<std::int64_t> ped_probed_utc_ns;
  if (EndsWith(opt.pedestal_path, ".cond.ecsv")) {
    v3::ConditionDocument ped_probe;
    std::string perr;
    if (v3::ParseCondEcsvFile(opt.pedestal_path, ped_probe, perr)) {
      if (opt.detector_model.empty()) {
        ped_doc_detector_model = ped_probe.meta().detector_model;
      }
      if (opt.valid_from_utc_ns < 0 && ped_probe.calibration().has_value()) {
        for (const auto& sr : ped_probe.calibration()->inputs.source_runs) {
          const auto ts = ProbeSegmentsEarliestUtcNs(sr.segment_files);
          if (ts.has_value() && (!ped_probed_utc_ns.has_value() || *ts < *ped_probed_utc_ns)) {
            ped_probed_utc_ns = *ts;
          }
        }
      }
    }
  }
  const std::string load_detector_model =
      !opt.detector_model.empty() ? opt.detector_model : ped_doc_detector_model;
  const std::int64_t eff_valid_from_ns =
      (opt.valid_from_utc_ns >= 0) ? opt.valid_from_utc_ns : ped_probed_utc_ns.value_or(0);

  std::shared_ptr<const v3::PlanarChannelMap> cmap;
  std::shared_ptr<const v3::PlanarTriggerLogic> tlogic;
  std::map<std::string, std::string> upstream;
  if (!LoadV3ChannelMapAndLogic(
          opt.channel_map_path, opt.conditions_db_path, opt.conditions_package_dir,
          opt.candidate_overlays, opt.cli_overrides, opt.bind_file, opt.condition_set,
          load_detector_model, eff_valid_from_ns, cmap, tlogic, upstream, err)) {
    PrintErrorJson("build-thresholds", err);
    return kCalibExitFail;
  }

  std::vector<muon::calibration::ChannelPedestalResult> pedestals;
  if (EndsWith(opt.pedestal_path, ".cond.ecsv")) {
    v3::ConditionDocument ped_doc;
    if (!v3::ParseCondEcsvFile(opt.pedestal_path, ped_doc, err)) {
      PrintErrorJson("build-thresholds", err);
      return kCalibExitFail;
    }
    const auto codec = v3::ConditionTypeRegistry::Instance().FindCodec("planar.pedestal");
    v3::CompiledPayloadPtr compiled;
    if (!codec || !codec->Compile(ped_doc, compiled, err)) {
      PrintErrorJson("build-thresholds", err);
      return kCalibExitFail;
    }
    const auto* tbl = static_cast<const v3::PlanarPedestal*>(compiled.get());
    std::uint32_t ped_n_samples = 1U;
    if (ped_doc.calibration().has_value() && !ped_doc.calibration()->diagnostics_json.empty()) {
      const auto dj = nlohmann::json::parse(ped_doc.calibration()->diagnostics_json, nullptr, false);
      if (!dj.is_discarded() && dj.is_object()) {
        const auto frames = dj.value("frames_per_adm_min", 0U);
        if (frames > 0U) {
          ped_n_samples = frames;
        }
      }
    }
    pedestals.reserve(tbl->entries.size());
    for (const auto& pe : tbl->entries) {
      muon::calibration::ChannelPedestalResult r{};
      r.adm = pe.adm;
      r.chip = pe.chip;
      r.ch = pe.ch;
      r.n_samples = ped_n_samples;
      r.fit_mean = pe.mean_adc;
      r.fit_sigma = pe.sigma_adc;
      if (pe.status == "unconnected") {
        r.quality_flag = muon::calibration::ChannelQualityFlag::kUnconnected;
      } else if (pe.status == "dead") {
        r.quality_flag = muon::calibration::ChannelQualityFlag::kDeadStuck;
      } else if (pe.status == "noisy" || pe.status == "masked" ||
                 pe.status == "non_gaussian" || pe.status == "out_of_range" ||
                 pe.status == "underflow") {
        r.quality_flag = muon::calibration::ChannelQualityFlag::kNoisyEmi;
      } else {
        r.quality_flag = muon::calibration::ChannelQualityFlag::kGood;
        r.possible_open_bond = (pe.status == "open_bond");
      }
      pedestals.push_back(r);
    }
    std::string psha;
    if (ped_doc.ComputeParamsCanonicalSha256(psha, err)) {
      upstream["planar.pedestal"] = psha;
      opts.pedestal_calibration_sha256 = psha;
    }
  } else {
    std::string ped_csv_text;
    if (!ReadFileToString(opt.pedestal_path, ped_csv_text, err) ||
        !muon::calibration::LoadPedestalCalibrationFromCsv(ped_csv_text, pedestals, err)) {
      PrintErrorJson("build-thresholds", err);
      return kCalibExitFail;
    }
    opts.pedestal_calibration_sha256 = muon::edm::ComputeSha256Hex(ped_csv_text);
  }

  upstream.erase(v3::PlanarTriggerThreshold::kTypeId);

  const muon::calibration::ThresholdBuilder builder;
  const auto res = builder.Build(pedestals, policy, cmap.get(), opts, tlogic.get());
  if (!res.ok) {
    PrintErrorJson("build-thresholds", res.error);
    return kCalibExitFail;
  }

  const std::string eff_detector_model = InferCliDetectorModel(
      !opt.detector_model.empty()
          ? opt.detector_model
          : ((opt.conditions_db_path.empty() && opt.conditions_package_dir.empty() &&
              opt.channel_map_path.empty())
                 ? ped_doc_detector_model
                 : std::string{}),
      opt.conditions_db_path,
      !opt.conditions_package_dir.empty()
          ? opt.conditions_package_dir
          : (IsDirectory(opt.channel_map_path) ? opt.channel_map_path : std::string{}),
      cmap.get());

  v3::ConditionDocument th_doc;
  if (!muon::calibration::ToPlanarTriggerThresholdConditionDocument(
          res.snapshot, {opt.pedestal_path}, upstream, eff_detector_model, th_doc, err)) {
    PrintErrorJson("build-thresholds", err);
    return kCalibExitFail;
  }

  const std::string resolved_out_cand =
      opt.out_candidate_db.empty() ? std::string{}
                                   : v3::ResolveConditionsDbFilePath(opt.out_candidate_db, true);
  std::string written_file;
  std::string written_sha;
  if (!muon::calibration::WriteCandidateThresholdDocument(
          th_doc, primary_out, resolved_out_cand, eff_valid_from_ns, written_file,
          written_sha, err)) {
    PrintErrorJson("build-thresholds", err);
    return kCalibExitFail;
  }

  if (!opt.daq_th_csv.empty()) {
    std::string daq_csv;
    if (!muon::calibration::ExportDaqWireThresholdCsv(res.snapshot, daq_csv, err) ||
        !WriteStringToFile(opt.daq_th_csv, daq_csv, err)) {
      PrintErrorJson("build-thresholds", err);
      return kCalibExitFail;
    }
  }
  if (!opt.out_meta.empty()) {
    std::string meta_json, csv_payload;
    if (!muon::calibration::SerializeTriggerThresholdConfig(
            res.snapshot, false, meta_json, csv_payload, err) ||
        !WriteStringToFile(opt.out_meta, meta_json, err)) {
      PrintErrorJson("build-thresholds", err);
      return kCalibExitFail;
    }
  }

  const bool passed = res.snapshot.meta.budget_passed;
  const nlohmann::json summary{
      {"ok", passed},
      {"command", "build-thresholds"},
      {"snapshot_id", res.snapshot.meta.snapshot_id},
      {"policy", policy.preset_origin},
      {"k_sigma", policy.k_sigma},
      {"firmware_convention", muon::calibration::ToString(res.snapshot.meta.firmware_convention)},
      {"channel_count", res.snapshot.meta.channel_count},
      {"masked_total_count", res.snapshot.meta.masked_total_count},
      {"budget_passed", passed},
      {"warnings", res.warnings},
      {"budget_failures", res.budget_failures},
      {"payload_sha256", written_sha},
      {"out", written_file},
      {"out_candidate", resolved_out_cand},
      {"daq_th_csv", opt.daq_th_csv},
  };
  std::cout << summary.dump(2) << "\n";
  return passed ? kCalibExitOk : kCalibExitFail;
}

int RunCalibPublishPose(const PublishPoseCliOptions& opt) {
  std::array<double, 3> rot_deg{0.0, 0.0, 0.0};
  std::array<double, 3> origin_m{0.0, 0.0, 0.0};
  std::string err;
  if (!ParseVec3Csv(opt.mount_rotation_csv, rot_deg, err)) {
    PrintErrorJson("publish-pose", "--mount-rotation: " + err);
    return kCalibExitUsage;
  }
  if (!ParseVec3Csv(opt.origin_m_csv, origin_m, err)) {
    PrintErrorJson("publish-pose", "--origin-m: " + err);
    return kCalibExitUsage;
  }
  if (!opt.conditions_db_path.empty() && opt.out_candidate_db.empty()) {
    PrintErrorJson("publish-pose",
                   "refusing direct live DB mutation (--db is strictly read-only); pass --out-candidate and/or --output");
    return kCalibExitUsage;
  }

  v3::RegisterBuiltinConditionTypes();
  std::shared_ptr<const v3::PlanarChannelMap> pose_cmap;
  if (opt.detector_model.empty() &&
      (!opt.conditions_db_path.empty() || !opt.conditions_package_dir.empty())) {
    std::shared_ptr<const v3::PlanarTriggerLogic> pose_logic;
    std::map<std::string, std::string> pose_up;
    std::string lerr;
    (void)LoadV3ChannelMapAndLogic(
        {}, opt.conditions_db_path, opt.conditions_package_dir, {}, {}, {}, "LATEST_RECONCILED",
        {}, opt.valid_from_utc_ns, pose_cmap, pose_logic, pose_up, lerr);
  }
  const std::string eff_detector_model = InferCliDetectorModel(
      opt.detector_model, opt.conditions_db_path, opt.conditions_package_dir, pose_cmap.get());

  constexpr double kPi = 3.14159265358979323846;
  const double r = rot_deg[0] * (kPi / 180.0) * 0.5;
  const double p = rot_deg[1] * (kPi / 180.0) * 0.5;
  const double y = rot_deg[2] * (kPi / 180.0) * 0.5;
  const double cr = std::cos(r), sr = std::sin(r);
  const double cp = std::cos(p), sp = std::sin(p);
  const double cy = std::cos(y), sy = std::sin(y);
  const double qw = cr * cp * cy + sr * sp * sy;
  const double qx = sr * cp * cy - cr * sp * sy;
  const double qy = cr * sp * cy + sr * cp * sy;
  const double qz = cr * cp * sy - sr * sp * cy;

  const nlohmann::json params{
      {"parent_frame_id", "site_metric"},
      {"child_frame_id", "detector_local"},
      {"site_origin_id", eff_detector_model.empty() ? "station" : eff_detector_model},
      {"position_source", opt.source},
      {"t_m", {origin_m[0], origin_m[1], origin_m[2]}},
      {"q_xyzw", {qx, qy, qz, qw}},
      {"cov_6x6", std::vector<double>(36U, 0.0)},
  };

  const std::int64_t commit_now_ns = NowUtcNs();
  v3::ConditionMeta meta{};
  meta.author = opt.author.empty() ? "muon-cli" : opt.author;
  meta.created_utc = FormatUtcRfc3339Z(commit_now_ns);
  meta.detector_model = eff_detector_model.empty() ? "shentie" : eff_detector_model;
  meta.pedigree = "SURVEY";
  meta.label = "station_extrinsics";

  v3::ConditionDocument doc;
  if (!v3::ConditionDocument::FromJsonTreeString(
          "station.extrinsics", "station.extrinsics.v1", std::move(meta), std::nullopt,
          params.dump(), doc, err)) {
    PrintErrorJson("publish-pose", err);
    return kCalibExitFail;
  }
  const auto codec = v3::ConditionTypeRegistry::Instance().FindCodec("station.extrinsics");
  if (!codec || !codec->Validate(doc, err)) {
    PrintErrorJson("publish-pose", "station.extrinsics validation failed: " + err);
    return kCalibExitFail;
  }
  std::string sha256;
  if (!doc.ComputeParamsCanonicalSha256(sha256, err)) {
    PrintErrorJson("publish-pose", err);
    return kCalibExitFail;
  }

  if (!opt.out_file.empty()) {
    std::string toml_text;
    if (!v3::FormatCondToml(doc, toml_text, err) || !WriteStringToFile(opt.out_file, toml_text, err)) {
      PrintErrorJson("publish-pose", err);
      return kCalibExitFail;
    }
  }
  const std::string resolved_out_cand =
      opt.out_candidate_db.empty() ? std::string{}
                                   : v3::ResolveConditionsDbFilePath(opt.out_candidate_db, true);
  if (!resolved_out_cand.empty()) {
    const std::int64_t eff_valid_from_ns =
        (opt.valid_from_utc_ns >= 0) ? opt.valid_from_utc_ns : 0;
    std::unique_ptr<v3::SqliteConditionsStoreV3> writer;
    std::error_code ec;
    if (!std::filesystem::exists(resolved_out_cand, ec)) {
      v3::StationMetaRecord sm{};
      sm.station_id = eff_detector_model.empty() ? "shentie" : eff_detector_model;
      sm.detector_serial = eff_detector_model.empty() ? "shentie" : eff_detector_model;
      sm.db_instance_uuid =
          muon::edm::ComputeSha256Hex(resolved_out_cand + ":" + std::to_string(commit_now_ns))
              .substr(0, 32);
      sm.deployment_tier = "candidate_overlay";
      sm.created_utc_ns = commit_now_ns;
      if (!v3::SqliteConditionsStoreV3::CreateEmptyWriter(resolved_out_cand, sm, writer, err)) {
        PrintErrorJson("publish-pose", err);
        return kCalibExitFail;
      }
    } else if (!v3::SqliteConditionsStoreV3::OpenWriter(resolved_out_cand, writer, err)) {
      PrintErrorJson("publish-pose", err);
      return kCalibExitFail;
    }
    (void)writer->EnsureTypeRegistered(
        codec->Traits(), codec->Traits().schema_json, commit_now_ns, err);
    v3::TimelineRecord tl_on{"station.extrinsics", v3::kTimelineOnline, std::nullopt,
                             "since_stream", "online", commit_now_ns};
    v3::TimelineRecord tl_rec{"station.extrinsics", v3::kTimelineReconciled,
                              std::string(v3::kTimelineOnline), "overlay_bounded", "candidate",
                              commit_now_ns};
    if (!writer->EnsureTimeline(tl_on, err) || !writer->EnsureTimeline(tl_rec, err)) {
      PrintErrorJson("publish-pose", err);
      return kCalibExitFail;
    }
    std::string stored_sha;
    if (!writer->PutPayload(doc, v3::PayloadFormat::kJsonZst, commit_now_ns, stored_sha, err)) {
      PrintErrorJson("publish-pose", err);
      return kCalibExitFail;
    }
    v3::WindowInsertSpec ws{};
    ws.condition_type = "station.extrinsics";
    ws.timeline = v3::kTimelineReconciled;
    ws.valid_from_ns = eff_valid_from_ns;
    ws.is_epoch_promotion = true;
    ws.payload_sha256 = stored_sha;
    ws.clock_quality = v3::ClockQuality::kOfflineAuthored;
    ws.committed_utc_ns = commit_now_ns;
    ws.author = meta.author;
    std::uint64_t oseq = 0U, lseq = 0U;
    if (!writer->InsertWindow(ws, oseq, lseq, err)) {
      PrintErrorJson("publish-pose", err);
      return kCalibExitFail;
    }
    for (const char* set_name :
         {v3::kConditionSetLatestReconciled, v3::kConditionSetLiveOnline}) {
      v3::ConditionSetRecord cs{};
      cs.condition_set = set_name;
      std::string ignore_err;
      (void)writer->GetConditionSet(set_name, cs, ignore_err);
      cs.condition_set = set_name;
      cs.locked = false;
      if (cs.description.empty()) cs.description = "Candidate staged pose overlay";
      if (cs.created_utc_ns == 0) cs.created_utc_ns = commit_now_ns;
      if (cs.author.empty()) cs.author = meta.author;
      cs.members["station.extrinsics"] = v3::kTimelineReconciled;
      if (!writer->UpsertConditionSet(cs, /*lock_now=*/false, err)) {
        PrintErrorJson("publish-pose", err);
        return kCalibExitFail;
      }
    }
  }

  const nlohmann::json out{
      {"ok", true},
      {"command", "publish-pose"},
      {"condition_type", "station.extrinsics"},
      {"payload_sha256", sha256},
      {"out", opt.out_file},
      {"out_candidate", resolved_out_cand},
      {"mount_rotation_deg", rot_deg},
      {"t_m", origin_m},
  };
  std::cout << out.dump(2) << "\n";
  return kCalibExitOk;
}

int RunCalibInspect(const InspectCalibCliOptions& opt) {
  if (opt.input_path.empty()) {
    PrintErrorJson("inspect-calib", "--input is required");
    return kCalibExitUsage;
  }
  v3::RegisterBuiltinConditionTypes();

  std::string err;
  if (EndsWith(opt.input_path, ".cond.ecsv") || EndsWith(opt.input_path, ".cond.toml")) {
    v3::ConditionDocument doc;
    if (!v3::ParseConditionFile(opt.input_path, doc, err)) {
      PrintErrorJson("inspect-calib", err);
      return kCalibExitFail;
    }
    const auto codec = v3::ConditionTypeRegistry::Instance().FindCodec(doc.condition_type());
    const bool valid =
        codec && codec->Validate(doc, err) && v3::ValidateDocumentAgainstEmbeddedSchema(doc, err);
    std::string sha;
    std::string sha_err;
    (void)doc.ComputeParamsCanonicalSha256(sha, sha_err);
    nlohmann::json out{
        {"ok", valid},
        {"command", "inspect-calib"},
        {"condition_type", doc.condition_type()},
        {"schema_id", doc.schema_id()},
        {"params_sha256", sha},
        {"detector_model", doc.meta().detector_model},
        {"pedigree", doc.meta().pedigree},
        {"schema_valid", valid},
    };
    if (doc.repr_kind() == v3::ConditionReprKind::kArrowTable) {
      out["row_count"] = doc.ArrowRowCount();
    }
    if (doc.calibration().has_value()) {
      out["calibration"] = {
          {"solver", doc.calibration()->method.solver},
          {"core_git_sha", doc.calibration()->method.core_git_sha},
          {"quality_grade", doc.calibration()->quality_grade},
          {"upstream_conditions", doc.calibration()->inputs.upstream_conditions},
          {"residual_warnings", doc.calibration()->residual_warnings},
      };
    }
    if (!valid) out["error"] = err;
    std::cout << out.dump(2) << "\n";
    return valid ? kCalibExitOk : kCalibExitFail;
  }

  std::string text;
  if (!ReadFileToString(opt.input_path, text, err)) {
    PrintErrorJson("inspect-calib", err);
    return kCalibExitFail;
  }
  std::vector<muon::calibration::ChannelPedestalResult> pedestals;
  std::string ped_err;
  if (muon::calibration::LoadPedestalCalibrationFromCsv(text, pedestals, ped_err)) {
    const nlohmann::json summary{
        {"ok", true},
        {"command", "inspect-calib"},
        {"kind", "pedestal_calibration_csv"},
        {"channel_count", pedestals.size()},
        {"sha256", muon::edm::ComputeSha256Hex(text)},
    };
    std::cout << summary.dump(2) << "\n";
    return kCalibExitOk;
  }
  std::vector<muon::calibration::ChannelThresholdEntry> entries;
  std::string th_err;
  if (muon::calibration::LoadTriggerThresholdEntriesFromCsv(text, entries, th_err)) {
    const nlohmann::json summary{
        {"ok", true},
        {"command", "inspect-calib"},
        {"kind", "trigger_threshold_config_csv"},
        {"channel_count", entries.size()},
        {"sha256", muon::edm::ComputeSha256Hex(text)},
    };
    std::cout << summary.dump(2) << "\n";
    return kCalibExitOk;
  }
  // 4-column DAQ wire threshold CSV (`adm,chip,ch,wire_threshold`).
  {
    std::istringstream iss(text);
    std::string hdr;
    if (std::getline(iss, hdr)) {
      if (!hdr.empty() && hdr.back() == '\r') hdr.pop_back();
      if (hdr == "adm,chip,ch,wire_threshold") {
        std::size_t row_cnt = 0;
        std::uint32_t masked = 0;
        std::string line;
        while (std::getline(iss, line)) {
          if (line.empty()) continue;
          const auto last_c = line.rfind(',');
          if (last_c == std::string::npos) {
            row_cnt = 0;
            break;
          }
          std::int64_t wt = 0;
          if (!ParseInt64Simple(std::string_view(line).substr(last_c + 1U), wt) || wt < 0) {
            row_cnt = 0;
            break;
          }
          if (wt >= 16384) ++masked;
          ++row_cnt;
        }
        if (row_cnt > 0U) {
          const nlohmann::json summary{
              {"ok", true},
              {"command", "inspect-calib"},
              {"kind", "daq_wire_thresholds_csv"},
              {"channel_count", row_cnt},
              {"masked_count", masked},
              {"sha256", muon::edm::ComputeSha256Hex(text)},
          };
          std::cout << summary.dump(2) << "\n";
          return kCalibExitOk;
        }
      }
    }
  }
  PrintErrorJson("inspect-calib", "unrecognized calibration artifact: " + opt.input_path);
  return kCalibExitFail;
}

}  // namespace muon::cli
