#pragma once

#include <chrono>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "muon/conditions/v3/document.hh"
#include "muon/conditions/v3/inspector_editor.hh"
#include "muon/conditions/v3/provider.hh"
#include "muon/conditions/v3/registry.hh"
#include "muon/conditions/v3/store.hh"
#include "muon/conditions/v3/types.hh"
#include "muon/edm/sha256.hh"

namespace muon::calibration::detail {

inline constexpr std::int64_t kMinValidUtcEpochNs = 946'684'800'000'000'000LL;

inline std::int64_t NowUtcNs() noexcept {
  return static_cast<std::int64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
}

inline std::string CurrentCoreGitSha() {
#ifdef MUON_CORE_GIT_SHA
  const std::string s(MUON_CORE_GIT_SHA);
  return s.empty() ? std::string("unknown") : s;
#else
  return "unknown";
#endif
}

inline std::string FormatUtcRfc3339Z(std::int64_t utc_ns) {
  const std::time_t sec =
      (utc_ns > 0)
          ? static_cast<std::time_t>(utc_ns / 1000000000LL)
          : std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
  std::tm utc_tm{};
  ::gmtime_r(&sec, &utc_tm);
  std::ostringstream oss;
  oss << std::put_time(&utc_tm, "%Y-%m-%dT%H:%M:%SZ");
  return oss.str();
}

inline std::string ComputeFileSha256HexSafe(const std::string& path) {
  std::ifstream ifs(path, std::ios::binary);
  if (!ifs.is_open()) {
    return muon::edm::ComputeSha256Hex(path);
  }
  std::string bytes((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
  return muon::edm::ComputeSha256Hex(bytes);
}

inline muon::conditions::v3::CalibrationCertificate BuildCalibrationCertificate(
    const std::vector<std::string>& source_files,
    std::string_view run_id,
    const std::map<std::string, std::string>& upstream_conditions,
    std::string_view solver,
    const nlohmann::json& solver_params,
    std::string_view quality_grade,
    const std::vector<std::string>& residual_warnings,
    const nlohmann::json& diagnostics) {
  namespace v3 = muon::conditions::v3;
  v3::CalibrationCertificate cert{};
  if (!source_files.empty()) {
    v3::CalibrationSourceRun sr{};
    sr.run_id = run_id.empty() ? std::string("offline-run") : std::string(run_id);
    sr.segment_files = source_files;
    sr.sha256 = ComputeFileSha256HexSafe(source_files.front());
    cert.inputs.source_runs.push_back(std::move(sr));
  }
  for (const auto& [k, v] : upstream_conditions) {
    if (!k.empty() && v.size() == 64U) {
      cert.inputs.upstream_conditions[k] = v;
    }
  }
  cert.method.solver = std::string(solver);
  cert.method.core_git_sha = CurrentCoreGitSha();
  cert.method.solver_params_json =
      solver_params.is_object() ? solver_params.dump() : std::string("{}");
  cert.quality_grade = std::string(quality_grade);
  cert.residual_warnings = residual_warnings;
  cert.diagnostics_json = diagnostics.is_object() ? diagnostics.dump() : std::string("{}");
  return cert;
}

inline bool IsCanonicalDetectorModelName(std::string_view name) noexcept {
  return name == "shentie" || name == "150only" || name == "150fullsys" || name == "nankeda";
}

inline std::string TryExtractDetectorModelFromTomlFile(const std::filesystem::path& file_path) {
  std::error_code ec;
  if (!std::filesystem::is_regular_file(file_path, ec)) {
    return {};
  }
  std::ifstream ifs(file_path, std::ios::binary);
  if (!ifs.is_open()) {
    return {};
  }
  std::string line;
  while (std::getline(ifs, line)) {
    const auto hash = line.find('#');
    if (hash != std::string::npos) {
      line.resize(hash);
    }
    const auto pos = line.find("detector_model");
    if (pos == std::string::npos) continue;
    const auto eq = line.find('=', pos + 14U);
    if (eq == std::string::npos) continue;
    const auto q1 = line.find('"', eq + 1U);
    const auto q2 = (q1 != std::string::npos) ? line.find('"', q1 + 1U) : std::string::npos;
    if (q1 != std::string::npos && q2 != std::string::npos && q2 > q1 + 1U) {
      const std::string val = line.substr(q1 + 1U, q2 - q1 - 1U);
      if (!val.empty()) {
        return val;
      }
    }
  }
  return {};
}

inline std::string TryInferDetectorModelFromPackageDir(const std::string& raw_dir) {
  if (raw_dir.empty()) {
    return {};
  }
  std::filesystem::path pkg_p = std::filesystem::path(raw_dir).lexically_normal();
  if (pkg_p.filename().empty() || pkg_p.filename() == ".") {
    pkg_p = pkg_p.parent_path();
  }
  for (const char* fname :
       {"condition_package.toml", "planar.geometry.cond.toml", "planar.channel_map.cond.ecsv"}) {
    const std::string from_file = TryExtractDetectorModelFromTomlFile(pkg_p / fname);
    if (!from_file.empty()) {
      return from_file;
    }
  }
  const std::string bn = pkg_p.filename().string();
  if (IsCanonicalDetectorModelName(bn)) {
    return bn;
  }
  return {};
}

inline std::string InferDetectorModelFromConditions(
    const muon::conditions::v3::ConditionsBindingConfig& binding,
    const muon::conditions::v3::PlanarEffectiveGeometry* eff_geom,
    const muon::conditions::v3::PlanarChannelMap* cmap) {
  if (binding.package_dir.has_value() && !binding.package_dir->empty()) {
    const std::string m = TryInferDetectorModelFromPackageDir(*binding.package_dir);
    if (!m.empty()) {
      return m;
    }
  }
  if (!binding.spec.defaults.source.empty()) {
    const auto sit = binding.spec.sources.find(binding.spec.defaults.source);
    if (sit != binding.spec.sources.end() && sit->second.kind == "package" &&
        !sit->second.path.empty()) {
      const std::string m = TryInferDetectorModelFromPackageDir(sit->second.path);
      if (!m.empty()) {
        return m;
      }
    }
  }
  for (const auto& [_, src] : binding.spec.sources) {
    if (src.kind == "package" && !src.path.empty()) {
      const std::string m = TryInferDetectorModelFromPackageDir(src.path);
      if (!m.empty()) {
        return m;
      }
    }
  }
  std::string db_serial_fallback;
  const std::string db_cand =
      (binding.db_path.has_value() && !binding.db_path->empty()) ? *binding.db_path : std::string{};
  if (!db_cand.empty()) {
    std::unique_ptr<muon::conditions::v3::SqliteConditionsStoreV3> ro;
    std::string ignore_err;
    if (muon::conditions::v3::SqliteConditionsStoreV3::OpenReadOnly(db_cand, ro, ignore_err) && ro) {
      muon::conditions::v3::StationMetaRecord sm{};
      if (ro->ReadStationMeta(sm, ignore_err) && !sm.detector_serial.empty()) {
        if (IsCanonicalDetectorModelName(sm.detector_serial)) {
          return sm.detector_serial;
        }
        db_serial_fallback = sm.detector_serial;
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
        (eff_geom != nullptr && !eff_geom->chambers.empty())
            ? eff_geom->chambers.size()
            : connected_chambers.size();
    if (n_ch >= 4U) {
      // 150fullsys has 2816 connected channels (3*768 + 512), nankeda has 3072 (4*768).
      return (connected_count >= 2944U) ? "nankeda" : "150fullsys";
    }
    if (n_ch == 3U) {
      // shentie has 1536 connected channels (3*512), 150only has 2304 (3*768).
      return (connected_count >= 2048U) ? "150only" : "shentie";
    }
  } else if (eff_geom != nullptr && eff_geom->chambers.size() >= 4U) {
    return "150fullsys";
  }
  if (!db_serial_fallback.empty()) {
    return db_serial_fallback;
  }
  return "shentie";
}

inline void PopulateUpstreamFromReceipt(
    const muon::conditions::v3::ConditionsReceipt& receipt,
    std::map<std::string, std::string>& out) {
  for (const auto& e : receipt.entries) {
    if (!e.payload_sha256s.empty() && e.payload_sha256s.front().size() == 64U) {
      out[e.condition_type] = e.payload_sha256s.front();
    }
  }
}

inline bool WriteCandidateDocumentAndOverlay(
    const muon::conditions::v3::ConditionDocument& doc,
    const std::string& out_file_or_dir,
    const std::string& out_candidate_overlay_db,
    std::int64_t valid_from_utc_ns,
    const std::string& detector_model,
    std::string& written_file_out,
    std::string& payload_sha256_out,
    std::string& error_out) {
  namespace v3 = muon::conditions::v3;
  v3::RegisterBuiltinConditionTypes();
  error_out.clear();
  written_file_out.clear();

  const auto codec = v3::ConditionTypeRegistry::Instance().FindCodec(doc.condition_type());
  if (!codec) {
    error_out = "no registered v3 codec for condition_type '" + doc.condition_type() + "'";
    return false;
  }
  if (!codec->Validate(doc, error_out)) {
    error_out = "v3 schema validation failed for '" + doc.condition_type() + "': " + error_out;
    return false;
  }
  if (!doc.ComputeParamsCanonicalSha256(payload_sha256_out, error_out)) {
    return false;
  }

  if (!out_file_or_dir.empty()) {
    std::error_code ec;
    const std::filesystem::path p(out_file_or_dir);
    std::filesystem::path target = p;
    const bool is_tbl = (doc.repr_kind() == v3::ConditionReprKind::kArrowTable);
    if (std::filesystem::is_directory(p, ec) ||
        (!p.has_extension() && out_file_or_dir.back() == '/')) {
      std::filesystem::create_directories(p, ec);
      target = p / (doc.condition_type() + (is_tbl ? ".cond.ecsv" : ".cond.toml"));
    } else if (!p.parent_path().empty()) {
      std::filesystem::create_directories(p.parent_path(), ec);
    }
    std::string text;
    const bool ok = is_tbl ? v3::FormatCondEcsv(doc, text, error_out)
                           : v3::FormatCondToml(doc, text, error_out);
    if (!ok) {
      return false;
    }
    std::ofstream ofs(target, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
      error_out = "failed opening candidate file for write: " + target.string();
      return false;
    }
    ofs.write(text.data(), static_cast<std::streamsize>(text.size()));
    ofs.flush();
    if (!ofs.good()) {
      error_out = "failed writing candidate file: " + target.string();
      return false;
    }
    written_file_out = target.string();
  }

  if (!out_candidate_overlay_db.empty()) {
    std::error_code ec;
    const std::string resolved_overlay_db =
        v3::ResolveConditionsDbFilePath(out_candidate_overlay_db, true);
    const std::int64_t commit_now_ns = NowUtcNs();
    const std::int64_t eff_valid_from_ns = (valid_from_utc_ns >= 0) ? valid_from_utc_ns : 0;
    std::unique_ptr<v3::SqliteConditionsStoreV3> writer;
    if (!std::filesystem::exists(resolved_overlay_db, ec)) {
      v3::StationMetaRecord sm{};
      sm.station_id = detector_model.empty() ? "shentie" : detector_model;
      sm.db_instance_uuid =
          muon::edm::ComputeSha256Hex(resolved_overlay_db + ":" + std::to_string(commit_now_ns))
              .substr(0, 32);
      sm.detector_serial = detector_model.empty() ? "shentie" : detector_model;
      sm.deployment_tier = "candidate_overlay";
      sm.created_utc_ns = commit_now_ns;
      if (!v3::SqliteConditionsStoreV3::CreateEmptyWriter(
              resolved_overlay_db, sm, writer, error_out)) {
        return false;
      }
    } else {
      if (!v3::SqliteConditionsStoreV3::OpenWriter(
              resolved_overlay_db, writer, error_out)) {
        return false;
      }
    }
    const std::string author =
        doc.meta().author.empty() ? std::string("muon-calibration") : doc.meta().author;
    if (!writer->EnsureTypeRegistered(codec->Traits(), codec->Traits().schema_json, commit_now_ns,
                                      error_out)) {
      return false;
    }
    v3::TimelineRecord tl_online{};
    tl_online.condition_type = doc.condition_type();
    tl_online.timeline = v3::kTimelineOnline;
    tl_online.parent_timeline = std::nullopt;
    tl_online.timeline_policy = "since_stream";
    tl_online.description = "Online baseline";
    tl_online.created_utc_ns = commit_now_ns;
    if (!writer->EnsureTimeline(tl_online, error_out)) {
      return false;
    }
    v3::TimelineRecord tl{};
    tl.condition_type = doc.condition_type();
    tl.timeline = v3::kTimelineReconciled;
    tl.parent_timeline = std::string(v3::kTimelineOnline);
    tl.timeline_policy = "overlay_bounded";
    tl.description = "Candidate calibration overlay";
    tl.created_utc_ns = commit_now_ns;
    if (!writer->EnsureTimeline(tl, error_out)) {
      return false;
    }
    const v3::PayloadFormat fmt =
        (doc.repr_kind() == v3::ConditionReprKind::kArrowTable)
            ? v3::PayloadFormat::kArrowZst
            : v3::PayloadFormat::kJsonZst;
    std::string stored_sha;
    if (!writer->PutPayload(doc, fmt, commit_now_ns, stored_sha, error_out)) {
      return false;
    }
    std::string calib_json = "{}";
    if (!doc.ExportCalibrationJsonString(calib_json, error_out)) {
      calib_json = "{}";
    }
    v3::WindowInsertSpec ws{};
    ws.condition_type = doc.condition_type();
    ws.timeline = v3::kTimelineReconciled;
    ws.valid_from_ns = eff_valid_from_ns;
    ws.valid_to_ns = std::nullopt;
    ws.is_epoch_promotion = true;
    ws.epoch_id = 1U;
    ws.payload_sha256 = stored_sha;
    ws.clock_quality = v3::ClockQuality::kOfflineAuthored;
    ws.committed_utc_ns = commit_now_ns;
    ws.author = author;
    ws.calibration_json = std::move(calib_json);
    std::uint64_t oseq = 0U;
    std::uint64_t lseq = 0U;
    if (!writer->InsertWindow(ws, oseq, lseq, error_out)) {
      return false;
    }
    for (const char* set_name :
         {v3::kConditionSetLatestReconciled, v3::kConditionSetLiveOnline}) {
      v3::ConditionSetRecord cs{};
      cs.condition_set = set_name;
      std::string ignore_err;
      (void)writer->GetConditionSet(set_name, cs, ignore_err);
      cs.condition_set = set_name;
      cs.locked = false;
      if (cs.description.empty()) cs.description = "Candidate staged calibration overlay";
      if (cs.created_utc_ns == 0) cs.created_utc_ns = commit_now_ns;
      if (cs.author.empty()) cs.author = author;
      cs.members[doc.condition_type()] = v3::kTimelineReconciled;
      if (!writer->UpsertConditionSet(cs, /*lock_now=*/false, error_out)) {
        return false;
      }
    }
  }
  return true;
}

inline bool OverlayPrefersLatestReconciled(const std::string& ovl_path) {
  namespace v3 = muon::conditions::v3;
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

}  // namespace muon::calibration::detail
