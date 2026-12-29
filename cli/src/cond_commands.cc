#include "cond_commands.hh"
#include "relocatable_paths.hh"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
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
#include "muon/conditions/v3/inspector_editor.hh"
#include "muon/conditions/v3/provider.hh"
#include "muon/conditions/v3/registry.hh"
#include "muon/conditions/v3/store.hh"
#include "muon/conditions/v3/types.hh"
#include "muon/io/mcap_io.hh"

namespace muon::cli {
namespace {

namespace v3 = muon::conditions::v3;

std::int64_t NowUtcNs() {
  return static_cast<std::int64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
}

bool ParseTimeSpecNs(std::string_view spec, std::int64_t& out_ns, std::string& error_out) {
  if (spec.empty() || spec == "now") {
    out_ns = NowUtcNs();
    return true;
  }
  if (spec == "inf") {
    out_ns = v3::kOpenEndedValidToNs;
    return true;
  }
  // Try integer nanoseconds.
  bool all_digits = true;
  for (std::size_t i = 0; i < spec.size(); ++i) {
    if (i == 0U && spec[i] == '-') continue;
    if (spec[i] < '0' || spec[i] > '9') {
      all_digits = false;
      break;
    }
  }
  if (all_digits) {
    try {
      out_ns = std::stoll(std::string(spec));
      return true;
    } catch (...) {
    }
  }
  // Parse RFC 3339 YYYY-MM-DDTHH:MM:SSZ (with optional fractional seconds).
  if (spec.size() >= 20U && spec[4] == '-' && spec[7] == '-' &&
      (spec[10] == 'T' || spec[10] == 't') && spec[13] == ':' && spec[16] == ':' &&
      (spec.back() == 'Z' || spec.back() == 'z')) {
    int yr = 0, mo = 0, dy = 0, hh = 0, mm = 0, ss = 0;
    if (std::sscanf(std::string(spec.substr(0, 19)).c_str(),
                    "%4d-%2d-%2d%*c%2d:%2d:%2d",
                    &yr, &mo, &dy, &hh, &mm, &ss) == 6) {
      std::tm tm_val{};
      tm_val.tm_year = yr - 1900;
      tm_val.tm_mon = mo - 1;
      tm_val.tm_mday = dy;
      tm_val.tm_hour = hh;
      tm_val.tm_min = mm;
      tm_val.tm_sec = ss;
      const std::time_t epoch_s = ::timegm(&tm_val);
      if (epoch_s >= 0) {
        std::int64_t sub_ns = 0;
        if (spec.size() > 20U && spec[19] == '.') {
          std::string frac(spec.substr(20, spec.size() - 21U));
          while (frac.size() < 9U) frac.push_back('0');
          if (frac.size() > 9U) frac.resize(9U);
          try {
            sub_ns = std::stoll(frac);
          } catch (...) {
            sub_ns = 0;
          }
        }
        out_ns = static_cast<std::int64_t>(epoch_s) * 1000000000LL + sub_ns;
        return true;
      }
    }
  }
  error_out = "invalid timestamp '" + std::string(spec) +
              "' (expected integer UTC ns, RFC 3339 '...Z', or 'now')";
  return false;
}

bool ReadTextFile(const std::string& path, std::string& out, std::string& error_out) {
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

nlohmann::json WindowToJson(const v3::EffectiveWindow& w) {
  nlohmann::json j{
      {"condition_type", w.condition_type},
      {"timeline", w.timeline},
      {"payload_sha256", w.payload_sha256},
      {"schema_id", w.schema_id},
      {"origin_db_uuid", w.origin_db_uuid},
      {"origin_seq", w.origin_seq},
      {"logical_seq", w.logical_seq},
      {"epoch_id", w.epoch_id},
      {"from_ns", w.from_ns},
      {"to_ns", w.to_ns},
      {"raw_valid_from_ns", w.raw_valid_from_ns},
      {"is_epoch_promotion", w.is_epoch_promotion},
      {"clock_quality", w.clock_quality},
      {"pedigree", w.pedigree},
      {"author", w.author},
  };
  if (w.raw_valid_to_ns.has_value()) j["raw_valid_to_ns"] = *w.raw_valid_to_ns;
  if (!w.source_run_id.empty()) j["source_run_id"] = w.source_run_id;
  if (!w.campaign_id.empty()) j["campaign_id"] = w.campaign_id;
  return j;
}

nlohmann::json DiffResultToJson(const v3::ConditionDiffResult& d) {
  nlohmann::json rows = nlohmann::json::array();
  for (const auto& r : d.rows) {
    nlohmann::json rj{
        {"key", r.key},
        {"field", r.field},
        {"lhs_value", r.lhs_value},
        {"rhs_value", r.rhs_value},
    };
    if (r.has_delta_numeric) rj["delta_numeric"] = r.delta_numeric;
    rows.push_back(std::move(rj));
  }
  nlohmann::json out{
      {"condition_type", d.condition_type},
      {"lhs_sha256", d.lhs_sha256},
      {"rhs_sha256", d.rhs_sha256},
      {"total_changes", d.total_changes},
      {"truncated", d.truncated},
      {"rows", std::move(rows)},
  };
  try {
    out["summary"] = nlohmann::json::parse(d.summary_json);
  } catch (...) {
    out["summary"] = d.summary_json;
  }
  try {
    out["calibration_diff"] = nlohmann::json::parse(d.calibration_diff_json);
  } catch (...) {
    out["calibration_diff"] = d.calibration_diff_json;
  }
  return out;
}

bool EndsWith(std::string_view s, std::string_view suf) {
  return s.size() >= suf.size() && s.substr(s.size() - suf.size()) == suf;
}

}  // namespace

void RegisterConditionsSubcommands(CLI::App& parent_app) {
  v3::RegisterBuiltinConditionTypes();

  auto* cmd_cond = parent_app.add_subcommand(
      "conditions", "Manage SQLite v3 conditions stores (init, inspect, diff, checkout, plan, apply-overlay, promote, pack)");
  cmd_cond->require_subcommand(1);

  // 1. conditions init
  struct InitOpts {
    std::string db_path;
    std::string package_dir;
    std::string station_id{"station-01"};
    std::string author{"muon-cli"};
    std::string tier{"standalone"};
  };
  auto init_o = std::make_shared<InitOpts>();
  auto* sub_init = cmd_cond->add_subcommand("init", "Seed a Day-0 v3 SQLite conditions store from a conditions package");
  sub_init->add_option("--db", init_o->db_path, "Target v3 SQLite DB path")->required();
  sub_init->add_option("--conditions-package", init_o->package_dir, "Seed conditions package directory")
      ->required();
  sub_init->add_option("--station-id", init_o->station_id, "Station identifier");
  sub_init->add_option("--author", init_o->author, "Author name");
  sub_init->add_option(
      "--tier", init_o->tier,
      "Deployment tier (standalone|appliance|fleet_edge|fleet_center|candidate_overlay|portable_bundle)");
  sub_init->callback([init_o]() {
    std::string err;
    std::string eff_pkg = init_o->package_dir;
    if (!std::filesystem::is_directory(eff_pkg)) {
      const std::string resolved_pkg = ResolveConditionsPackagePath(eff_pkg);
      if (!resolved_pkg.empty()) eff_pkg = resolved_pkg;
    }
    const std::string resolved_db = v3::ResolveConditionsDbFilePath(init_o->db_path, true);
    if (!v3::ConditionsEditor::InitStore(
            resolved_db, eff_pkg, init_o->station_id, init_o->author, err,
            init_o->tier)) {
      std::cerr << "conditions init error: " << err << "\n";
      std::exit(1);
    }
    const nlohmann::json j{
        {"ok", true},
        {"command", "conditions init"},
        {"db", resolved_db},
        {"conditions_package", eff_pkg},
        {"station_id", init_o->station_id},
        {"tier", init_o->tier},
    };
    std::cout << j.dump(2) << "\n";
  });

  // 2. conditions inspect
  struct InspectOpts {
    std::string db_path;
    std::vector<std::string> overlays;
    std::string bind_file;
    std::string condition_set{v3::kConditionSetLatestReconciled};
    std::string eval_mode{"step_hold"};
    double pre_iov_grace_s{0.0};
    bool allow_synthetic{false};
    std::vector<std::string> overrides;
    std::string at_utc{"now"};
    std::string from_utc{"0"};
    std::string to_utc{"inf"};
    bool timeline{false};
    bool log{false};
    bool explain{false};
    std::vector<std::string> types;
  };
  auto insp_o = std::make_shared<InspectOpts>();
  auto* sub_insp = cmd_cond->add_subcommand(
      "inspect", "Read-only inspection: metadata, --timeline swimlanes, --log promotions, --explain at UTC");
  sub_insp->add_option("--db", insp_o->db_path, "Conditions SQLite DB path (opened READONLY)");
  sub_insp->add_option("--overlay", insp_o->overlays, "Candidate overlay SQLite DB (repeatable)");
  sub_insp->add_option("--bind", insp_o->bind_file, "Optional conditions binding TOML");
  CLI::Option* opt_insp_set =
      sub_insp->add_option("--condition-set", insp_o->condition_set, "Condition set or timeline");
  CLI::Option* opt_insp_eval =
      sub_insp->add_option("--eval-mode", insp_o->eval_mode, "step_hold | bracketed_interp")
          ->check(CLI::IsMember({"step_hold", "bracketed_interp"}));
  sub_insp->add_option("--pre-iov-grace-s", insp_o->pre_iov_grace_s, "Pre-IOV forward clamp grace (s)");
  sub_insp->add_flag("--allow-synthetic-defaults", insp_o->allow_synthetic,
                     "Allow synthetic defaults for missing condition types");
  sub_insp->add_option("--override", insp_o->overrides, "Ephemeral override <type>=<file_or_inline>");
  sub_insp->add_option("--at-utc", insp_o->at_utc, "Target UTC timestamp (RFC 3339 'Z', ns, or 'now')");
  sub_insp->add_option("--from-utc", insp_o->from_utc, "Range start UTC");
  sub_insp->add_option("--to-utc", insp_o->to_utc, "Range end UTC");
  sub_insp->add_flag("--timeline", insp_o->timeline, "Print effective swimlane spans");
  sub_insp->add_flag("--log", insp_o->log, "Print promotion audit history");
  sub_insp->add_flag("--explain", insp_o->explain, "Explain resolution receipt at --at-utc");
  sub_insp->add_option("--type", insp_o->types, "Filter condition types (repeatable)");
  sub_insp->callback([insp_o, opt_insp_set, opt_insp_eval]() {
    std::string err;
    v3::ConditionsBindingConfig cfg{};
    if (!insp_o->bind_file.empty()) {
      if (!v3::ParseConditionsBindingTomlFile(insp_o->bind_file, cfg, err)) {
        std::cerr << "conditions inspect bind error: " << err << "\n";
        std::exit(1);
      }
    }
    if (!insp_o->db_path.empty()) {
      cfg.db_path = EndsWith(insp_o->db_path, ".mcap")
                        ? insp_o->db_path
                        : v3::ResolveConditionsDbFilePath(insp_o->db_path, false);
      cfg.package_dir.reset();
    }
    if (!insp_o->overlays.empty()) {
      for (const auto& ov : insp_o->overlays) {
        cfg.candidate_overlay_paths.push_back(v3::ResolveConditionsDbFilePath(ov, false));
      }
    }
    for (auto& kv : cfg.spec.sources) {
      if (kv.second.kind == "db" && !kv.second.path.empty()) {
        kv.second.path = v3::ResolveConditionsDbFilePath(kv.second.path, false);
      }
    }
    cfg.cli_overrides = insp_o->overrides;
    if (opt_insp_set->count() > 0U || cfg.spec.defaults.condition_set.empty()) {
      cfg.spec.defaults.condition_set = insp_o->condition_set;
    }
    if (opt_insp_eval->count() > 0U) {
      v3::ConditionsEvalMode em = v3::ConditionsEvalMode::kStepHold;
      if (!v3::ParseConditionsEvalMode(insp_o->eval_mode, em)) {
        std::cerr << "conditions inspect invalid --eval-mode: " << insp_o->eval_mode << "\n";
        std::exit(1);
      }
      cfg.spec.defaults.eval_mode = em;
    }
    if (insp_o->allow_synthetic) {
      cfg.spec.defaults.missing_policy = v3::MissingPolicy::kAllowSyntheticDefaults;
    }

    auto open_pkg_mem = [&](const std::string& pkg_dir,
                            std::shared_ptr<const v3::IConditionsStore>& out_store,
                            std::string& oerr) -> bool {
      std::vector<v3::ConditionDocument> docs;
      if (!v3::BaselineGenerator::ExpandPlanarPackage(pkg_dir, docs, oerr)) return false;
      v3::StationMetaRecord sm{};
      sm.station_id = cfg.station_id.empty() ? "package_station" : cfg.station_id;
      sm.db_instance_uuid = "00000000-0000-4000-8000-000000000001";
      sm.deployment_tier = "standalone";
      sm.created_utc_ns = 1;
      std::unique_ptr<v3::SqliteConditionsStoreV3> w;
      if (!v3::SqliteConditionsStoreV3::CreateInMemoryWriter(sm, w, oerr)) return false;
      v3::ConditionSetRecord cs_live{};
      cs_live.condition_set = v3::kConditionSetLiveOnline;
      cs_live.created_utc_ns = 1;
      cs_live.author = "package";
      v3::ConditionSetRecord cs_rec{};
      cs_rec.condition_set = v3::kConditionSetLatestReconciled;
      cs_rec.created_utc_ns = 1;
      cs_rec.author = "package";
      for (const auto& doc : docs) {
        const auto codec = v3::ConditionTypeRegistry::Instance().FindCodec(doc.condition_type());
        if (!codec) {
          oerr = "package contains unregistered condition_type '" + doc.condition_type() + "'";
          return false;
        }
        if (!w->EnsureTypeRegistered(codec->Traits(), codec->Traits().schema_json, 1, oerr)) {
          return false;
        }
        v3::TimelineRecord tl{};
        tl.condition_type = doc.condition_type();
        tl.timeline = v3::kTimelineOnline;
        tl.timeline_policy = "since_stream";
        tl.created_utc_ns = 1;
        if (!w->EnsureTimeline(tl, oerr)) return false;
        const v3::PayloadFormat fmt = (doc.repr_kind() == v3::ConditionReprKind::kArrowTable)
                                          ? v3::PayloadFormat::kArrowZst
                                          : v3::PayloadFormat::kJsonZst;
        std::string sha;
        if (!w->PutPayload(doc, fmt, 1, sha, oerr)) return false;
        v3::WindowInsertSpec ws{};
        ws.condition_type = doc.condition_type();
        ws.timeline = v3::kTimelineOnline;
        ws.valid_from_ns = 0;
        ws.is_epoch_promotion = true;
        ws.epoch_id = 1U;
        ws.payload_sha256 = sha;
        ws.clock_quality = v3::ClockQuality::kOfflineAuthored;
        ws.committed_utc_ns = 1;
        ws.author = "package";
        std::uint64_t os = 0, ls = 0;
        if (!w->InsertWindow(ws, os, ls, oerr)) return false;
        cs_live.members[doc.condition_type()] = v3::kTimelineOnline;
        cs_rec.members[doc.condition_type()] = v3::kTimelineOnline;
      }
      if (!w->UpsertConditionSet(cs_live, false, oerr) ||
          !w->UpsertConditionSet(cs_rec, false, oerr)) {
        return false;
      }
      out_store = std::shared_ptr<const v3::IConditionsStore>(std::move(w));
      return true;
    };

    std::shared_ptr<const v3::IConditionsStore> base;
    if (cfg.db_path.has_value() && !cfg.db_path->empty()) {
      std::unique_ptr<v3::SqliteConditionsStoreV3> raw_base;
      if (EndsWith(*cfg.db_path, ".mcap")) {
        std::string zst_bytes;
        if (!muon::io::ExtractMcapConditionsBundleZstd(*cfg.db_path, zst_bytes, err) ||
            !v3::SqliteConditionsStoreV3::OpenInMemoryFromZstd(zst_bytes, raw_base, err)) {
          std::cerr << "conditions inspect error: " << err << "\n";
          std::exit(1);
        }
        cfg.mcap_bundle_zstd_bytes = std::move(zst_bytes);
        cfg.db_path.reset();
      } else if (!v3::SqliteConditionsStoreV3::OpenReadOnly(*cfg.db_path, raw_base, err)) {
        std::cerr << "conditions inspect error: " << err << "\n";
        std::exit(1);
      }
      base = std::shared_ptr<const v3::IConditionsStore>(std::move(raw_base));
    }

    std::map<std::string, std::shared_ptr<const v3::IConditionsStore>> source_stores;
    auto is_eff_default = [&](const std::string& alias) -> bool {
      if (!cfg.spec.defaults.source.empty()) return alias == cfg.spec.defaults.source;
      return cfg.spec.sources.size() <= 1U && alias == "base";
    };
    for (const auto& kv : cfg.spec.sources) {
      const auto& src = kv.second;
      const bool matches_explicit_base =
          src.path.empty() ||
          (cfg.db_path.has_value() && !cfg.db_path->empty() && src.path == *cfg.db_path);
      if (base != nullptr && is_eff_default(src.alias) && matches_explicit_base) {
        source_stores[src.alias] = base;
        continue;
      }
      std::shared_ptr<const v3::IConditionsStore> s;
      if (src.kind == "db") {
        std::unique_ptr<v3::SqliteConditionsStoreV3> rs;
        if (!v3::SqliteConditionsStoreV3::OpenReadOnly(src.path, rs, err)) {
          std::cerr << "conditions inspect source error: " << err << "\n";
          std::exit(1);
        }
        s = std::shared_ptr<const v3::IConditionsStore>(std::move(rs));
        source_stores[src.alias] = s;
      } else if (src.kind == "package") {
        if (!open_pkg_mem(src.path, s, err)) {
          std::cerr << "conditions inspect source package error: " << err << "\n";
          std::exit(1);
        }
        source_stores[src.alias] = s;
      }
      if (!base && (cfg.spec.defaults.source == src.alias ||
                    (cfg.spec.defaults.source.empty() && cfg.spec.sources.size() == 1U))) {
        base = s;
      }
    }
    if (!base && !cfg.spec.defaults.source.empty()) {
      const auto sit = source_stores.find(cfg.spec.defaults.source);
      if (sit != source_stores.end()) {
        base = sit->second;
      } else if (!insp_o->explain) {
        const auto sdef = cfg.spec.sources.find(cfg.spec.defaults.source);
        if (sdef != cfg.spec.sources.end() && sdef->second.kind == "file") {
          std::cerr << "conditions inspect error: defaults.source '" << cfg.spec.defaults.source
                    << "' cannot be a 'file' source\n";
          std::exit(1);
        }
      }
    }

    std::map<std::string, std::string> file_overrides = cfg.spec.overrides;
    for (const auto& kv : cfg.spec.bindings) {
      if (!kv.second.file.empty()) {
        file_overrides[kv.first] = kv.second.file;
      } else if (!kv.second.source_alias.empty()) {
        const auto sit = cfg.spec.sources.find(kv.second.source_alias);
        if (sit != cfg.spec.sources.end() && sit->second.kind == "file") {
          file_overrides[kv.first] = sit->second.path;
        }
      }
    }
    for (const auto& cli : cfg.cli_overrides) {
      const std::size_t eq = cli.find('=');
      if (eq == std::string::npos || eq == 0U || eq + 1U >= cli.size()) {
        std::cerr << "conditions inspect override error: expected <type>=<file_or_inline>, got '"
                  << cli << "'\n";
        std::exit(1);
      }
      file_overrides[cli.substr(0U, eq)] = cli.substr(eq + 1U);
    }

    if (!insp_o->explain && base == nullptr && source_stores.empty() &&
        file_overrides.empty()) {
      std::cerr << "conditions inspect requires --db or --bind with at least one source\n";
      std::exit(2);
    }

    std::vector<std::shared_ptr<const v3::IConditionsStore>> overlays;
    overlays.reserve(cfg.candidate_overlay_paths.size());
    for (const auto& ovl_path : cfg.candidate_overlay_paths) {
      if (ovl_path.empty()) continue;
      std::unique_ptr<v3::SqliteConditionsStoreV3> raw_ovl;
      if (!v3::SqliteConditionsStoreV3::OpenReadOnly(ovl_path, raw_ovl, err)) {
        std::cerr << "conditions inspect overlay error: " << err << "\n";
        std::exit(1);
      }
      overlays.emplace_back(std::shared_ptr<const v3::IConditionsStore>(std::move(raw_ovl)));
    }
    const v3::ConditionsInspector inspector(base);

    if (insp_o->explain) {
      std::int64_t at_ns = 0;
      if (!ParseTimeSpecNs(insp_o->at_utc, at_ns, err)) {
        std::cerr << "conditions inspect error: " << err << "\n";
        std::exit(1);
      }
      v3::ConditionsReceipt receipt{};
      if (!inspector.ExplainAt(cfg, at_ns, receipt, err, insp_o->pre_iov_grace_s)) {
        std::cerr << "conditions inspect --explain error: " << err << "\n";
        std::exit(1);
      }
      nlohmann::json entries = nlohmann::json::array();
      for (const auto& e : receipt.entries) {
        nlohmann::json ej{
            {"condition_type", e.condition_type},
            {"authority_status", v3::ToString(e.authority_status)},
            {"source_kind", e.source_kind},
            {"source_target", e.source_target},
            {"condition_set_or_timeline", e.condition_set_or_timeline},
            {"eval_mode", v3::ToString(e.eval_mode)},
            {"window_count", e.window_count},
            {"payload_sha256s", e.payload_sha256s},
        };
        if (e.active_window.has_value()) ej["active_window"] = WindowToJson(*e.active_window);
        if (e.overridden_store_window.has_value()) {
          ej["overridden_store_window"] = WindowToJson(*e.overridden_store_window);
        }
        entries.push_back(std::move(ej));
      }
      const nlohmann::json out{
          {"ok", true},
          {"command", "conditions inspect --explain"},
          {"query_utc_ns", receipt.query_utc_ns},
          {"pre_iov_clamp_status", v3::ToString(receipt.pre_iov_clamp_status)},
          {"reproducible_grade", receipt.reproducible_grade},
          {"warnings", receipt.warnings},
          {"entries", std::move(entries)},
      };
      std::cout << out.dump(2) << "\n";
      return;
    }

    if (insp_o->timeline) {
      std::int64_t from_ns = 0, to_ns = v3::kOpenEndedValidToNs;
      if (!ParseTimeSpecNs(insp_o->from_utc, from_ns, err) ||
          !ParseTimeSpecNs(insp_o->to_utc, to_ns, err)) {
        std::cerr << "conditions inspect error: " << err << "\n";
        std::exit(1);
      }

      auto resolve_store_for_type =
          [&](const std::string& ctype,
              std::shared_ptr<const v3::IConditionsStore>& out_s) -> bool {
        const auto bit = cfg.spec.bindings.find(ctype);
        const std::string src_alias =
            (bit != cfg.spec.bindings.end() && !bit->second.source_alias.empty())
                ? bit->second.source_alias
                : cfg.spec.defaults.source;
        if (src_alias.empty()) {
          out_s = base;
          return out_s != nullptr;
        }
        const auto sit = source_stores.find(src_alias);
        if (sit != source_stores.end() && sit->second) {
          out_s = sit->second;
          return true;
        }
        if (src_alias == "base" && base != nullptr && cfg.spec.sources.empty()) {
          out_s = base;
          return true;
        }
        err = "unknown source alias '" + src_alias + "' for condition_type '" + ctype + "'";
        return false;
      };

      std::vector<std::string> types = insp_o->types;
      if (types.empty()) {
        std::set<std::string> tset;
        auto add_store_types = [&](const std::shared_ptr<const v3::IConditionsStore>& st) {
          if (!st) return;
          std::vector<v3::ConditionTypeTraits> reg;
          if (st->ListRegisteredTypes(reg, err)) {
            for (const auto& t : reg) tset.insert(t.condition_type);
          }
        };
        add_store_types(base);
        for (const auto& kv : source_stores) {
          add_store_types(kv.second);
        }
        for (const auto& kv : cfg.spec.bindings) {
          tset.insert(kv.first);
        }
        for (const auto& kv : file_overrides) {
          tset.insert(kv.first);
        }
        for (const auto& ovl : overlays) {
          if (!ovl) continue;
          std::vector<v3::ConditionTypeTraits> reg;
          if (ovl->ListRegisteredTypes(reg, err)) {
            for (const auto& t : reg) {
              std::vector<v3::TimelineRecord> tls;
              std::string ierr;
              if (ovl->ListTimelines(t.condition_type, tls, ierr) && !tls.empty()) {
                tset.insert(t.condition_type);
              }
            }
          }
        }
        types.assign(tset.begin(), tset.end());
      }

      std::vector<v3::SwimlaneSeries> series;
      for (const auto& ctype : types) {
        if (const auto fo = file_overrides.find(ctype); fo != file_overrides.end()) {
          std::string trimmed = fo->second;
          auto ltrim = [](std::string& s) {
            while (!s.empty() &&
                   (s.front() == ' ' || s.front() == '\t' || s.front() == '\n' ||
                    s.front() == '\r')) {
              s.erase(s.begin());
            }
          };
          ltrim(trimmed);
          if (trimmed.rfind("inline:", 0) == 0) {
            trimmed.erase(0, 7);
            ltrim(trimmed);
          }
          v3::ConditionDocument doc;
          bool parsed_ok = false;
          if (!trimmed.empty() && trimmed.front() == '{') {
            try {
              const auto j = nlohmann::json::parse(trimmed);
              if (j.contains("format") && j.contains("params")) {
                parsed_ok = v3::ConditionDocument::FromEnvelopeJsonString(trimmed, doc, err);
              } else {
                v3::ConditionMeta meta{};
                meta.author = "cli_override";
                meta.created_utc = "2026-01-01T00:00:00Z";
                meta.detector_model = "override";
                meta.pedigree = "SYNTHETIC";
                parsed_ok = v3::ConditionDocument::FromJsonTreeString(
                    ctype, ctype + ".v1", std::move(meta), std::nullopt, trimmed, doc, err);
              }
            } catch (const std::exception& ex) {
              err = std::string("inline override JSON parse error: ") + ex.what();
              parsed_ok = false;
            }
          } else {
            parsed_ok = v3::ParseConditionFile(trimmed, doc, err);
          }
          if (!parsed_ok) {
            std::cerr << "conditions inspect --timeline file error for '" << ctype
                      << "': " << err << "\n";
            std::exit(1);
          }
          if (doc.condition_type() != ctype) {
            std::cerr << "conditions inspect --timeline file condition_type mismatch for '"
                      << ctype << "': got '" << doc.condition_type() << "'\n";
            std::exit(1);
          }
          if (const auto codec = v3::ConditionTypeRegistry::Instance().FindCodec(ctype)) {
            if (!codec->Validate(doc, err)) {
              std::cerr << "conditions inspect --timeline file validation failed for '" << ctype
                        << "': " << err << "\n";
              std::exit(1);
            }
          }
          std::string sha;
          if (!doc.ComputeParamsCanonicalSha256(sha, err)) {
            std::cerr << "conditions inspect --timeline sha error for '" << ctype
                      << "': " << err << "\n";
            std::exit(1);
          }
          v3::SwimlaneSeries ss{};
          ss.condition_type = ctype;
          v3::SwimlaneSpan sp{};
          sp.timeline = "ephemeral_override";
          sp.valid_from_ns = from_ns;
          sp.valid_to_ns = to_ns;
          sp.payload_sha256 = std::move(sha);
          sp.epoch_id = 0U;
          sp.origin_label = "ephemeral_override";
          sp.stale = false;
          sp.coalesced_count = 1U;
          ss.spans.push_back(std::move(sp));
          series.push_back(std::move(ss));
          continue;
        }
        std::shared_ptr<const v3::IConditionsStore> target_store;
        if (!resolve_store_for_type(ctype, target_store)) {
          std::cerr << "conditions inspect --timeline error: " << err << "\n";
          std::exit(1);
        }
        const auto bit = cfg.spec.bindings.find(ctype);
        std::string target_set_or_tl = cfg.spec.defaults.condition_set;
        if (opt_insp_set->count() > 0U) {
          target_set_or_tl = insp_o->condition_set;
        } else if (bit != cfg.spec.bindings.end() && !bit->second.timeline.empty()) {
          target_set_or_tl = bit->second.timeline;
        } else if (bit != cfg.spec.bindings.end() && !bit->second.condition_set.empty()) {
          target_set_or_tl = bit->second.condition_set;
        } else if (!cfg.spec.defaults.timeline.empty()) {
          target_set_or_tl = cfg.spec.defaults.timeline;
        }
        std::vector<v3::SwimlaneSeries> one_series;
        const v3::ConditionsInspector type_insp(target_store);
        if (!type_insp.QuerySwimlanes(
                {ctype}, target_set_or_tl, from_ns, to_ns, 200U, one_series, err, overlays)) {
          std::cerr << "conditions inspect --timeline error: " << err << "\n";
          std::exit(1);
        }
        for (auto& s : one_series) {
          series.push_back(std::move(s));
        }
      }
      nlohmann::json sarr = nlohmann::json::array();
      for (const auto& s : series) {
        nlohmann::json spans = nlohmann::json::array();
        for (const auto& sp : s.spans) {
          spans.push_back({
              {"timeline", sp.timeline},
              {"valid_from_ns", sp.valid_from_ns},
              {"valid_to_ns", sp.valid_to_ns},
              {"payload_sha256", sp.payload_sha256},
              {"epoch_id", sp.epoch_id},
              {"origin_label", sp.origin_label},
              {"stale", sp.stale},
              {"coalesced_count", sp.coalesced_count},
          });
        }
        sarr.push_back({{"condition_type", s.condition_type}, {"spans", std::move(spans)}});
      }
      const nlohmann::json out{
          {"ok", true},
          {"command", "conditions inspect --timeline"},
          {"condition_set", cfg.spec.defaults.condition_set},
          {"series", std::move(sarr)},
      };
      std::cout << out.dump(2) << "\n";
      return;
    }

    if (insp_o->log) {
      std::vector<v3::PromotionRecord> promos;
      std::set<std::string> seen_pids;
      auto collect_promos = [&](const std::shared_ptr<const v3::IConditionsStore>& st) -> bool {
        if (!st) return true;
        std::vector<v3::PromotionRecord> part;
        const v3::ConditionsInspector sinsp(st);
        if (!sinsp.QueryPromotions(200U, part, err)) return false;
        for (auto& p : part) {
          if (seen_pids.insert(p.promotion_id).second) {
            promos.push_back(std::move(p));
          }
        }
        return true;
      };
      if (!collect_promos(base)) {
        std::cerr << "conditions inspect --log error: " << err << "\n";
        std::exit(1);
      }
      for (const auto& kv : source_stores) {
        if (kv.second == base) continue;
        if (!collect_promos(kv.second)) {
          std::cerr << "conditions inspect --log error: " << err << "\n";
          std::exit(1);
        }
      }
      std::sort(promos.begin(), promos.end(),
                [](const v3::PromotionRecord& a, const v3::PromotionRecord& b) {
                  return a.committed_utc_ns > b.committed_utc_ns;
                });
      nlohmann::json parr = nlohmann::json::array();
      for (const auto& p : promos) {
        parr.push_back({
            {"promotion_id", p.promotion_id},
            {"target_timeline", p.target_timeline},
            {"source_kind", p.source_kind},
            {"qc_evidence_sha256", p.qc_evidence_sha256},
            {"quality_grade", p.quality_grade},
            {"author", p.author},
            {"reason", p.reason},
            {"committed_utc_ns", p.committed_utc_ns},
        });
      }
      const nlohmann::json out{{"ok", true}, {"command", "conditions inspect --log"}, {"promotions", std::move(parr)}};
      std::cout << out.dump(2) << "\n";
      return;
    }

    const std::shared_ptr<const v3::IConditionsStore> summary_store =
        base ? base : (!source_stores.empty() ? source_stores.begin()->second : nullptr);
    v3::StationMetaRecord sm{};
    std::vector<v3::ConditionTypeTraits> types;
    std::vector<v3::ConditionSetRecord> sets;
    if (summary_store) {
      (void)summary_store->ReadStationMeta(sm, err);
      (void)summary_store->ListRegisteredTypes(types, err);
      (void)summary_store->ListConditionSets(sets, err);
    }
    nlohmann::json tnames = nlohmann::json::array();
    for (const auto& t : types) tnames.push_back(t.condition_type);
    nlohmann::json snames = nlohmann::json::array();
    for (const auto& s : sets) {
      snames.push_back({{"name", s.condition_set}, {"locked", s.locked}, {"members", s.members}});
    }
    nlohmann::json out{
        {"ok", true},
        {"command", "conditions inspect"},
        {"db", insp_o->db_path},
        {"station_id", sm.station_id},
        {"db_instance_uuid", sm.db_instance_uuid},
        {"deployment_tier", sm.deployment_tier},
        {"schema_version", sm.schema_version},
        {"registered_types", std::move(tnames)},
        {"condition_sets", std::move(snames)},
    };
    if (!file_overrides.empty()) {
      out["file_overrides"] = file_overrides;
    }
    std::cout << out.dump(2) << "\n";
  });

  // 3. conditions diff
  struct DiffOpts {
    std::string db_path;
    std::string lhs_sha;
    std::string rhs_sha;
    std::string lhs_set;
    std::string rhs_set;
    std::string from_utc{"0"};
    std::string to_utc{"inf"};
  };
  auto diff_o = std::make_shared<DiffOpts>();
  auto* sub_diff = cmd_cond->add_subcommand("diff", "Semantic diff between two condition_sets or payload SHAs");
  sub_diff->add_option("--db", diff_o->db_path, "Conditions SQLite DB path (READONLY)")->required();
  sub_diff->add_option("--lhs-sha", diff_o->lhs_sha, "Left payload SHA-256");
  sub_diff->add_option("--rhs-sha", diff_o->rhs_sha, "Right payload SHA-256");
  sub_diff->add_option("--lhs-set", diff_o->lhs_set, "Left condition set or timeline");
  sub_diff->add_option("--rhs-set", diff_o->rhs_set, "Right condition set or timeline");
  sub_diff->add_option("--from-utc", diff_o->from_utc, "Range start UTC");
  sub_diff->add_option("--to-utc", diff_o->to_utc, "Range end UTC");
  sub_diff->callback([diff_o]() {
    std::string err;
    std::unique_ptr<v3::SqliteConditionsStoreV3> raw_base;
    if (!v3::SqliteConditionsStoreV3::OpenReadOnly(diff_o->db_path, raw_base, err)) {
      std::cerr << "conditions diff error: " << err << "\n";
      std::exit(1);
    }
    const v3::ConditionsInspector insp(std::shared_ptr<const v3::IConditionsStore>(std::move(raw_base)));
    const v3::DiffQueryOpts opts{};
    if (!diff_o->lhs_sha.empty() && !diff_o->rhs_sha.empty()) {
      v3::ConditionDiffResult dres;
      if (!insp.DiffPayloads(diff_o->lhs_sha, diff_o->rhs_sha, opts, dres, err)) {
        std::cerr << "conditions diff error: " << err << "\n";
        std::exit(1);
      }
      nlohmann::json out = DiffResultToJson(dres);
      out["ok"] = true;
      out["command"] = "conditions diff";
      std::cout << out.dump(2) << "\n";
      return;
    }
    if (!diff_o->lhs_set.empty() && !diff_o->rhs_set.empty()) {
      std::int64_t from_ns = 0, to_ns = v3::kOpenEndedValidToNs;
      if (!ParseTimeSpecNs(diff_o->from_utc, from_ns, err) ||
          !ParseTimeSpecNs(diff_o->to_utc, to_ns, err)) {
        std::cerr << "conditions diff error: " << err << "\n";
        std::exit(1);
      }
      std::vector<v3::SetDiffSpanEntry> spans;
      if (!insp.DiffConditionSets(diff_o->lhs_set, diff_o->rhs_set, from_ns, to_ns, opts, spans, err)) {
        std::cerr << "conditions diff error: " << err << "\n";
        std::exit(1);
      }
      nlohmann::json arr = nlohmann::json::array();
      for (const auto& sp : spans) {
        nlohmann::json sj{
            {"condition_type", sp.condition_type},
            {"valid_from_ns", sp.valid_from_ns},
            {"valid_to_ns", sp.valid_to_ns},
            {"lhs_sha256", sp.lhs_sha256},
            {"rhs_sha256", sp.rhs_sha256},
        };
        if (sp.semantic_diff.has_value()) sj["diff"] = DiffResultToJson(*sp.semantic_diff);
        arr.push_back(std::move(sj));
      }
      const nlohmann::json out{
          {"ok", true},
          {"command", "conditions diff"},
          {"lhs_set", diff_o->lhs_set},
          {"rhs_set", diff_o->rhs_set},
          {"spans", std::move(arr)},
      };
      std::cout << out.dump(2) << "\n";
      return;
    }
    std::cerr << "conditions diff error: pass (--lhs-sha & --rhs-sha) or (--lhs-set & --rhs-set)\n";
    std::exit(2);
  });

  // 4. conditions checkout
  struct CheckoutOpts {
    std::string db_path;
    std::string out_dir;
    std::string condition_set{v3::kConditionSetLatestReconciled};
    std::string at_utc{"now"};
  };
  auto co_o = std::make_shared<CheckoutOpts>();
  auto* sub_co = cmd_cond->add_subcommand("checkout", "Export an editable conditions workspace directory");
  sub_co->add_option("--db", co_o->db_path, "Conditions SQLite DB path (READONLY)")->required();
  sub_co->add_option("--out,-o", co_o->out_dir, "Output workspace directory")->required();
  sub_co->add_option("--condition-set", co_o->condition_set, "Condition set to check out");
  sub_co->add_option("--at-utc", co_o->at_utc, "Snapshot UTC timestamp");
  sub_co->callback([co_o]() {
    std::string err;
    std::unique_ptr<v3::SqliteConditionsStoreV3> store;
    if (!v3::SqliteConditionsStoreV3::OpenReadOnly(co_o->db_path, store, err)) {
      std::cerr << "conditions checkout error: " << err << "\n";
      std::exit(1);
    }
    std::int64_t at_ns = 0;
    if (!ParseTimeSpecNs(co_o->at_utc, at_ns, err)) {
      std::cerr << "conditions checkout error: " << err << "\n";
      std::exit(1);
    }
    if (!v3::ConditionsEditor::Checkout(*store, co_o->condition_set, at_ns, co_o->out_dir, err)) {
      std::cerr << "conditions checkout error: " << err << "\n";
      std::exit(1);
    }
    const nlohmann::json j{
        {"ok", true},
        {"command", "conditions checkout"},
        {"out", co_o->out_dir},
        {"condition_set", co_o->condition_set},
        {"at_utc_ns", at_ns},
    };
    std::cout << j.dump(2) << "\n";
  });

  // 5. conditions plan
  struct PlanOpts {
    std::string db_path;
    std::string patch_path;
  };
  auto plan_o = std::make_shared<PlanOpts>();
  auto* sub_plan = cmd_cond->add_subcommand("plan", "Dry-run validate and preview semantic diffs for patch.toml");
  sub_plan->add_option("--db", plan_o->db_path, "Base SQLite DB path (READONLY)")->required();
  sub_plan->add_option("--patch,--source", plan_o->patch_path, "Patch TOML specification")->required();
  sub_plan->callback([plan_o]() {
    std::string err;
    std::unique_ptr<v3::SqliteConditionsStoreV3> store;
    if (!v3::SqliteConditionsStoreV3::OpenReadOnly(plan_o->db_path, store, err)) {
      std::cerr << "conditions plan error: " << err << "\n";
      std::exit(1);
    }
    std::string toml_text;
    if (!ReadTextFile(plan_o->patch_path, toml_text, err)) {
      std::cerr << "conditions plan error: " << err << "\n";
      std::exit(1);
    }
    v3::ConditionsPatchSpec patch{};
    if (!v3::ParseConditionsPatchToml(toml_text, patch, err)) {
      std::cerr << "conditions plan error: " << err << "\n";
      std::exit(1);
    }
    const std::string base_dir = std::filesystem::path(plan_o->patch_path).parent_path().string();
    v3::PatchPlanReport report{};
    if (!v3::ConditionsEditor::PlanPatch(*store, patch, base_dir, report, err)) {
      std::cerr << "conditions plan error: " << err << "\n";
      std::exit(1);
    }
    nlohmann::json diffs = nlohmann::json::array();
    for (const auto& d : report.planned_diffs) diffs.push_back(DiffResultToJson(d));
    const nlohmann::json out{
        {"ok", report.valid},
        {"command", "conditions plan"},
        {"valid", report.valid},
        {"errors", report.errors},
        {"warnings", report.warnings},
        {"planned_diffs", std::move(diffs)},
    };
    std::cout << out.dump(2) << "\n";
    if (!report.valid) std::exit(1);
  });

  // 6. conditions apply-overlay
  struct ApplyOverlayOpts {
    std::string db_path;
    std::string patch_path;
    std::string out_overlay;
  };
  auto ovl_o = std::make_shared<ApplyOverlayOpts>();
  auto* sub_ovl = cmd_cond->add_subcommand(
      "apply-overlay", "Compile patch.toml into a sparse candidate overlay SQLite DB (base DB untouched)");
  sub_ovl->add_option("--db", ovl_o->db_path, "Base SQLite DB path (READONLY)")->required();
  sub_ovl->add_option("--patch,--source", ovl_o->patch_path, "Patch TOML specification")->required();
  sub_ovl->add_option("--out,-o", ovl_o->out_overlay, "Output candidate overlay SQLite DB")->required();
  sub_ovl->callback([ovl_o]() {
    std::string err;
    std::unique_ptr<v3::SqliteConditionsStoreV3> store;
    if (!v3::SqliteConditionsStoreV3::OpenReadOnly(ovl_o->db_path, store, err)) {
      std::cerr << "conditions apply-overlay error: " << err << "\n";
      std::exit(1);
    }
    std::string toml_text;
    if (!ReadTextFile(ovl_o->patch_path, toml_text, err)) {
      std::cerr << "conditions apply-overlay error: " << err << "\n";
      std::exit(1);
    }
    v3::ConditionsPatchSpec patch{};
    if (!v3::ParseConditionsPatchToml(toml_text, patch, err)) {
      std::cerr << "conditions apply-overlay error: " << err << "\n";
      std::exit(1);
    }
    const std::string base_dir = std::filesystem::path(ovl_o->patch_path).parent_path().string();
    const std::string resolved_base = v3::ResolveConditionsDbFilePath(ovl_o->db_path, false);
    const std::string resolved_out = v3::ResolveConditionsDbFilePath(ovl_o->out_overlay, true);
    if (!v3::ConditionsEditor::ApplyOverlay(*store, patch, base_dir, resolved_out, err)) {
      std::cerr << "conditions apply-overlay error: " << err << "\n";
      std::exit(1);
    }
    const nlohmann::json out{
        {"ok", true},
        {"command", "conditions apply-overlay"},
        {"base_db", resolved_base},
        {"out", resolved_out},
    };
    std::cout << out.dump(2) << "\n";
  });

  // 7. conditions promote
  struct PromoteOpts {
    std::string db_path;
    std::string patch_path;
    std::string qc_evidence;
    bool force{false};
    std::string revert_id;
    std::string author{"muon-cli"};
    std::string reason{"reconciled_promotion"};
  };
  auto prom_o = std::make_shared<PromoteOpts>();
  auto* sub_prom = cmd_cond->add_subcommand(
      "promote", "5-gate atomic offline promotion or --revert on target timeline (!= online)");
  sub_prom->add_option("--db", prom_o->db_path, "Target writable SQLite DB path")->required();
  sub_prom->add_option("--patch,--source", prom_o->patch_path, "Patch TOML specification");
  sub_prom->add_option("--qc-evidence", prom_o->qc_evidence, "QC evidence SHA-256 (required unless --force)");
  sub_prom->add_flag("--force", prom_o->force, "Manual forced promotion");
  sub_prom->add_option("--revert", prom_o->revert_id, "Revert an existing promotion_id");
  sub_prom->add_option("--author", prom_o->author, "Author for --revert");
  sub_prom->add_option("--reason", prom_o->reason, "Reason for --revert");
  sub_prom->callback([prom_o]() {
    std::string err;
    std::unique_ptr<v3::SqliteConditionsStoreV3> writer;
    if (!v3::SqliteConditionsStoreV3::OpenWriter(prom_o->db_path, writer, err)) {
      std::cerr << "conditions promote error: " << err << "\n";
      std::exit(1);
    }
    if (!prom_o->revert_id.empty()) {
      std::string rev_id;
      if (!v3::ConditionsEditor::RevertPromotion(
              *writer, prom_o->revert_id, prom_o->author, prom_o->reason, rev_id, err)) {
        std::cerr << "conditions promote --revert error: " << err << "\n";
        std::exit(1);
      }
      const nlohmann::json out{
          {"ok", true},
          {"command", "conditions promote --revert"},
          {"reverted_promotion_id", prom_o->revert_id},
          {"revert_promotion_id", rev_id},
      };
      std::cout << out.dump(2) << "\n";
      return;
    }
    if (prom_o->patch_path.empty()) {
      std::cerr << "conditions promote error: --patch or --revert is required\n";
      std::exit(2);
    }
    std::string toml_text;
    if (!ReadTextFile(prom_o->patch_path, toml_text, err)) {
      std::cerr << "conditions promote error: " << err << "\n";
      std::exit(1);
    }
    v3::ConditionsPatchSpec patch{};
    if (!v3::ParseConditionsPatchToml(toml_text, patch, err)) {
      std::cerr << "conditions promote error: " << err << "\n";
      std::exit(1);
    }
    const std::string base_dir = std::filesystem::path(prom_o->patch_path).parent_path().string();
    std::string promo_id;
    if (!v3::ConditionsEditor::Promote(
            *writer, patch, base_dir, prom_o->qc_evidence, prom_o->force, promo_id, err)) {
      std::cerr << "conditions promote error: " << err << "\n";
      std::exit(1);
    }
    const nlohmann::json out{
        {"ok", true},
        {"command", "conditions promote"},
        {"promotion_id", promo_id},
        {"db", prom_o->db_path},
    };
    std::cout << out.dump(2) << "\n";
  });

  // 8. conditions pack
  struct PackOpts {
    std::string db_path;
    std::string out_path;
    std::string source_path;
    std::string mode{"backup"};
    std::string target_station_id;
    std::uint64_t bundle_seq{1U};
  };
  auto pack_o = std::make_shared<PackOpts>();
  auto* sub_pack = cmd_cond->add_subcommand(
      "pack", "Backup, package upgrade/seed bundles (.cond.db.zst), or import-mcap bundles");
  sub_pack->add_option("--db", pack_o->db_path, "SQLite DB path");
  sub_pack->add_option("--out,-o", pack_o->out_path, "Output file path");
  sub_pack->add_option("--source,--input", pack_o->source_path, "Input .mcap / .cond.db.zst for import-mcap");
  sub_pack->add_option("--mode", pack_o->mode, "backup | upgrade | seed | import-mcap")
      ->check(CLI::IsMember({"backup", "upgrade", "seed", "import-mcap"}));
  sub_pack->add_option("--station-id", pack_o->target_station_id, "Target station ID for upgrade/seed");
  CLI::Option* opt_bundle_seq =
      sub_pack->add_option("--bundle-seq", pack_o->bundle_seq, "Monotonic bundle_seq for upgrade");
  sub_pack->callback([pack_o, opt_bundle_seq]() {
    std::string err;
    if (pack_o->mode == "import-mcap") {
      if (pack_o->db_path.empty() || pack_o->source_path.empty()) {
        std::cerr << "conditions pack --mode import-mcap requires --db and --source\n";
        std::exit(2);
      }
      std::string zst_bytes;
      if (EndsWith(pack_o->source_path, ".mcap")) {
        if (!muon::io::ExtractMcapConditionsBundleZstd(pack_o->source_path, zst_bytes, err)) {
          std::cerr << "conditions pack error: " << err << "\n";
          std::exit(1);
        }
      } else {
        if (!ReadTextFile(pack_o->source_path, zst_bytes, err)) {
          std::cerr << "conditions pack error: " << err << "\n";
          std::exit(1);
        }
      }
      std::unique_ptr<v3::SqliteConditionsStoreV3> writer;
      if (!v3::SqliteConditionsStoreV3::OpenWriter(pack_o->db_path, writer, err)) {
        std::cerr << "conditions pack error: " << err << "\n";
        std::exit(1);
      }
      if (!writer->AttachAndMergeBundleZstd(zst_bytes, err, /*ignore_anti_rollback=*/true)) {
        std::cerr << "conditions pack import error: " << err << "\n";
        std::exit(1);
      }
      const nlohmann::json out{
          {"ok", true},
          {"command", "conditions pack"},
          {"mode", pack_o->mode},
          {"db", pack_o->db_path},
          {"source", pack_o->source_path},
          {"bundle_bytes", zst_bytes.size()},
      };
      std::cout << out.dump(2) << "\n";
      return;
    }

    if (pack_o->db_path.empty() || pack_o->out_path.empty()) {
      std::cerr << "conditions pack requires --db and --out\n";
      std::exit(2);
    }
    if ((pack_o->mode == "upgrade" || pack_o->mode == "seed") &&
        pack_o->target_station_id.empty()) {
      std::cerr << "conditions pack --mode " << pack_o->mode
                << " requires non-empty --station-id\n";
      std::exit(2);
    }
    if (pack_o->mode == "upgrade" &&
        (opt_bundle_seq->count() == 0U || pack_o->bundle_seq == 0U)) {
      std::cerr << "conditions pack --mode upgrade requires explicit positive --bundle-seq (>= 1)\n";
      std::exit(2);
    }
    std::unique_ptr<v3::SqliteConditionsStoreV3> store;
    if (!v3::SqliteConditionsStoreV3::OpenReadOnly(pack_o->db_path, store, err)) {
      std::cerr << "conditions pack error: " << err << "\n";
      std::exit(1);
    }
    if (pack_o->mode == "backup" && !EndsWith(pack_o->out_path, ".zst")) {
      const std::string resolved_out = v3::ResolveConditionsDbFilePath(pack_o->out_path, true);
      if (!store->BackupToFile(resolved_out, err)) {
        std::cerr << "conditions pack backup error: " << err << "\n";
        std::exit(1);
      }
      pack_o->out_path = resolved_out;
    } else {
      std::optional<v3::BundleMetaRecord> bmeta;
      if (pack_o->mode == "upgrade" || pack_o->mode == "seed") {
        v3::BundleMetaRecord bm{};
        bm.bundle_seq = pack_o->bundle_seq;
        bm.target_station_id = pack_o->target_station_id;
        bm.activation_policy = "auto";
        bm.created_utc_ns = NowUtcNs();
        bmeta = bm;
      }
      if (!store->ExportZstdBundleToFile(pack_o->out_path, err, bmeta)) {
        std::cerr << "conditions pack bundle error: " << err << "\n";
        std::exit(1);
      }
    }
    const nlohmann::json out{
        {"ok", true},
        {"command", "conditions pack"},
        {"mode", pack_o->mode},
        {"db", pack_o->db_path},
        {"out", pack_o->out_path},
    };
    std::cout << out.dump(2) << "\n";
  });
}

void RegisterMcapSubcommands(CLI::App& parent_app) {
  auto* cmd_mcap = parent_app.add_subcommand("mcap", "MCAP container utilities");
  cmd_mcap->require_subcommand(1);

  struct PackStandaloneOpts {
    std::string in_mcap;
    std::string bundle_path;
    std::string out_mcap;
  };
  auto ps_o = std::make_shared<PackStandaloneOpts>();
  auto* sub_ps = cmd_mcap->add_subcommand(
      "pack-standalone", "Attach a .cond.db or .cond.db.zst bundle into an existing .mcap file (<10 ms)");
  sub_ps->add_option("input_mcap", ps_o->in_mcap, "Input .mcap file")->required();
  sub_ps->add_option("--bundle,--db", ps_o->bundle_path, "Input .cond.db or .cond.db.zst")->required();
  sub_ps->add_option("-o,--output,--out", ps_o->out_mcap, "Output standalone .mcap file")->required();
  sub_ps->callback([ps_o]() {
    std::string err;
    const auto t0 = std::chrono::steady_clock::now();
    if (!muon::io::PackStandaloneMcap(ps_o->in_mcap, ps_o->bundle_path, ps_o->out_mcap, err)) {
      std::cerr << "mcap pack-standalone error: " << err << "\n";
      std::exit(1);
    }
    const double ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    const nlohmann::json out{
        {"ok", true},
        {"command", "mcap pack-standalone"},
        {"input", ps_o->in_mcap},
        {"bundle", ps_o->bundle_path},
        {"output", ps_o->out_mcap},
        {"elapsed_ms", ms},
    };
    std::cout << out.dump(2) << "\n";
  });
}

}  // namespace muon::cli
