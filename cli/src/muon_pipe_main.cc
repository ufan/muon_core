#include <CLI/CLI.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <boost/histogram.hpp>
#include <nlohmann/json.hpp>

#include "calib_commands.hh"
#include "cond_commands.hh"
#include "relocatable_paths.hh"
#include "muon/calibration/alignment_calibrator.hh"
#include "muon/calibration/auto_recalibrator.hh"
#include "muon/calibration/baseline_extractor.hh"
#include "muon/calibration/calibration_stages.hh"
#include "muon/calibration/chamber_response_tuner.hh"
#include "muon/conditions/cli_config_env.hh"
#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/provider.hh"
#include "muon/conditions/v3/store.hh"
#include "muon/conditions/v3/types.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/column_schema.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/io/data_sinks.hh"
#include "muon/io/data_sources.hh"
#include "muon/io/dataset_export.hh"
#include "muon/io/edm_io.hh"
#include "muon/io/mcap_io.hh"
#include "muon/io/raw_stream_framer.hh"
#include "muon/monitoring/monitoring_stages.hh"
#include "muon/pipeline/pipeline_compiler.hh"
#include "muon/pipeline/stage_registry.hh"
#include "muon/preprocess/preprocess_stages.hh"
#include "muon/qc/qc_engine.hh"
#include "muon/recon/cosmic_track_aligner.hh"
#include "muon/recon/recon_stages.hh"
#include "muon/recon/track_fit_math.hh"

namespace {

namespace bh = boost::histogram;
namespace v3 = muon::conditions::v3;

class FineQuantileHist1D {
 public:
  FineQuantileHist1D(unsigned n_bins, double min_val, double max_val)
      : n_bins_(std::max(1U, n_bins)),
        min_val_(min_val),
        max_val_(max_val > min_val ? max_val : min_val + 1.0),
        hist_(bh::make_histogram_with(std::vector<std::uint64_t>(),
                                      bh::axis::regular<double>(n_bins_, min_val_, max_val_))) {}

  void update(double v) noexcept {
    if (!std::isfinite(v)) return;
    if (count_ == 0U || v < observed_min_) observed_min_ = v;
    if (count_ == 0U || v > observed_max_) observed_max_ = v;
    ++count_;
    hist_(v);
  }

  [[nodiscard]] double get_quantile(double q) const noexcept {
    if (count_ == 0U) return 0.0;
    const double cq = std::clamp(q, 0.0, 1.0);
    if (cq <= 0.0) return observed_min_;
    if (cq >= 1.0) return observed_max_;
    const double target = cq * static_cast<double>(count_);
    std::uint64_t accum = hist_.at(-1);
    if (static_cast<double>(accum) >= target) {
      return observed_min_;
    }
    const double bw = (max_val_ - min_val_) / static_cast<double>(n_bins_);
    for (unsigned i = 0U; i < n_bins_; ++i) {
      const std::uint64_t c = hist_.at(static_cast<int>(i));
      if (c == 0U) continue;
      const std::uint64_t next = accum + c;
      if (static_cast<double>(next) >= target - 1e-12) {
        const double frac =
            std::clamp((target - static_cast<double>(accum)) / static_cast<double>(c), 0.0, 1.0);
        const double est = min_val_ + (static_cast<double>(i) + frac) * bw;
        return std::clamp(est, observed_min_, observed_max_);
      }
      accum = next;
    }
    return observed_max_;
  }

 private:
  unsigned n_bins_{1000U};
  double min_val_{0.0};
  double max_val_{1.0};
  double observed_min_{0.0};
  double observed_max_{0.0};
  std::uint64_t count_{0U};
  bh::histogram<std::tuple<bh::axis::regular<double>>,
                bh::storage_adaptor<std::vector<std::uint64_t>>>
      hist_;
};

void RegisterAllBuiltinStages() {
  muon::edm::RegisterBuiltinEdmColumns();
  v3::RegisterBuiltinConditionTypes();
  muon::preprocess::RegisterPreprocessStages();
  muon::recon::RegisterReconStages();
  muon::calibration::RegisterCalibrationStages();
  muon::monitoring::RegisterMonitoringStages();
}

struct TapCliSpec {
  std::string stage_id;
  double rate_hz{30.0};
  std::string out_path;
};

bool ParseTapCli(const std::string& raw, TapCliSpec& out, std::string& err) {
  const auto p1 = raw.find(':');
  if (p1 == std::string::npos) {
    out.stage_id = raw;
    return !out.stage_id.empty();
  }
  out.stage_id = raw.substr(0, p1);
  const auto p2 = raw.find(':', p1 + 1U);
  const std::string rate_s = (p2 == std::string::npos) ? raw.substr(p1 + 1U)
                                                       : raw.substr(p1 + 1U, p2 - p1 - 1U);
  if (!rate_s.empty()) {
    char* endp = nullptr;
    out.rate_hz = std::strtod(rate_s.c_str(), &endp);
    if (endp == rate_s.c_str() || out.rate_hz <= 0.0) {
      err = "Invalid rate_hz in --tap '" + raw + "'";
      return false;
    }
  }
  if (p2 != std::string::npos) {
    out.out_path = raw.substr(p2 + 1U);
  }
  return !out.stage_id.empty();
}

std::vector<std::string> SplitComma(const std::string& s) {
  std::vector<std::string> out;
  std::stringstream ss(s);
  std::string item;
  while (std::getline(ss, item, ',')) {
    if (!item.empty()) out.push_back(item);
  }
  return out;
}

std::vector<std::int32_t> ParseChamberListCsv(const std::string& csv) {
  std::vector<std::int32_t> out;
  for (const auto& tok : SplitComma(csv)) {
    try {
      const int v = std::stoi(tok);
      if (v >= 0 && v < 16) out.push_back(static_cast<std::int32_t>(v));
    } catch (...) {
    }
  }
  return out;
}

std::vector<std::string> SplitCsvExact(const std::string& s) {
  std::vector<std::string> out;
  if (s.empty()) return out;
  std::size_t pos = 0U;
  while (true) {
    const std::size_t comma = s.find(',', pos);
    if (comma == std::string::npos) {
      out.push_back(s.substr(pos));
      break;
    }
    out.push_back(s.substr(pos, comma - pos));
    pos = comma + 1U;
  }
  return out;
}

bool ParseMountRotationCsv(const std::string& csv,
                           bool& has_out,
                           std::array<double, 3>& rot_deg_out,
                           std::string& err_out) {
  has_out = false;
  rot_deg_out = {0.0, 0.0, 0.0};
  if (csv.empty()) return true;
  const auto toks = SplitCsvExact(csv);
  if (toks.size() != 3U) {
    err_out = "--mount-rotation expects 3 comma-separated degrees 'roll,pitch,yaw' (got '" + csv +
              "')";
    return false;
  }
  for (std::size_t i = 0U; i < 3U; ++i) {
    if (toks[i].empty()) {
      err_out = "--mount-rotation contains empty component in '" + csv + "'";
      return false;
    }
    try {
      std::size_t idx = 0U;
      const double v = std::stod(toks[i], &idx);
      if (idx != toks[i].size() || !std::isfinite(v)) {
        err_out = "--mount-rotation invalid numeric token '" + toks[i] + "'";
        return false;
      }
      rot_deg_out[i] = v;
    } catch (...) {
      err_out = "--mount-rotation invalid numeric token '" + toks[i] + "'";
      return false;
    }
  }
  has_out = true;
  return true;
}

std::string DefaultExtForKind(const std::string& kind) {
  if (kind == "edm") return ".edm";
  if (kind == "mcap") return ".mcap";
  return ".jsonl";
}

std::string ResolveSinkPath(const muon::pipeline::OutputSpec& os,
                            std::size_t index,
                            const std::string& output_path,
                            const std::string& output_dir) {
  if (index == 0U && !output_path.empty()) return output_path;
  if (!output_dir.empty()) {
    const std::filesystem::path dir(output_dir);
    if (os.path.empty()) return (dir / (os.id + DefaultExtForKind(os.kind))).string();
    const std::filesystem::path rel(os.path);
    if (rel.is_relative()) return (dir / rel).string();
    return os.path;
  }
  return os.path;
}

std::shared_ptr<muon::pipeline::IDataSink> MakeSinkForPath(
    const std::string& out_path,
    const std::string& kind_hint,
    const std::string& run_id,
    const std::vector<std::string>& keep_cols) {
  const auto parent = std::filesystem::path(out_path).parent_path();
  if (!parent.empty()) {
    std::error_code ec;
    std::filesystem::create_directories(parent, ec);
  }
  std::string kind = kind_hint;
  if (kind.empty() || kind == "auto" || kind == "memory") {
    const std::string ext = std::filesystem::path(out_path).extension().string();
    if (ext == ".edm") {
      kind = "edm";
    } else if (ext == ".mcap") {
      kind = "mcap";
    } else {
      kind = "jsonl";
    }
  }
  if (kind == "edm") return std::make_shared<muon::io::EdmBinarySink>(out_path, keep_cols);
  if (kind == "mcap") return std::make_shared<muon::io::McapFileSink>(out_path, run_id, keep_cols);
  return std::make_shared<muon::io::JsonlSummarySink>(out_path, false, keep_cols);
}

std::string ResolveDefaultConditionsDir(const std::string& detector_model) {
  return muon::cli::ResolveConditionsPackagePath(detector_model);
}

bool OverlayPrefersLatestReconciled(const std::string& ovl_path) {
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

// Uniform v3 conditions + timing flags attached across `run`, `export`, `qc`, `align`, `tune`,
// `recalibrate`.
struct UniformCondCliFlags {
  std::string db_path{};
  std::vector<std::string> overlays{};
  std::string bind_file{};
  std::string conditions_package{};
  std::string condition_set{};
  std::string eval_mode{};
  double pre_iov_grace_s{-1.0};
  bool allow_synthetic_defaults{false};
  std::vector<std::string> overrides{};
  std::string time_manifest{};
  double tz_offset_hours{0.0};
  bool allow_provenance_mismatch{false};
  // Legacy convenience flags mapped cleanly onto v3 bindings / PipelineTuningConfig:
  std::string site_config_dir{};
  std::string detector_model{};
  std::string dut_layers_csv{};
  std::string disabled_layers_csv{};
  std::string mount_rotation_csv{};
  std::string hot_mask_spec{};
  double hot_strip_occ_limit{0.0};
  std::string clip_box{};
  CLI::Option* mount_rotation_opt{nullptr};

  void AttachTo(CLI::App* cmd) {
    cmd->add_option("--db,--conditions-db", db_path,
                    "Read-only v3 conditions SQLite DB (SQLITE_OPEN_READONLY)")
        ->envname("MUON_PIPE_CONDITIONS_DB");
    cmd->add_option("--overlay", overlays, "Candidate overlay SQLite DB (repeatable)");
    cmd->add_option("--bind", bind_file, "Conditions binding TOML path");
    cmd->add_option("--conditions-package", conditions_package,
                    "Portable conditions package directory (.cond.toml/.cond.ecsv)");
    cmd->add_option("--condition-set", condition_set,
                    "Condition set or timeline (e.g. LATEST_RECONCILED | LIVE_ONLINE)");
    cmd->add_option("--eval-mode", eval_mode, "Conditions evaluation mode (step_hold|bracketed_interp)")
        ->check(CLI::IsMember({"step_hold", "bracketed_interp"}));
    cmd->add_option("--pre-iov-grace-s", pre_iov_grace_s,
                    "Pre-IOV forward-clamp grace window in seconds (default 0 = strict fail-fast)");
    cmd->add_flag("--allow-synthetic-defaults", allow_synthetic_defaults,
                  "Allow deterministic synthetic defaults when a condition window is absent");
    cmd->add_option("--override", overrides,
                    "Ephemeral condition override `<type>=<file_or_inline>` (repeatable)");
    cmd->add_option("--time-manifest", time_manifest,
                    "CSV mapping source_file -> start_utc_ns/ISO-8601 UTC");
    cmd->add_option("--tz-offset-hours", tz_offset_hours,
                    "Timezone offset hours for path timestamp fallback");
    cmd->add_flag("--allow-provenance-mismatch", allow_provenance_mismatch,
                  "Override --from .edm upstream provenance guard");
    cmd->add_option("--site-config", site_config_dir, "Legacy convenience -> --conditions-package")
        ->envname("MUON_PIPE_SITE_CONFIG");
    cmd->add_option("--detector", detector_model, "Detector model preset (shentie|nankeda|150only|150fullsys)")
        ->envname("MUON_PIPE_DETECTOR");
    cmd->add_option("--dut-layers", dut_layers_csv,
                    "Comma-separated DUT chamber indices excluded from reference tracking");
    cmd->add_option("--disable-layers", disabled_layers_csv,
                    "Comma-separated disabled/HV-off chamber indices");
    mount_rotation_opt = cmd->add_option(
        "--mount-rotation", mount_rotation_csv,
        "Physical mount Euler rotation 'roll,pitch,yaw' in deg");
    cmd->add_option("--hot-mask", hot_mask_spec,
                    "Explicit hot-strip mask CSV path or inline spec");
    cmd->add_option("--hot-strip-occ-limit", hot_strip_occ_limit,
                    "Dynamic ZeroSuppressor hot-strip occupancy limit (0=off)");
    cmd->add_option("--clip-box", clip_box,
                    "Spatial clipping box (readout|fiducial|calib_core)")
        ->check(CLI::IsMember({"readout", "fiducial", "calib_core"}));
  }

  [[nodiscard]] bool HasExplicitMountRotation() const noexcept {
    return (mount_rotation_opt != nullptr && mount_rotation_opt->count() > 0U) ||
           !mount_rotation_csv.empty();
  }

  [[nodiscard]] bool HasAnyOverride() const noexcept {
    return !db_path.empty() || !overlays.empty() || !bind_file.empty() ||
           !conditions_package.empty() || !condition_set.empty() || !eval_mode.empty() ||
           allow_synthetic_defaults || !overrides.empty() || !site_config_dir.empty() ||
           !detector_model.empty() || HasExplicitMountRotation();
  }

  [[nodiscard]] bool BuildBinding(const v3::ConditionsBindingConfig& base,
                                  v3::ConditionsBindingConfig& out,
                                  std::string& err_out) const {
    auto anchor_cli_path = [](const std::string& p) -> std::string {
      if (p.empty() || p.front() == '{' || p.rfind("inline:", 0) == 0) return p;
      const std::filesystem::path fp(p);
      if (!fp.is_relative()) return p;
      return std::filesystem::absolute(fp).lexically_normal().string();
    };
    auto anchor_cli_pkg = [](const std::string& p) -> std::string {
      if (p.empty()) return p;
      const std::filesystem::path fp(p);
      const bool is_bare_canonical =
          p != "." && p != ".." &&
          p.find('/') == std::string::npos &&
          p.find('\\') == std::string::npos &&
          !fp.is_absolute();
      if (is_bare_canonical) {
        std::error_code ec;
        if (std::filesystem::is_directory(fp, ec) &&
            std::filesystem::is_regular_file(fp / "condition_package.toml", ec)) {
          return std::filesystem::absolute(fp).lexically_normal().string();
        }
        const std::string resolved_pkg = muon::cli::ResolveConditionsPackagePath(p);
        if (!resolved_pkg.empty()) return resolved_pkg;
        return p;
      }
      return std::filesystem::absolute(fp).lexically_normal().string();
    };

    out = base;
    if (!bind_file.empty()) {
      if (!v3::ParseConditionsBindingTomlFile(anchor_cli_path(bind_file), out, err_out)) {
        return false;
      }
    }
    if (!db_path.empty()) {
      out.db_path = v3::ResolveConditionsDbFilePath(anchor_cli_path(db_path), false);
      out.package_dir.reset();
      if (!out.spec.defaults.source.empty()) {
        out.spec.sources.erase(out.spec.defaults.source);
        out.spec.defaults.source.clear();
      }
      out.spec.sources.erase("base");
    }
    const std::string eff_pkg = !conditions_package.empty() ? conditions_package : site_config_dir;
    if (!eff_pkg.empty()) {
      out.package_dir = anchor_cli_pkg(eff_pkg);
      out.db_path.reset();
      if (!out.spec.defaults.source.empty()) {
        out.spec.sources.erase(out.spec.defaults.source);
        out.spec.defaults.source.clear();
      }
      out.spec.sources.erase("base");
    } else if (!detector_model.empty() && !out.db_path.has_value()) {
      const std::string def_pkg = ResolveDefaultConditionsDir(detector_model);
      if (def_pkg.empty()) {
        err_out = "unknown --detector conditions package preset: " + detector_model;
        return false;
      }
      out.package_dir = anchor_cli_pkg(def_pkg);
      if (!out.spec.defaults.source.empty()) {
        out.spec.sources.erase(out.spec.defaults.source);
        out.spec.defaults.source.clear();
      }
      out.spec.sources.erase("base");
    }
    if (!overlays.empty()) {
      for (const auto& ov : overlays) {
        out.candidate_overlay_paths.push_back(
            v3::ResolveConditionsDbFilePath(anchor_cli_path(ov), false));
      }
    }
    if (!condition_set.empty()) {
      out.spec.defaults.condition_set = condition_set;
    } else if (!overlays.empty() &&
               (out.spec.defaults.condition_set.empty() ||
                out.spec.defaults.condition_set == v3::kConditionSetLiveOnline)) {
      for (const auto& ovl_path : out.candidate_overlay_paths) {
        if (OverlayPrefersLatestReconciled(ovl_path)) {
          out.spec.defaults.condition_set = v3::kConditionSetLatestReconciled;
          break;
        }
      }
    }
    if (!eval_mode.empty()) {
      v3::ConditionsEvalMode em = v3::ConditionsEvalMode::kStepHold;
      if (!v3::ParseConditionsEvalMode(eval_mode, em)) {
        err_out = "invalid --eval-mode '" + eval_mode + "'";
        return false;
      }
      out.spec.defaults.eval_mode = em;
    }
    if (allow_synthetic_defaults) {
      out.spec.defaults.missing_policy = v3::MissingPolicy::kAllowSyntheticDefaults;
    }
    for (const auto& ov : overrides) {
      const std::size_t eq = ov.find('=');
      if (eq != std::string::npos && eq + 1U < ov.size()) {
        out.cli_overrides.push_back(
            ov.substr(0U, eq + 1U) + anchor_cli_path(ov.substr(eq + 1U)));
      } else {
        out.cli_overrides.push_back(ov);
      }
    }

    if (mount_rotation_opt != nullptr && mount_rotation_opt->count() > 0U &&
        mount_rotation_csv.empty()) {
      err_out = "--mount-rotation cannot be empty; expected 'roll,pitch,yaw' degrees";
      return false;
    }
    bool has_rot = false;
    std::array<double, 3> rot{0.0, 0.0, 0.0};
    if (!ParseMountRotationCsv(mount_rotation_csv, has_rot, rot, err_out)) return false;
    if (has_rot) {
      constexpr double kPi = 3.14159265358979323846;
      const double r = rot[0] * (kPi / 180.0) * 0.5;
      const double p = rot[1] * (kPi / 180.0) * 0.5;
      const double y = rot[2] * (kPi / 180.0) * 0.5;
      const double cr = std::cos(r), sr = std::sin(r);
      const double cp = std::cos(p), sp = std::sin(p);
      const double cy = std::cos(y), sy = std::sin(y);
      const nlohmann::json ext_j{
          {"parent_frame_id", "site_metric"},
          {"child_frame_id", "detector_local"},
          {"site_origin_id", detector_model.empty() ? "station" : detector_model},
          {"position_source", "static_survey"},
          {"t_m", {0.0, 0.0, 0.0}},
          {"q_xyzw",
           {sr * cp * cy - cr * sp * sy, cr * sp * cy + sr * cp * sy,
            cr * cp * sy - sr * sp * cy, cr * cp * cy + sr * sp * sy}},
          {"cov_6x6", std::vector<double>(36U, 0.0)},
      };
      out.cli_overrides.push_back(std::string("station.extrinsics=") + ext_j.dump());
    }
    return true;
  }

  [[nodiscard]] bool ApplyTuning(muon::pipeline::PipelineTuningConfig& t,
                                 std::string& err_out) const {
    if (!dut_layers_csv.empty()) t.dut_chambers = ParseChamberListCsv(dut_layers_csv);
    if (!disabled_layers_csv.empty()) {
      t.disabled_chambers = ParseChamberListCsv(disabled_layers_csv);
    }
    if (!hot_mask_spec.empty()) t.hot_mask_spec = hot_mask_spec;
    if (hot_strip_occ_limit > 0.0) t.hot_strip_occupancy_limit = hot_strip_occ_limit;
    if (!clip_box.empty()) t.clip_box = clip_box;
    if (pre_iov_grace_s >= 0.0) t.pre_iov_grace_s = pre_iov_grace_s;
    if (mount_rotation_opt != nullptr && mount_rotation_opt->count() > 0U &&
        mount_rotation_csv.empty()) {
      err_out = "--mount-rotation cannot be empty; expected 'roll,pitch,yaw' degrees";
      return false;
    }
    bool has_rot = false;
    std::array<double, 3> rot{0.0, 0.0, 0.0};
    if (!ParseMountRotationCsv(mount_rotation_csv, has_rot, rot, err_out)) return false;
    if (has_rot) {
      t.has_override_pose_deg = true;
      t.override_pose_deg = rot;
    }
    return true;
  }
};

void ConfigureRawDatSourceTiming(const std::shared_ptr<muon::pipeline::IDataSource>& src,
                                 const UniformCondCliFlags& flags) {
  if (auto raw_src = std::dynamic_pointer_cast<muon::io::RawDatFileSource>(src)) {
    if (!flags.time_manifest.empty()) raw_src->SetTimeManifestPath(flags.time_manifest);
    if (flags.tz_offset_hours != 0.0) raw_src->SetTzOffsetHours(flags.tz_offset_hours);
  }
}

void WarnIfOverlayUnused(const UniformCondCliFlags& cond_flags,
                         const v3::ConditionsReceipt& r) {
  if (cond_flags.overlays.empty()) {
    return;
  }
  for (const auto& e : r.entries) {
    if (e.authority_status == v3::AuthorityStatus::kCandidateOverlay) {
      return;
    }
  }
  for (const auto& w : r.warnings) {
    if (w.find("overlay") != std::string::npos) {
      std::cerr << "WARN: " << w << "\n";
      return;
    }
  }
  std::cerr << "WARN: --overlay resolved 0 active candidate windows across processed frames "
               "(verify overlay IOV valid_from_ns or condition_set)\n";
}

nlohmann::json ReceiptToSummaryJson(const v3::ConditionsReceipt& r) {
  nlohmann::json entries = nlohmann::json::array();
  for (const auto& e : r.entries) {
    entries.push_back({
        {"condition_type", e.condition_type},
        {"authority_status", v3::ToString(e.authority_status)},
        {"source_kind", e.source_kind},
        {"source_target", e.source_target},
        {"payload_sha256s", e.payload_sha256s},
    });
  }
  return nlohmann::json{
      {"query_utc_ns", r.query_utc_ns},
      {"pre_iov_clamp_status", v3::ToString(r.pre_iov_clamp_status)},
      {"reproducible_grade", r.reproducible_grade},
      {"warnings", r.warnings},
      {"entries", std::move(entries)},
  };
}

int HandleRun(const std::string& config_path,
              const std::string& input_path,
              const std::string& input_aux_path,
              const std::string& output_path,
              const std::string& output_dir,
              const std::string& until_stage,
              const std::string& from_stage,
              const std::string& keep_csv,
              const std::vector<std::string>& plugins,
              const std::string& metrics_out,
              const std::string& metrics_mode_str,
              const UniformCondCliFlags& cond_flags,
              std::uint32_t workers,
              const std::vector<std::string>& cli_taps) {
  std::string err;
  const std::string resolved_config_path = muon::cli::ResolveTopologyConfigPath(config_path);
  muon::pipeline::PipelineConfig cfg;
  if (!muon::pipeline::LoadPipelineConfigFromToml(resolved_config_path, cfg, err)) {
    std::cerr << "error: " << err << "\n";
    return 1;
  }

  if (!input_path.empty()) {
    cfg.sources[0].path = input_path;
    const std::string ext = std::filesystem::path(input_path).extension().string();
    if (ext == ".edm") {
      cfg.sources[0].kind = "edm";
    } else if (ext == ".mcap") {
      cfg.sources[0].kind = "mcap";
    } else if (ext == ".dat") {
      cfg.sources[0].kind = "raw_dat";
    }
  }
  if (!input_aux_path.empty()) {
    bool updated = false;
    for (auto& s : cfg.sources) {
      if (s.kind == "aux_csv" || s.id == "aux") {
        s.path = input_aux_path;
        updated = true;
      }
    }
    if (!updated) {
      muon::pipeline::SourceSpec aux_sp;
      aux_sp.id = "aux";
      aux_sp.kind = "aux_csv";
      aux_sp.path = input_aux_path;
      aux_sp.loop = true;
      cfg.sources.push_back(std::move(aux_sp));
    }
  }

  muon::pipeline::CompileOptions opts;
  opts.until_stage = until_stage;
  opts.from_stage = from_stage;
  opts.keep_stages = SplitComma(keep_csv);
  opts.extra_plugins = plugins;
  opts.allow_provenance_mismatch = cond_flags.allow_provenance_mismatch;
  if (workers > 0U) opts.override_workers = workers;
  if (!metrics_mode_str.empty()) {
    muon::pipeline::MetricsMode m;
    if (!muon::pipeline::ParseMetricsMode(metrics_mode_str, m)) {
      std::cerr << "error: invalid --metrics '" << metrics_mode_str << "'\n";
      return 1;
    }
    opts.override_metrics = m;
  }
  if (cond_flags.HasAnyOverride()) {
    v3::ConditionsBindingConfig bind;
    if (!cond_flags.BuildBinding(cfg.conditions.binding, bind, err)) {
      std::cerr << "error: " << err << "\n";
      return 1;
    }
    opts.override_conditions_binding = std::move(bind);
  }
  auto tun = cfg.tuning;
  if (!cond_flags.ApplyTuning(tun, err)) {
    std::cerr << "error: " << err << "\n";
    return 1;
  }
  opts.override_tuning = tun;

  // Create and pre-attach sources BEFORE Compile so embedded `.mcap` bundles, `--from` provenance
  // checks, and `RawDatFileSource` UTC manifests apply cleanly during Compile().
  for (std::size_t idx = 0U; idx < cfg.sources.size(); ++idx) {
    const auto& s = cfg.sources[idx];
    if (s.path.empty()) continue;
    std::shared_ptr<muon::pipeline::IDataSource> src;
    if (idx == 0U && !from_stage.empty()) {
      src = std::make_shared<muon::io::EdmFileSource>(s.path);
      opts.resume_source = src;
    } else {
      src = muon::io::CreateDataSourceFromSpec(s, err);
      if (!src) {
        std::cerr << "source error (" << s.id << "): " << err << "\n";
        return 1;
      }
      ConfigureRawDatSourceTiming(src, cond_flags);
    }
    opts.preattached_sources[s.id] = src;
  }

  std::unique_ptr<muon::pipeline::CompiledPipeline> pipe;
  if (!muon::pipeline::PipelineCompiler::Compile(cfg, opts, pipe, err)) {
    std::cerr << "compile error: " << err << "\n";
    return 1;
  }

  std::vector<std::string> keep_cols;
  if (!opts.keep_stages.empty()) {
    for (const auto& sp : pipe->schema().specs()) {
      for (const auto& ks : opts.keep_stages) {
        if (sp.owner_stage == ks) keep_cols.push_back(sp.tag);
      }
    }
  }

  const std::string run_id = pipe->resolved_conditions().run_id;
  const auto& outputs = pipe->config().outputs;
  if (outputs.empty()) {
    if (!output_path.empty()) {
      auto sink = MakeSinkForPath(output_path, "", run_id, keep_cols);
      sink->SetProvenanceJson(pipe->provenance_json());
      if (!pipe->AttachSink("default", sink, err)) {
        std::cerr << "attach sink error: " << err << "\n";
        return 1;
      }
    }
  } else {
    for (std::size_t idx = 0; idx < outputs.size(); ++idx) {
      const auto& os = outputs[idx];
      const std::string resolved = ResolveSinkPath(os, idx, output_path, output_dir);
      if (resolved.empty()) continue;
      const std::string kind_hint = (idx == 0U && !output_path.empty()) ? std::string{} : os.kind;
      const auto& cols = os.columns.empty() ? keep_cols : os.columns;
      auto sink = MakeSinkForPath(resolved, kind_hint, run_id, cols);
      sink->SetProvenanceJson(pipe->provenance_json());
      if (!pipe->AttachSink(os.id, sink, err)) {
        std::cerr << "attach sink error (" << os.id << "): " << err << "\n";
        return 1;
      }
    }
  }

  struct TapOutputFile {
    std::mutex mu;
    std::ofstream ofs;
    std::uint64_t count{0};
  };
  std::vector<std::shared_ptr<TapOutputFile>> tap_files;

  auto install_tap = [&](const std::string& st_id, double hz, const std::string& out_p) -> bool {
    auto tf = std::make_shared<TapOutputFile>();
    if (!out_p.empty()) {
      tf->ofs.open(out_p, std::ios::out | std::ios::trunc);
      if (!tf->ofs.is_open()) {
        std::cerr << "error: cannot open tap output '" << out_p << "'\n";
        return false;
      }
    }
    tap_files.push_back(tf);
    const auto* schema_ptr = &pipe->schema();
    return pipe->EnableTap(
        st_id, hz,
        [tf, schema_ptr](std::string_view stage, const muon::edm::FrameLease& lease) {
          std::lock_guard<std::mutex> lock(tf->mu);
          ++tf->count;
          if (tf->ofs.is_open() && lease.valid()) {
            tf->ofs << "{\"tap_stage\":\"" << stage << "\",\"sample\":"
                    << muon::io::FormatBatchFrameSummaryJson(*lease, *schema_ptr, false) << "}\n";
          }
        },
        err);
  };

  for (const auto& t : pipe->config().taps) {
    if (!install_tap(t.stage_id, t.max_hz, t.output)) {
      std::cerr << "tap setup error: " << err << "\n";
      return 1;
    }
  }
  for (const auto& raw_t : cli_taps) {
    TapCliSpec ts;
    if (!ParseTapCli(raw_t, ts, err) || !install_tap(ts.stage_id, ts.rate_hz, ts.out_path)) {
      std::cerr << "tap setup error: " << err << "\n";
      return 1;
    }
  }

  std::unique_ptr<muon::io::CsvMetricsSink> metrics_sink;
  if (!metrics_out.empty()) {
    metrics_sink = std::make_unique<muon::io::CsvMetricsSink>(metrics_out);
    pipe->SetTelemetrySink(metrics_sink.get());
  }

  if (!pipe->Run(err)) {
    std::cerr << "pipeline execution error: " << err << "\n";
    return 1;
  }

  for (const auto& tf : tap_files) {
    std::lock_guard<std::mutex> lock(tf->mu);
    if (tf->ofs.is_open()) {
      tf->ofs.flush();
      tf->ofs.close();
    }
  }
  if (metrics_sink && !metrics_sink->Flush(err)) {
    std::cerr << "metrics write error: " << err << "\n";
    return 1;
  }
  WarnIfOverlayUnused(cond_flags, pipe->conditions_receipt());

  const auto dstats = pipe->DepotStats();
  nlohmann::json report{
      {"pipeline", pipe->config().name},
      {"stages_executed", pipe->execution_order()},
      {"conditions_receipt", ReceiptToSummaryJson(pipe->conditions_receipt())},
      {"exposure_epochs_count", pipe->exposure_epochs().size()},
      {"depot",
       {{"readout_acquired", dstats.readout_acquired},
        {"readout_recycled", dstats.readout_recycled},
        {"readout_active", dstats.readout_active},
        {"event_acquired", dstats.event_acquired},
        {"event_recycled", dstats.event_recycled},
        {"event_active", dstats.event_active}}},
  };
  try {
    if (!pipe->provenance_json().empty()) {
      report["provenance"] = nlohmann::json::parse(pipe->provenance_json());
    }
  } catch (...) {
  }
  nlohmann::json st_arr = nlohmann::json::array();
  for (const auto& ms : pipe->MetricsSnapshots()) {
    nlohmann::json col_arr = nlohmann::json::array();
    for (const auto& oc : ms.output_columns) {
      col_arr.push_back({{"tag", oc.tag}, {"type", oc.type_name}, {"rows", oc.rows}});
    }
    nlohmann::json cg_obj = nlohmann::json::object();
    for (const auto& cg : ms.custom_gauges) cg_obj[cg.name] = cg.value;
    nlohmann::json ph_arr = nlohmann::json::array();
    for (const auto& ph : ms.physics_hists) {
      ph_arr.push_back({{"name", ph.name},
                        {"min_val", ph.min_val},
                        {"max_val", ph.max_val},
                        {"entries", ph.entries},
                        {"underflow", ph.underflow},
                        {"overflow", ph.overflow},
                        {"bins", ph.bins}});
    }
    st_arr.push_back({{"stage_id", ms.stage_id},
                      {"stage_type", ms.stage_type},
                      {"frames_in", ms.frames_in},
                      {"frames_out", ms.frames_out},
                      {"rows_in", ms.rows_in},
                      {"rows_out", ms.rows_out},
                      {"p50_exec_us", ms.p50_exec_us},
                      {"p95_exec_us", ms.p95_exec_us},
                      {"p99_exec_us", ms.p99_exec_us},
                      {"custom_gauges", std::move(cg_obj)},
                      {"physics_hists", std::move(ph_arr)},
                      {"output_columns", std::move(col_arr)},
                      {"tap_received", ms.tap_received},
                      {"tap_delivered", ms.tap_delivered},
                      {"tap_dropped", ms.tap_dropped}});
  }
  report["metrics"] = std::move(st_arr);
  std::cout << report.dump(2) << '\n';
  return 0;
}

int HandleListStages(const std::vector<std::string>& plugins) {
  std::string err;
  auto& reg = muon::pipeline::StageRegistry::Instance();
  for (const auto& p : plugins) {
    if (!reg.LoadPlugin(p, err)) {
      std::cerr << "plugin error: " << err << "\n";
      return 1;
    }
  }
  for (const auto& d : reg.ListDescriptors()) {
    std::cout << d.type << " [" << muon::pipeline::NodeKindName(d.kind) << "] - "
              << d.description << "\n";
  }
  return 0;
}

int HandleInspect(const std::string& file_path) {
  std::string err;
  const std::string ext = std::filesystem::path(file_path).extension().string();
  if (ext == ".edm") {
    muon::io::EdmInspectSummary info;
    if (!muon::io::InspectEdmFile(file_path, info, err)) {
      std::cerr << "inspect error: " << err << "\n";
      return 1;
    }
    nlohmann::json cols = nlohmann::json::array();
    for (const auto& c : info.columns) {
      cols.push_back({{"slot", c.slot},
                      {"tag", c.tag},
                      {"type", c.type_name},
                      {"owner", c.owner_stage}});
    }
    nlohmann::json j{
        {"format", "edm"},
        {"file", info.file_path},
        {"byte_size", info.byte_size},
        {"version", info.format_version},
        {"frame_count", info.frame_count},
        {"has_provenance", info.has_provenance},
        {"columns", std::move(cols)},
    };
    if (info.has_provenance && !info.provenance_json.empty()) {
      try {
        j["provenance"] = nlohmann::json::parse(info.provenance_json);
      } catch (...) {
        j["provenance_raw"] = info.provenance_json;
      }
    }
    std::cout << j.dump(2) << '\n';
    return 0;
  }
  if (ext == ".mcap") {
    muon::io::McapInspectSummary info;
    if (!muon::io::InspectMcapFile(file_path, info, err)) {
      std::cerr << "inspect error: " << err << "\n";
      return 1;
    }
    nlohmann::json j{
        {"format", "mcap"},
        {"file", info.file_path},
        {"byte_size", info.byte_size},
        {"profile", info.format_id},
        {"run_id", info.run_id},
        {"total_messages", info.total_messages},
        {"raw_frame_messages", info.raw_frame_messages},
        {"clock_corr_messages", info.clock_corr_messages},
        {"raw_bytes_total", info.raw_bytes_total},
        {"fx3_frames", info.fx3_frames},
        {"has_conditions_bundle", info.has_conditions_bundle},
        {"conditions_bundle_bytes", info.conditions_bundle_bytes},
        {"topics", info.topics},
    };
    if (!info.provenance_json.empty()) {
      try {
        j["provenance"] = nlohmann::json::parse(info.provenance_json);
      } catch (...) {
        j["provenance_raw"] = info.provenance_json;
      }
    }
    std::cout << j.dump(2) << '\n';
    return 0;
  }
  if (ext == ".arrow" || ext == ".ipc" || ext == ".feather") {
    muon::io::ArrowIpcInspectSummary info;
    if (!muon::io::InspectArrowIpcFile(file_path, info, err)) {
      std::cerr << "inspect error: " << err << "\n";
      return 1;
    }
    nlohmann::json j{
        {"format", "arrow"},
        {"file", info.file_path},
        {"byte_size", info.byte_size},
        {"row_count", info.row_count},
        {"coordinate_frame", info.coordinate_frame},
        {"pose_source", info.pose_source},
        {"columns", info.column_names},
    };
    if (!info.provenance_json.empty()) {
      try {
        j["provenance"] = nlohmann::json::parse(info.provenance_json);
      } catch (...) {
        j["provenance_raw"] = info.provenance_json;
      }
    }
    std::cout << j.dump(2) << '\n';
    return 0;
  }

  muon::io::DatInspectSummary info;
  if (!muon::io::InspectDatFile(file_path, info, err)) {
    std::cerr << "inspect error: " << err << "\n";
    return 1;
  }
  nlohmann::json j{
      {"format", "fx3_dat"},
      {"file", info.file_path},
      {"byte_size", info.byte_size},
      {"fx3_frames", info.fx3_frames},
      {"status_frames", info.status_frames},
      {"crc_errors", info.crc_errors},
      {"continuity_gaps", info.continuity_gaps},
      {"timestamp_wraps", info.timestamp_wraps},
      {"observed_mode", info.observed_mode},
  };
  std::cout << j.dump(2) << '\n';
  return 0;
}

std::string ResolveDefaultTopologyConfig(const std::string& requested) {
  return muon::cli::ResolveTopologyConfigPath(requested);
}

std::vector<std::string> CollectInputFiles(const std::string& input_path, std::size_t max_segments) {
  std::vector<std::string> files;
  std::error_code ec;
  if (std::filesystem::is_directory(input_path, ec)) {
    std::vector<std::string> mcaps;
    std::vector<std::string> edms;
    std::vector<std::string> dats;
    for (const auto& entry : std::filesystem::directory_iterator(input_path, ec)) {
      if (!entry.is_regular_file(ec)) continue;
      const std::string ext = entry.path().extension().string();
      if (ext == ".mcap") {
        mcaps.push_back(entry.path().string());
      } else if (ext == ".edm") {
        edms.push_back(entry.path().string());
      } else if (ext == ".dat") {
        dats.push_back(entry.path().string());
      }
    }
    std::sort(mcaps.begin(), mcaps.end());
    std::sort(edms.begin(), edms.end());
    std::sort(dats.begin(), dats.end());
    if (!mcaps.empty()) {
      files = std::move(mcaps);
    } else if (!edms.empty()) {
      files = std::move(edms);
    } else {
      files = std::move(dats);
    }
  } else if (!input_path.empty()) {
    files.push_back(input_path);
  }
  if (max_segments > 0U && files.size() > max_segments) files.resize(max_segments);
  return files;
}

bool CompileSingleFilePipeline(const std::string& config_path,
                               const std::string& file_path,
                               const UniformCondCliFlags& cond_flags,
                               const std::string& until_stage,
                               std::unique_ptr<muon::pipeline::CompiledPipeline>& pipe_out,
                               std::string& err_out) {
  muon::pipeline::PipelineConfig cfg;
  if (!muon::pipeline::LoadPipelineConfigFromToml(config_path, cfg, err_out)) return false;

  const std::string ext = std::filesystem::path(file_path).extension().string();
  cfg.sources[0].path = file_path;
  if (ext == ".edm") {
    cfg.sources[0].kind = "edm";
  } else if (ext == ".mcap") {
    cfg.sources[0].kind = "mcap";
  } else {
    cfg.sources[0].kind = "raw_dat";
  }

  muon::pipeline::CompileOptions opts;
  opts.until_stage = until_stage;
  opts.allow_provenance_mismatch = cond_flags.allow_provenance_mismatch;
  if (cond_flags.HasAnyOverride()) {
    v3::ConditionsBindingConfig bind;
    if (!cond_flags.BuildBinding(cfg.conditions.binding, bind, err_out)) return false;
    opts.override_conditions_binding = std::move(bind);
  }
  auto tun = cfg.tuning;
  if (!cond_flags.ApplyTuning(tun, err_out)) return false;
  opts.override_tuning = tun;

  if (ext == ".edm") {
    muon::io::EdmInspectSummary einfo;
    if (!muon::io::InspectEdmFile(file_path, einfo, err_out)) {
      return false;
    }
    std::unordered_set<std::string> present_tags;
    for (const auto& cs : einfo.columns) {
      present_tags.insert(cs.tag);
    }
    std::optional<std::size_t> last_present;
    for (std::size_t i = 0U; i < cfg.stages.size(); ++i) {
      auto st = muon::pipeline::StageRegistry::Instance().Create(cfg.stages[i].type);
      if (!st) continue;
      const auto desc = st->Describe();
      bool has_outputs = false;
      bool all_present = true;
      for (const auto& p : desc.ports) {
        if (!p.is_output || !p.required) continue;
        has_outputs = true;
        const std::string eff_tag =
            muon::pipeline::ResolveEffectivePortTag(cfg.stages[i], desc, p.port);
        if (present_tags.count(eff_tag) == 0U) {
          all_present = false;
          break;
        }
      }
      if (has_outputs && all_present) {
        last_present = i;
      }
    }
    if (!last_present.has_value()) {
      err_out = "edm file '" + file_path + "' does not contain any complete stage output";
      return false;
    }
    if (*last_present + 1U >= cfg.stages.size()) {
      err_out = "edm file '" + file_path +
                "' already contains final stage output (no downstream stage to resume)";
      return false;
    }
    opts.from_stage = cfg.stages[*last_present + 1U].id;
    opts.resume_source = std::make_shared<muon::io::EdmFileSource>(file_path);
    opts.preattached_sources[cfg.sources[0].id] = opts.resume_source;
    return muon::pipeline::PipelineCompiler::Compile(cfg, opts, pipe_out, err_out);
  }

  for (const auto& s : cfg.sources) {
    if (s.path.empty()) continue;
    auto src = muon::io::CreateDataSourceFromSpec(s, err_out);
    if (!src) return false;
    ConfigureRawDatSourceTiming(src, cond_flags);
    opts.preattached_sources[s.id] = src;
  }

  return muon::pipeline::PipelineCompiler::Compile(cfg, opts, pipe_out, err_out);
}

int HandleAlign(const std::string& input_path,
                const std::string& config_path,
                const std::string& output_json,
                const std::string& out_candidate,
                const UniformCondCliFlags& cond_flags,
                const std::string& trigger_reason,
                std::int64_t valid_from_utc_ns,
                bool force_candidate,
                std::size_t max_iterations,
                std::size_t max_segments,
                std::size_t target_tracks,
                bool from_base_survey = false) {
  const std::string cfg_path = ResolveDefaultTopologyConfig(config_path);
  const auto all_files = CollectInputFiles(input_path, 0U);
  const std::size_t files_available = all_files.size();
  auto files = all_files;
  if (max_segments > 0U && files.size() > max_segments) files.resize(max_segments);
  if (files.empty()) {
    std::cerr << "align error: no .mcap/.dat files found at '" << input_path << "'\n";
    return 1;
  }

  std::string err;
  muon::calibration::AlignmentCalibrationOptions opts{};
  opts.input_files = files;
  opts.config_path = cfg_path;
  opts.detector_model = cond_flags.detector_model;
  if (cond_flags.HasAnyOverride()) {
    muon::pipeline::PipelineConfig base_cfg;
    if (!muon::pipeline::LoadPipelineConfigFromToml(cfg_path, base_cfg, err)) {
      std::cerr << "align config error: " << err << "\n";
      return 1;
    }
    v3::ConditionsBindingConfig bind{};
    if (!cond_flags.BuildBinding(base_cfg.conditions.binding, bind, err)) {
      std::cerr << "align error: " << err << "\n";
      return 1;
    }
    opts.conditions_binding = std::move(bind);
  }
  opts.dut_layers = ParseChamberListCsv(cond_flags.dut_layers_csv);
  opts.disabled_layers = ParseChamberListCsv(cond_flags.disabled_layers_csv);
  opts.hot_mask_spec = cond_flags.hot_mask_spec;
  opts.hot_strip_occupancy_limit = cond_flags.hot_strip_occ_limit;
  opts.clip_box = cond_flags.clip_box;
  if (!ParseMountRotationCsv(
          cond_flags.mount_rotation_csv, opts.has_mount_rotation_deg, opts.mount_rotation_deg,
          err)) {
    std::cerr << "align error: " << err << "\n";
    return 1;
  }
  opts.trigger_reason = trigger_reason.empty() ? "manual_calibration" : trigger_reason;
  opts.valid_from_utc_ns = valid_from_utc_ns;
  opts.max_iterations = max_iterations;
  opts.target_tracks = target_tracks;
  opts.out_candidate_file_or_dir = output_json;
  opts.out_candidate_overlay_db =
      out_candidate.empty() ? std::string{} : v3::ResolveConditionsDbFilePath(out_candidate, true);
  opts.force_candidate = force_candidate;
  opts.from_base_survey = from_base_survey;
  opts.source_factory = [cond_flags](const muon::pipeline::SourceSpec& s, std::string& e) {
    auto src = muon::io::CreateDataSourceFromSpec(s, e);
    if (src) ConfigureRawDatSourceTiming(src, cond_flags);
    return src;
  };

  const auto rep = muon::calibration::RunAlignmentCalibration(opts);
  if (!rep.ok) {
    const nlohmann::json ej{{"ok", false}, {"command", "align"}, {"error", rep.error}};
    std::cout << ej.dump(2) << "\n";
    std::cerr << "align error: " << rep.error << "\n";
    return 1;
  }
  const auto& pay = rep.solution.payload;
  nlohmann::json layers = nlohmann::json::array();
  for (const auto& le : pay.layers) {
    layers.push_back({
        {"layer", le.layer},
        {"dx_mm", le.dx_mm},
        {"dy_mm", le.dy_mm},
        {"dz_mm", le.dz_mm},
        {"dphi_rad", le.dphi_rad},
        {"dphi_mrad", le.dphi_rad * 1000.0},
        {"sigma_dx_mm", le.sigma_dx_mm},
        {"sigma_dy_mm", le.sigma_dy_mm},
        {"sigma_dphi_rad", le.sigma_dphi_rad},
        {"mean_res_x_before_mm", le.mean_res_x_before_mm},
        {"mean_res_x_after_mm", le.mean_res_x_after_mm},
        {"mean_res_y_before_mm", le.mean_res_y_before_mm},
        {"mean_res_y_after_mm", le.mean_res_y_after_mm},
    });
  }
  const std::size_t files_processed =
      (rep.files_processed > 0U) ? rep.files_processed : files.size();
  std::string stop_reason = rep.stop_reason;
  if (stop_reason != "target_tracks_reached" && max_segments > 0U &&
      files_available > files.size()) {
    stop_reason = "max_segments_reached";
  }
  const nlohmann::json j{
      {"ok", pay.tracks_used > 0U},
      {"schema_version", pay.schema_version},
      {"detector_model", pay.detector_model},
      {"geometry_epoch_id", pay.geometry_epoch_id},
      {"trigger_reason", pay.trigger_reason},
      {"layer_count", pay.layer_count},
      {"pinned_translation_layers", pay.pinned_translation_layers},
      {"pinned_rotation_layers", pay.pinned_rotation_layers},
      {"files_available", files_available},
      {"files_processed", files_processed},
      {"stop_reason", stop_reason},
      {"tracks_used", pay.tracks_used},
      {"iterations_run", pay.iterations_run},
      {"converged", pay.converged},
      {"shadow_canary_passed", pay.shadow_canary_passed},
      {"shadow_canary_reason", pay.shadow_canary_reason},
      {"condition_number", pay.condition_number},
      {"rms_residual_before_mm", pay.rms_residual_before_mm},
      {"rms_residual_after_mm", pay.rms_residual_after_mm},
      {"quality_grade", rep.quality_grade},
      {"candidate_written", rep.candidate_written},
      {"written_file", rep.written_file},
      {"payload_sha256", rep.blob_sha256},
      {"upstream_conditions", rep.upstream_conditions},
      {"layers", std::move(layers)},
  };
  std::cout << j.dump(2) << "\n";
  return pay.tracks_used > 0U ? 0 : 1;
}

class MemoryTrackExportCollector final : public muon::pipeline::IDataSink {
 public:
  explicit MemoryTrackExportCollector(std::vector<muon::edm::Track>& tracks) : tracks_(tracks) {}
  [[nodiscard]] std::string_view Name() const noexcept override {
    return "MemoryTrackExportCollector";
  }
  [[nodiscard]] bool Open(const muon::edm::BatchSchema& schema, std::string& err) override {
    tr_slot_ = schema.FindSlot("tracks.world");
    if (tr_slot_ == muon::edm::kInvalidSlotId) tr_slot_ = schema.FindSlot("tracks");
    if (tr_slot_ == muon::edm::kInvalidSlotId) {
      for (const auto& sp : schema.specs()) {
        if (sp.type_name == muon::edm::Track::kTypeName) {
          tr_slot_ = sp.slot;
          break;
        }
      }
    }
    if (tr_slot_ == muon::edm::kInvalidSlotId) {
      err = "no Track column in pipeline output";
      return false;
    }
    return true;
  }
  [[nodiscard]] bool Consume(const muon::edm::BatchFrame& frame, std::string&) override {
    if (!frame.SlotWritten(tr_slot_)) return true;
    for (const auto& t : frame.ConstColumn<muon::edm::Track>(tr_slot_).rows()) {
      tracks_.push_back(t);
    }
    return true;
  }
  [[nodiscard]] bool Close(std::string&) override { return true; }

 private:
  std::vector<muon::edm::Track>& tracks_;
  muon::edm::SlotId tr_slot_{muon::edm::kInvalidSlotId};
};

std::uint64_t GetFileMtimeUtcNs(const std::string& path) noexcept {
  struct stat st {};
  if (::stat(path.c_str(), &st) != 0 || st.st_mtim.tv_sec < 0) return 0U;
  return static_cast<std::uint64_t>(st.st_mtim.tv_sec) * 1000000000ULL +
         static_cast<std::uint64_t>(std::max<long>(0L, st.st_mtim.tv_nsec));
}

bool ParseIso8601UtcNs(std::string_view sv, std::uint64_t& out_ns) noexcept {
  if (sv.size() < 19U) return false;
  int yr = 0, mo = 0, dy = 0, hh = 0, mm = 0, ss = 0;
  char sep = 0;
  if (std::sscanf(std::string(sv.substr(0, 19)).c_str(), "%4d-%2d-%2d%c%2d:%2d:%2d", &yr, &mo,
                  &dy, &sep, &hh, &mm, &ss) != 7) {
    return false;
  }
  if (sep != 'T' && sep != 't' && sep != ' ') return false;
  std::tm tm_val{};
  tm_val.tm_year = yr - 1900;
  tm_val.tm_mon = mo - 1;
  tm_val.tm_mday = dy;
  tm_val.tm_hour = hh;
  tm_val.tm_min = mm;
  tm_val.tm_sec = ss;
  const std::time_t epoch_s = ::timegm(&tm_val);
  if (epoch_s <= 0) return false;
  out_ns = static_cast<std::uint64_t>(epoch_s) * 1000000000ULL;
  return true;
}

bool LoadTimeManifestCsv(const std::string& path,
                         std::unordered_map<std::string, std::uint64_t>& out_map,
                         std::string& err) {
  out_map.clear();
  if (path.empty()) return true;
  std::ifstream ifs(path);
  if (!ifs.is_open()) {
    err = "failed to open --time-manifest file: " + path;
    return false;
  }
  auto trim = [](std::string s) {
    std::size_t b = 0U;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    std::size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1U]))) --e;
    s = s.substr(b, e - b);
    if (s.size() >= 2U && s.front() == '"' && s.back() == '"') s = s.substr(1U, s.size() - 2U);
    return s;
  };
  std::string line;
  int file_col = 0, ts_col = 1;
  bool parsed_header = false;
  while (std::getline(ifs, line)) {
    if (line.empty() || line[0] == '#') continue;
    std::vector<std::string> cols;
    std::stringstream ss(line);
    std::string item;
    while (std::getline(ss, item, ',')) cols.push_back(trim(item));
    if (cols.size() < 2U) continue;
    if (!parsed_header) {
      parsed_header = true;
      bool is_header = false;
      for (std::size_t i = 0U; i < cols.size(); ++i) {
        std::string lo = cols[i];
        std::transform(lo.begin(), lo.end(), lo.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (lo == "source_file" || lo == "rel_path" || lo == "file" || lo == "filename" ||
            lo == "path") {
          file_col = static_cast<int>(i);
          is_header = true;
        } else if (lo == "start_utc_ns" || lo == "utc_timestamp_ns" || lo == "mtime_utc_ns" ||
                   lo == "utc_ns" || lo == "start_utc" || lo == "mtime_utc" ||
                   lo == "timestamp_utc_ns") {
          ts_col = static_cast<int>(i);
          is_header = true;
        }
      }
      if (is_header) continue;
    }
    if (file_col >= static_cast<int>(cols.size()) || ts_col >= static_cast<int>(cols.size())) {
      continue;
    }
    const std::string& key = cols[static_cast<std::size_t>(file_col)];
    const std::string& val = cols[static_cast<std::size_t>(ts_col)];
    if (key.empty() || val.empty()) continue;
    std::uint64_t ts_ns = 0U;
    if (!ParseIso8601UtcNs(val, ts_ns)) {
      try {
        ts_ns = std::stoull(val);
        if (ts_ns > 1000000000ULL && ts_ns < 100000000000ULL) ts_ns *= 1000000000ULL;
        else if (ts_ns >= 1000000000000ULL && ts_ns < 1000000000000000ULL) ts_ns *= 1000000ULL;
      } catch (...) {
        err = "invalid timestamp '" + val + "' for '" + key + "' in --time-manifest";
        return false;
      }
    }
    out_map[key] = ts_ns;
  }
  return true;
}

int HandleExport(const std::string& input_path,
                 const std::string& config_path,
                 const std::string& output_path,
                 const std::string& format_arg,
                 const UniformCondCliFlags& cond_flags,
                 const std::string& working_point) {
  const auto t0 = std::chrono::steady_clock::now();
  const std::string cfg_path = ResolveDefaultTopologyConfig(config_path);
  const auto files = CollectInputFiles(input_path, 0U);
  if (files.empty()) {
    std::cerr << "export error: no input files found at '" << input_path << "'\n";
    return 1;
  }
  if (working_point != "all" && working_point != "tight" && working_point != "mva" &&
      working_point != "mva_guarded") {
    std::cerr << "export error: unsupported --working-point '" << working_point << "'\n";
    return 1;
  }

  std::string fmt = format_arg;
  if (fmt.empty() || fmt == "auto") {
    std::string ext = std::filesystem::path(output_path).extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (ext == ".csv") fmt = "csv";
    else if (ext == ".json") fmt = "json";
    else if (ext == ".svg") fmt = "svg";
    else if (ext == ".parquet") fmt = "parquet";
    else if (ext == ".root") fmt = "root";
    else fmt = "arrow";
  }
  if (fmt != "arrow" && fmt != "csv" && fmt != "json" && fmt != "svg" && fmt != "parquet" &&
      fmt != "root") {
    std::cerr << "export error: unsupported format '" << fmt
              << "' (expected arrow|csv|json|svg|parquet|root)\n";
    return 1;
  }
  if (!muon::io::IsExportFormatCompiled(fmt)) {
    muon::io::DatasetExportRequest probe{};
    probe.format = fmt;
    probe.output_path = output_path;
    const auto probe_res = muon::io::ExportDatasetToFile(probe);
    std::cerr << "export error: " << probe_res.error << "\n";
    return 1;
  }

  std::string err;
  std::unordered_map<std::string, std::uint64_t> time_manifest;
  if (!LoadTimeManifestCsv(cond_flags.time_manifest, time_manifest, err)) {
    std::cerr << "export error: " << err << "\n";
    return 1;
  }

  std::error_code rel_ec;
  const std::filesystem::path base_in(input_path);
  const bool input_is_dir = std::filesystem::is_directory(base_in, rel_ec);
  const std::int64_t tz_offset_ns =
      static_cast<std::int64_t>(std::llround(cond_flags.tz_offset_hours * 3600.0)) * 1000000000LL;
  constexpr std::uint64_t kUtcEpochFloorNs = 1000000000000000000ULL;

  std::vector<muon::io::ArrowExportTrackRow> all_rows;
  nlohmann::json file_manifest_arr = nlohmann::json::array();
  nlohmann::json receipt_json = nlohmann::json::object();
  v3::ConditionsReceipt accum_receipt{};
  std::string provenance_json;
  std::array<double, 3> resolved_mount_rot{{0.0, 0.0, 0.0}};
  bool any_cli_rot = false;
  bool any_station_extrinsics = false;
  std::size_t epoch_offset = 0U;

  for (std::size_t fi = 0U; fi < files.size(); ++fi) {
    const auto& f = files[fi];
    const std::filesystem::path fp(f);
    const std::string ext = fp.extension().string();
    std::vector<muon::edm::Track> file_tracks;
    bool handled_direct_edm = false;
    std::string file_prov_json;
    std::optional<v3::ConditionsReceipt> file_receipt;

    if (ext == ".edm") {
      muon::io::EdmInspectSummary einfo;
      if (!muon::io::InspectEdmFile(f, einfo, err)) {
        std::cerr << "export edm inspect error (" << f << "): " << err << "\n";
        return 1;
      }
      bool has_tracks_world = false;
      bool has_tracks = false;
      for (const auto& cs : einfo.columns) {
        if (cs.tag == "tracks.world") has_tracks_world = true;
        if (cs.tag == "tracks") has_tracks = true;
      }
      if (has_tracks_world || has_tracks) {
        const bool has_cli_transforms =
            cond_flags.HasExplicitMountRotation() || cond_flags.HasAnyOverride();
        if (!has_cli_transforms) {
          const std::string track_col_tag = has_tracks_world ? "tracks.world" : "tracks";
          muon::io::EdmFileSource esrc(f);
          muon::edm::BatchSchema eschema;
          if (!esrc.DeclareOutputColumns(eschema, "edm_input", err) ||
              !esrc.Open(eschema, err)) {
            std::cerr << "export edm open error (" << f << "): " << err << "\n";
            return 1;
          }
          const auto tr_slot = eschema.FindSlot(track_col_tag);
          muon::edm::BatchFrame frame(eschema);
          while (true) {
            std::uint64_t bid = 0U, seq = 0U, ekey = 0U;
            bool eof = false;
            if (!esrc.NextBatch(frame, bid, seq, ekey, eof, err)) {
              esrc.Close();
              std::cerr << "export edm read error (" << f << "): " << err << "\n";
              return 1;
            }
            if (eof) break;
            if (tr_slot != muon::edm::kInvalidSlotId && frame.SlotWritten(tr_slot)) {
              const auto& tbl = frame.ConstColumn<muon::edm::Track>(tr_slot);
              file_tracks.insert(file_tracks.end(), tbl.rows().begin(), tbl.rows().end());
            }
          }
          esrc.Close();
          file_prov_json =
              !einfo.provenance_json.empty() ? einfo.provenance_json : esrc.SourceProvenanceJson();
          if (has_tracks_world) {
            bool ep_site_differs_from_level = false;
            std::string ext_auth_status;
            const auto pj = nlohmann::json::parse(file_prov_json, nullptr, false);
            if (!pj.is_discarded() && pj.is_object()) {
              if (pj.contains("exposure_epochs") && pj["exposure_epochs"].is_array()) {
                for (const auto& ep : pj["exposure_epochs"]) {
                  if (!ep.is_object() || !ep.contains("T_site_from_det") ||
                      !ep.contains("T_level_from_det")) {
                    continue;
                  }
                  const auto& ts = ep["T_site_from_det"];
                  const auto& tl = ep["T_level_from_det"];
                  if (ts.contains("q_xyzw") && tl.contains("q_xyzw") &&
                      ts["q_xyzw"].is_array() && tl["q_xyzw"].is_array() &&
                      ts["q_xyzw"].size() == 4U && tl["q_xyzw"].size() == 4U) {
                    for (std::size_t k = 0U; k < 4U; ++k) {
                      if (std::abs(ts["q_xyzw"][k].get<double>() -
                                   tl["q_xyzw"][k].get<double>()) > 1e-9) {
                        ep_site_differs_from_level = true;
                      }
                    }
                  }
                  if (ts.contains("t_m") && tl.contains("t_m") &&
                      ts["t_m"].is_array() && tl["t_m"].is_array() &&
                      ts["t_m"].size() == 3U && tl["t_m"].size() == 3U) {
                    for (std::size_t k = 0U; k < 3U; ++k) {
                      if (std::abs(ts["t_m"][k].get<double>() -
                                   tl["t_m"][k].get<double>()) > 1e-9) {
                        ep_site_differs_from_level = true;
                      }
                    }
                  }
                }
              }
              if (pj.contains("layers") && pj["layers"].is_object()) {
                const auto& layers = pj["layers"];
                const nlohmann::json* rec_layer = nullptr;
                if (layers.contains("L2_recon") && layers["L2_recon"].is_object() &&
                    layers["L2_recon"].contains("receipts")) {
                  rec_layer = &layers["L2_recon"];
                } else if (layers.contains("L1_preprocess") &&
                           layers["L1_preprocess"].is_object() &&
                           layers["L1_preprocess"].contains("receipts")) {
                  rec_layer = &layers["L1_preprocess"];
                }
                if (rec_layer != nullptr && (*rec_layer)["receipts"].is_array()) {
                  for (const auto& re : (*rec_layer)["receipts"]) {
                    if (re.is_object() &&
                        re.value("condition_type", std::string{}) == "station.extrinsics") {
                      ext_auth_status = re.value("authority_status", std::string{});
                      break;
                    }
                  }
                }
              }
            }
            if (ext_auth_status == "EPHEMERAL_OVERRIDE") {
              any_cli_rot = true;
            } else if (ep_site_differs_from_level &&
                       (ext_auth_status == "AUTHORITATIVE_STORE" ||
                        ext_auth_status == "CANDIDATE_OVERLAY" ||
                        ext_auth_status.empty())) {
              any_station_extrinsics = true;
            }
          }
          handled_direct_edm = true;
        } else {
          if (!has_tracks) {
            std::cerr << "export error (" << f
                      << "): --mount-rotation / conditions overrides require detector-frame "
                         "'tracks' column in '"
                      << f << "'\n";
            return 1;
          }
          const bool explicit_cond_source =
              !config_path.empty() || !cond_flags.detector_model.empty() ||
              !cond_flags.db_path.empty() || !cond_flags.conditions_package.empty() ||
              !cond_flags.site_config_dir.empty() || !cond_flags.bind_file.empty();
          muon::pipeline::PipelineConfig cfg;
          if (!config_path.empty()) {
            const std::string resolved_cfg = ResolveDefaultTopologyConfig(config_path);
            if (!muon::pipeline::LoadPipelineConfigFromToml(resolved_cfg, cfg, err)) {
              std::cerr << "export config error: " << err << "\n";
              return 1;
            }
          }
          v3::ConditionsBindingConfig bind{};
          if (!cond_flags.BuildBinding(cfg.conditions.binding, bind, err)) {
            std::cerr << "export conditions error: " << err << "\n";
            return 1;
          }
          if (!explicit_cond_source) {
            bind.spec.defaults.missing_policy = v3::MissingPolicy::kAllowSyntheticDefaults;
          }

          std::unique_ptr<v3::ConditionsProvider> prov;
          if (!v3::ConditionsProvider::Open(bind, prov, err)) {
            std::cerr << "export conditions provider error: " << err << "\n";
            return 1;
          }
          bool has_rot = false;
          std::array<double, 3> cli_rot{0.0, 0.0, 0.0};
          if (!ParseMountRotationCsv(cond_flags.mount_rotation_csv, has_rot, cli_rot, err)) {
            std::cerr << "export error: " << err << "\n";
            return 1;
          }
          const double grace_s = (cond_flags.pre_iov_grace_s >= 0.0)
                                     ? cond_flags.pre_iov_grace_s
                                     : cfg.conditions.tuning.pre_iov_grace_s;
          std::int64_t fallback_ts_ns = 0;
          if (!einfo.provenance_json.empty()) {
            const auto pj = nlohmann::json::parse(einfo.provenance_json, nullptr, false);
            if (!pj.is_discarded() && pj.is_object() &&
                pj.contains("exposure_epochs") && pj["exposure_epochs"].is_array() &&
                !pj["exposure_epochs"].empty() &&
                pj["exposure_epochs"][0].contains("valid_from_utc_ns")) {
              fallback_ts_ns = pj["exposure_epochs"][0].value("valid_from_utc_ns", 0LL);
            }
          }

          muon::io::EdmFileSource esrc(f);
          muon::edm::BatchSchema eschema;
          if (!esrc.DeclareOutputColumns(eschema, "edm_input", err) ||
              !esrc.Open(eschema, err)) {
            std::cerr << "export edm open error (" << f << "): " << err << "\n";
            return 1;
          }
          const auto tr_slot = eschema.FindSlot("tracks");
          muon::edm::BatchFrame frame(eschema);
          std::shared_ptr<const v3::ConditionsSlice> first_slice;
          std::vector<muon::pipeline::ReprojectedExportEpoch> export_epochs;
          std::map<std::pair<std::uint32_t, std::string>, std::uint32_t> epoch_key_to_idx;
          bool any_pre_iov_clamp = false;
          bool any_use_cli_override = false;
          bool any_has_extrinsics = false;
          constexpr std::int64_t kUtcEpochFloorNsLocal = 1000000000000000000LL;
          while (true) {
            std::uint64_t bid = 0U, seq = 0U, ekey = 0U;
            bool eof = false;
            if (!esrc.NextBatch(frame, bid, seq, ekey, eof, err)) {
              esrc.Close();
              std::cerr << "export edm read error (" << f << "): " << err << "\n";
              return 1;
            }
            if (eof) break;
            if (tr_slot == muon::edm::kInvalidSlotId || !frame.SlotWritten(tr_slot)) continue;
            const std::int64_t q_ns = (frame.timestamp_ns() > 0U)
                                          ? static_cast<std::int64_t>(frame.timestamp_ns())
                                          : fallback_ts_ns;
            std::shared_ptr<const v3::ConditionsSlice> slice;
            if (!prov->AcquireSlice(q_ns, slice, err, grace_s)) {
              esrc.Close();
              std::cerr << "export conditions AcquireSlice error (" << f << "): " << err << "\n";
              return 1;
            }
            if (!first_slice) first_slice = slice;
            if (slice &&
                slice->pre_iov_clamp_status == v3::PreIovClampStatus::kClampedForward) {
              any_pre_iov_clamp = true;
            }
            const auto chain = slice ? slice->GetDerived<v3::StationFrameChain>() : nullptr;
            if (chain && chain->has_extrinsics) {
              any_has_extrinsics = true;
            }
            const bool use_override =
                has_rot && (chain == nullptr || !chain->has_extrinsics);
            if (use_override) any_use_cli_override = true;
            std::array<double, 9> mat{{1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0}};
            std::array<double, 3> origin_mm{{0.0, 0.0, 0.0}};
            if (!use_override && chain != nullptr) {
              const auto& m = chain->T_site_from_det.matrix_4x4;
              mat = {{m[0], m[1], m[2], m[4], m[5], m[6], m[8], m[9], m[10]}};
              origin_mm = {{chain->T_site_from_det.t_m[0] * 1000.0,
                            chain->T_site_from_det.t_m[1] * 1000.0,
                            chain->T_site_from_det.t_m[2] * 1000.0}};
            }
            const std::string slice_digest =
                slice ? slice->slice_digest_sha256 : std::string{};
            const auto& tbl = frame.ConstColumn<muon::edm::Track>(tr_slot);
            for (auto tr : tbl.rows()) {
              const std::uint32_t up_ep_idx = tr.exposure_epoch_idx;
              const std::pair<std::uint32_t, std::string> ep_key{up_ep_idx, slice_digest};
              std::uint32_t new_ep_idx = 0U;
              const auto eit = epoch_key_to_idx.find(ep_key);
              std::int64_t ts_ns = q_ns;
              const std::int64_t tr_t0 = static_cast<std::int64_t>(tr.t0_ns);
              if (tr_t0 > 0 &&
                  (q_ns == 0 || q_ns < kUtcEpochFloorNsLocal || tr_t0 >= kUtcEpochFloorNsLocal)) {
                ts_ns = tr_t0;
              }
              if (eit == epoch_key_to_idx.end()) {
                new_ep_idx = static_cast<std::uint32_t>(export_epochs.size());
                epoch_key_to_idx.emplace(ep_key, new_ep_idx);
                muon::pipeline::ReprojectedExportEpoch ep_rec{};
                ep_rec.upstream_epoch_idx = up_ep_idx;
                ep_rec.min_ts_ns = ts_ns;
                ep_rec.max_ts_ns = ts_ns;
                ep_rec.slice = slice;
                export_epochs.push_back(std::move(ep_rec));
              } else {
                new_ep_idx = eit->second;
                auto& ep_rec = export_epochs[new_ep_idx];
                if (ts_ns > 0 && (ep_rec.min_ts_ns == 0 || ts_ns < ep_rec.min_ts_ns)) {
                  ep_rec.min_ts_ns = ts_ns;
                }
                if (ts_ns > ep_rec.max_ts_ns) {
                  ep_rec.max_ts_ns = ts_ns;
                }
              }
              tr.exposure_epoch_idx = new_ep_idx;
              if (use_override) {
                muon::recon::TransformTrackToWorldFrame(
                    cli_rot, origin_mm, tr, muon::edm::kTrackFrameWorld);
              } else if (chain != nullptr) {
                muon::recon::TransformTrackMatrixToWorldFrame(
                    mat.data(), origin_mm, tr, muon::edm::kTrackFrameWorld);
              } else {
                tr.frame_id = muon::edm::kTrackFrameWorld;
              }
              file_tracks.push_back(tr);
            }
          }
          esrc.Close();
          if (!first_slice) {
            std::shared_ptr<const v3::ConditionsSlice> slice;
            if (!prov->AcquireSlice(fallback_ts_ns, slice, err, grace_s)) {
              std::cerr << "export conditions AcquireSlice error (" << f << "): " << err << "\n";
              return 1;
            }
            first_slice = slice;
            if (slice &&
                slice->pre_iov_clamp_status == v3::PreIovClampStatus::kClampedForward) {
              any_pre_iov_clamp = true;
            }
            const auto chain = slice ? slice->GetDerived<v3::StationFrameChain>() : nullptr;
            if (chain && chain->has_extrinsics) {
              any_has_extrinsics = true;
            }
            if (has_rot && (chain == nullptr || !chain->has_extrinsics)) {
              any_use_cli_override = true;
            }
          }
          const std::string base_prov =
              !einfo.provenance_json.empty() ? einfo.provenance_json : esrc.SourceProvenanceJson();
          file_prov_json = muon::pipeline::BuildReprojectedEdmProvenanceV1Json(
              base_prov, f, first_slice, export_epochs, any_pre_iov_clamp, any_use_cli_override,
              cli_rot, !explicit_cond_source);
          v3::ConditionsReceipt merged_summary{};
          if (first_slice) {
            muon::pipeline::MergeConditionsReceipt(merged_summary, first_slice->receipt);
          }
          for (const auto& ep_rec : export_epochs) {
            if (ep_rec.slice) {
              muon::pipeline::MergeConditionsReceipt(merged_summary, ep_rec.slice->receipt);
            }
          }
          if (!merged_summary.entries.empty()) {
            file_receipt = std::move(merged_summary);
          }
          if (has_rot) {
            resolved_mount_rot = cli_rot;
            any_cli_rot = true;
          } else if (any_has_extrinsics) {
            any_station_extrinsics = true;
          }
          handled_direct_edm = true;
        }
      }
    }

    if (!handled_direct_edm) {
      std::unique_ptr<muon::pipeline::CompiledPipeline> pipe;
      if (!CompileSingleFilePipeline(cfg_path, f, cond_flags, "", pipe, err)) {
        std::cerr << "export compile error (" << f << "): " << err << "\n";
        return 1;
      }
      auto sink = std::make_shared<MemoryTrackExportCollector>(file_tracks);
      if (!pipe->AttachSink("default", sink, err) || !pipe->Run(err)) {
        std::cerr << "export run error (" << f << "): " << err << "\n";
        return 1;
      }
      file_prov_json = pipe->provenance_json();
      file_receipt = pipe->conditions_receipt();
      bool has_rot = false;
      std::array<double, 3> cli_rot{0.0, 0.0, 0.0};
      if (ParseMountRotationCsv(cond_flags.mount_rotation_csv, has_rot, cli_rot, err) && has_rot) {
        resolved_mount_rot = cli_rot;
        any_cli_rot = true;
      } else {
        bool any_ext = false;
        if (auto slice = pipe->initial_conditions_slice()) {
          if (const auto fc = slice->GetDerived<v3::StationFrameChain>()) {
            if (fc->has_extrinsics) any_ext = true;
          }
        }
        if (!any_ext) {
          for (const auto& ep : pipe->exposure_epochs()) {
            for (int k = 0; k < 4; ++k) {
              if (std::abs(ep.T_site_from_det.q_xyzw[k] - ep.T_level_from_det.q_xyzw[k]) > 1e-9) {
                any_ext = true;
              }
            }
            for (int k = 0; k < 3; ++k) {
              if (std::abs(ep.T_site_from_det.t_m[k] - ep.T_level_from_det.t_m[k]) > 1e-9) {
                any_ext = true;
              }
            }
          }
        }
        if (any_ext) any_station_extrinsics = true;
      }
    }

    const std::size_t file_epoch_count =
        muon::pipeline::MergePipelineProvenanceV1Json(provenance_json, file_prov_json);
    if (file_receipt.has_value() && !file_receipt->entries.empty()) {
      muon::pipeline::MergeConditionsReceipt(accum_receipt, *file_receipt);
    }
    if (epoch_offset > 0U && file_epoch_count > 0U) {
      for (auto& tr : file_tracks) {
        tr.exposure_epoch_idx += static_cast<std::uint32_t>(epoch_offset);
      }
    }
    epoch_offset += file_epoch_count;

    std::string rel_name = fp.filename().string();
    if (input_is_dir) {
      const auto r = std::filesystem::relative(fp, base_in, rel_ec);
      if (!rel_ec && !r.empty()) rel_name = r.generic_string();
    }
    const bool is_native_container = (ext == ".mcap" || ext == ".edm");

    std::uint64_t manifest_base_ns = 0U;
    bool has_manifest = false;
    if (!time_manifest.empty()) {
      if (auto it = time_manifest.find(rel_name); it != time_manifest.end()) {
        manifest_base_ns = it->second;
        has_manifest = true;
      } else if (auto it2 = time_manifest.find(fp.filename().string());
                 it2 != time_manifest.end()) {
        manifest_base_ns = it2->second;
        has_manifest = true;
      } else if (auto it3 = time_manifest.find(f); it3 != time_manifest.end()) {
        manifest_base_ns = it3->second;
        has_manifest = true;
      }
    }
    const std::uint64_t path_raw_ns = muon::io::ParseRunStartUtcNsFromPath(f);
    std::uint64_t path_utc_ns = 0U;
    if (path_raw_ns > 0U) {
      const std::int64_t adj = static_cast<std::int64_t>(path_raw_ns) - tz_offset_ns;
      path_utc_ns = (adj > 0) ? static_cast<std::uint64_t>(adj) : 0U;
    }
    const std::uint64_t mtime_utc_ns = GetFileMtimeUtcNs(f);

    std::uint64_t first_t0 = 0U;
    bool has_first_t0 = false;
    for (const auto& t : file_tracks) {
      if (!has_first_t0 || t.t0_ns < first_t0) {
        first_t0 = t.t0_ns;
        has_first_t0 = true;
      }
    }

    std::string file_quality = "file_mtime_utc";
    std::uint64_t file_base_utc_ns = mtime_utc_ns;
    if (is_native_container && has_first_t0 && first_t0 >= kUtcEpochFloorNs) {
      file_quality = "native_utc";
      file_base_utc_ns = first_t0;
    } else if (has_manifest) {
      file_quality = "manifest_utc";
      file_base_utc_ns = manifest_base_ns;
    } else if (path_utc_ns > 0U) {
      file_quality = "path_utc";
      file_base_utc_ns = path_utc_ns;
    }

    all_rows.reserve(all_rows.size() + file_tracks.size());
    for (const auto& t : file_tracks) {
      muon::io::ArrowExportTrackRow row{};
      row.track = t;
      row.file_index = static_cast<std::uint32_t>(fi);
      row.source_file = rel_name;
      if (is_native_container && t.t0_ns >= kUtcEpochFloorNs) {
        row.utc_timestamp_ns = t.t0_ns;
        row.timestamp_quality = "native_utc";
      } else {
        const std::uint64_t rel_ns =
            (has_first_t0 && t.t0_ns >= first_t0) ? (t.t0_ns - first_t0) : 0U;
        row.utc_timestamp_ns = file_base_utc_ns + rel_ns;
        row.timestamp_quality = file_quality;
      }
      all_rows.push_back(std::move(row));
    }
    file_manifest_arr.push_back({{"file_index", fi},
                                 {"source_file", rel_name},
                                 {"tracks_total", file_tracks.size()},
                                 {"timestamp_quality", file_quality},
                                 {"base_utc_ns", file_base_utc_ns}});
  }

  std::size_t n_tier1_tight = 0U, n_tier2_mva = 0U, n_tier2_guarded = 0U;
  std::vector<muon::io::ArrowExportTrackRow> rows;
  rows.reserve(all_rows.size());
  for (auto& r : all_rows) {
    const auto& t = r.track;
    const bool p_t1 = muon::edm::TrackPassesTier1Tight(t.quality_flags);
    const bool p_t2 = muon::edm::TrackPassesTier2Mva(t.quality_flags);
    const bool p_gd = muon::edm::TrackPassesGuardedMva(t.quality_flags);
    if (p_t1) ++n_tier1_tight;
    if (p_t2) ++n_tier2_mva;
    if (p_gd) ++n_tier2_guarded;
    if (working_point == "tight" && !p_t1) continue;
    if (working_point == "mva" && !p_t2) continue;
    if (working_point == "mva_guarded" && !p_gd) continue;
    rows.push_back(std::move(r));
  }

  const std::string pose_source =
      any_cli_rot ? "cli_mount_rotation"
                  : (any_station_extrinsics ? "station_extrinsics" : "identity");
  if (!accum_receipt.entries.empty()) {
    WarnIfOverlayUnused(cond_flags, accum_receipt);
    receipt_json = ReceiptToSummaryJson(accum_receipt);
  } else if (!provenance_json.empty()) {
    const auto pj = nlohmann::json::parse(provenance_json, nullptr, false);
    if (!pj.is_discarded() && pj.is_object() && pj.contains("layers") &&
        pj["layers"].is_object()) {
      const auto& layers = pj["layers"];
      if (layers.contains("L2_recon") && layers["L2_recon"].is_object() &&
          layers["L2_recon"].contains("receipts")) {
        receipt_json = layers["L2_recon"];
      } else if (layers.contains("L1_preprocess") && layers["L1_preprocess"].is_object() &&
                 layers["L1_preprocess"].contains("receipts")) {
        receipt_json = layers["L1_preprocess"];
      }
    }
  }

  FineQuantileHist1D td_rmse(4000U, 0.0, 40.0);
  FineQuantileHist1D td_theta(1800U, 0.0, 90.0);
  std::size_t n_6p = 0U, n_frame_det = 0U, n_frame_world = 0U;
  for (const auto& r : rows) {
    const auto& t = r.track;
    td_rmse.update(std::hypot(t.rmse_x_mm, t.rmse_y_mm));
    td_theta.update(t.theta_deg);
    if (muon::edm::IsTrackFullPlane(t.quality_flags)) ++n_6p;
    if (t.frame_id == muon::edm::kTrackFrameWorld) ++n_frame_world;
    else ++n_frame_det;
  }
  const std::string coordinate_frame =
      (n_frame_world > 0U && n_frame_det == 0U)
          ? "site_world"
          : ((n_frame_world > 0U && n_frame_det > 0U) ? "mixed" : "detector");

  const auto parent = std::filesystem::path(output_path).parent_path();
  if (!parent.empty()) {
    std::error_code ec;
    std::filesystem::create_directories(parent, ec);
  }

  muon::io::DatasetExportRequest exp_req{};
  exp_req.format = fmt;
  exp_req.output_path = output_path;
  exp_req.run_id = std::filesystem::path(output_path).stem().string();
  exp_req.source_label = input_path;
  exp_req.coordinate_frame = coordinate_frame;
  exp_req.pose_source = pose_source;
  exp_req.mount_rotation_deg = resolved_mount_rot;
  exp_req.provenance_json = provenance_json;
  exp_req.track_rows = rows;
  const auto exp_res = muon::io::ExportDatasetToFile(exp_req);
  if (!exp_res.ok) {
    std::cerr << "export error: " << exp_res.error << "\n";
    return 1;
  }

  std::error_code ec;
  const std::uint64_t bytes_written = std::filesystem::file_size(output_path, ec);
  const double elapsed_s =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  const nlohmann::json j{
      {"ok", true},
      {"format", fmt},
      {"working_point", working_point},
      {"coordinate_frame", coordinate_frame},
      {"pose_source", pose_source},
      {"mount_rotation_deg", resolved_mount_rot},
      {"conditions_receipt", std::move(receipt_json)},
      {"input", input_path},
      {"files_processed", files.size()},
      {"output", output_path},
      {"rows_exported", rows.size()},
      {"six_plane_tracks", n_6p},
      {"tier1_tight_tracks", n_tier1_tight},
      {"tier2_mva_tracks", n_tier2_mva},
      {"tier2_guarded_tracks", n_tier2_guarded},
      {"bytes_written", bytes_written},
      {"elapsed_s", elapsed_s},
      {"rmse_p50_mm", rows.empty() ? 0.0 : td_rmse.get_quantile(0.5)},
      {"rmse_p90_mm", rows.empty() ? 0.0 : td_rmse.get_quantile(0.9)},
      {"theta_p50_deg", rows.empty() ? 0.0 : td_theta.get_quantile(0.5)},
      {"files", std::move(file_manifest_arr)},
  };
  std::cout << j.dump(2) << '\n';
  return 0;
}

int HandleQc(const std::string& run_dir,
             const std::string& config_path,
             const std::string& output_json,
             const UniformCondCliFlags& cond_flags,
             const std::string& emit_hot_mask_csv,
             const std::string& qc_profile_name,
             bool include_histograms,
             bool list_components,
             std::size_t max_segments,
             bool auto_recalibrate,
             const std::vector<std::string>& calib_search_dirs,
             std::size_t max_calib_segments,
             std::size_t min_calib_tracks,
             const std::string& out_candidate_overlay_db,
             const std::string& out_candidate_dir,
             bool fail_on_reject,
             bool fail_on_warn) {
  muon::qc::RegisterBuiltinQcComponents();
  if (list_components) {
    for (const auto& id : muon::qc::QcComponentRegistry::Instance().ListIds()) {
      std::cout << id << "\n";
    }
    return 0;
  }
  if (run_dir.empty()) {
    std::cerr << "qc error: -r/--run-dir is required unless --list-qc-components is passed\n";
    return 1;
  }

  std::string err;
  const std::string cfg_path = ResolveDefaultTopologyConfig(config_path);

  if (auto_recalibrate) {
    muon::calibration::AutoRecalibrationOptions ropts{};
    ropts.target_run_dir = run_dir;
    ropts.max_target_segments = max_segments;
    ropts.config_path = cfg_path;
    ropts.qc_profile_name = qc_profile_name;
    ropts.qc_configs_dir = muon::cli::ResolveQcConfigsDir();
    ropts.detector_model = cond_flags.detector_model;
    if (cond_flags.HasAnyOverride()) {
      muon::pipeline::PipelineConfig base_cfg;
      if (!muon::pipeline::LoadPipelineConfigFromToml(cfg_path, base_cfg, err)) {
        std::cerr << "qc config error: " << err << "\n";
        return 1;
      }
      v3::ConditionsBindingConfig bind{};
      if (!cond_flags.BuildBinding(base_cfg.conditions.binding, bind, err)) {
        std::cerr << "qc error: " << err << "\n";
        return 1;
      }
      ropts.conditions_binding = std::move(bind);
    }
    ropts.out_candidate_overlay_db =
        out_candidate_overlay_db.empty()
            ? std::string{}
            : v3::ResolveConditionsDbFilePath(out_candidate_overlay_db, true);
    ropts.out_candidate_dir = out_candidate_dir;
    ropts.dut_layers = ParseChamberListCsv(cond_flags.dut_layers_csv);
    if (!ParseMountRotationCsv(cond_flags.mount_rotation_csv, ropts.has_mount_rotation_deg,
                               ropts.mount_rotation_deg, err)) {
      std::cerr << "qc error: " << err << "\n";
      return 1;
    }
    ropts.calib_search_dirs = calib_search_dirs;
    ropts.max_calib_segments = max_calib_segments;
    ropts.min_calib_tracks = min_calib_tracks;
    ropts.include_histograms = include_histograms;
    ropts.source_factory = [cond_flags](const muon::pipeline::SourceSpec& s, std::string& e) {
      auto src = muon::io::CreateDataSourceFromSpec(s, e);
      if (src) ConfigureRawDatSourceTiming(src, cond_flags);
      return src;
    };

    const auto ar = muon::calibration::RunAutoRecalibration(ropts);
    if (!ar.ok) {
      std::cerr << "qc auto-recalibration error: " << ar.error << "\n";
      return 1;
    }
    const std::string dumped =
        muon::calibration::AutoRecalibrationReportToJsonString(ar, include_histograms) + "\n";
    if (!output_json.empty()) {
      std::ofstream ofs(output_json, std::ios::out | std::ios::trunc);
      if (ofs.is_open()) ofs << dumped;
    }
    std::cout << dumped;
    return ar.final_qc.overall_pass ? 0 : 1;
  }

  muon::qc::QcProfile profile{};
  if (!muon::qc::LoadQcProfile(
          qc_profile_name, profile, err, muon::cli::ResolveQcConfigsDir())) {
    std::cerr << "qc profile error: " << err << "\n";
    return 1;
  }

  const auto files = CollectInputFiles(run_dir, max_segments);
  if (files.empty()) {
    std::cerr << "qc error: no .mcap/.dat files found in '" << run_dir << "'\n";
    return 1;
  }

  auto engine = std::make_shared<muon::qc::QcEngine>();
  bool engine_configured = false;
  v3::ConditionsReceipt accum_qc_receipt{};
  nlohmann::json receipt_json = nlohmann::json::object();
  for (const auto& f : files) {
    std::unique_ptr<muon::pipeline::CompiledPipeline> pipe;
    if (!CompileSingleFilePipeline(cfg_path, f, cond_flags, "", pipe, err)) {
      std::cerr << "qc compile error (" << f << "): " << err << "\n";
      return 1;
    }
    if (!engine_configured) {
      if (!engine->Configure(profile, pipe->resolved_conditions(), pipe->schema(), err)) {
        std::cerr << "qc engine configure error: " << err << "\n";
        return 1;
      }
      engine_configured = true;
    }
    class ForwardingQcSink final : public muon::pipeline::IDataSink {
     public:
      explicit ForwardingQcSink(std::shared_ptr<muon::qc::QcEngine> eng) : eng_(std::move(eng)) {}
      std::string_view Name() const noexcept override { return "qc_forwarding_sink"; }
      bool Open(const muon::edm::BatchSchema&, std::string&) override { return true; }
      bool Consume(const muon::edm::BatchFrame& frame, std::string&) override {
        eng_->Observe(frame);
        return true;
      }
      bool Close(std::string&) override { return true; }

     private:
      std::shared_ptr<muon::qc::QcEngine> eng_;
    };
    auto sink = std::make_shared<ForwardingQcSink>(engine);
    if (!pipe->AttachSink("default", sink, err) || !pipe->Run(err)) {
      std::cerr << "qc run error (" << f << "): " << err << "\n";
      return 1;
    }
    muon::pipeline::MergeConditionsReceipt(accum_qc_receipt, pipe->conditions_receipt());
  }
  WarnIfOverlayUnused(cond_flags, accum_qc_receipt);
  receipt_json = ReceiptToSummaryJson(accum_qc_receipt);

  std::string manifest_run_id;
  std::error_code ec;
  const auto manifest_p = std::filesystem::path(run_dir) / "run_manifest.json";
  if (std::filesystem::exists(manifest_p, ec)) {
    std::ifstream mfs(manifest_p);
    if (mfs.is_open()) {
      try {
        manifest_run_id = nlohmann::json::parse(mfs).value("run_id", "");
      } catch (...) {
      }
    }
  }

  engine->SetRunMetadata(manifest_run_id, run_dir, files.size(), 1U);
  const auto report = engine->BuildReport();
  if (!emit_hot_mask_csv.empty()) {
    const auto p_dir = std::filesystem::path(emit_hot_mask_csv).parent_path();
    if (!p_dir.empty()) std::filesystem::create_directories(p_dir, ec);
    std::ofstream mfs(emit_hot_mask_csv, std::ios::out | std::ios::trunc);
    if (!mfs.is_open()) {
      std::cerr << "qc error: failed to open --emit-hot-mask '" << emit_hot_mask_csv << "'\n";
      return 1;
    }
    mfs << "layer,axis,strip,occupancy,count,adm,chip,ch\n";
    for (const auto& hs : report.hot_strips) {
      mfs << static_cast<int>(hs.layer) << ',' << hs.axis << ',' << hs.strip << ','
          << hs.occupancy << ',' << hs.count << ',' << hs.adm << ',' << hs.chip << ',' << hs.ch
          << '\n';
    }
  }
  nlohmann::json qj = nlohmann::json::parse(muon::qc::QcReportToJsonString(report, include_histograms));
  qj["conditions_receipt"] = std::move(receipt_json);
  const std::string dumped = qj.dump(2) + "\n";
  if (!output_json.empty()) {
    std::ofstream ofs(output_json, std::ios::out | std::ios::trunc);
    if (!ofs.is_open()) {
      std::cerr << "qc error: failed to open '" << output_json << "'\n";
      return 1;
    }
    ofs << dumped;
  }
  std::cout << dumped;
  if (fail_on_warn && !report.overall_pass) return 2;
  if (fail_on_reject && report.usability_status == muon::qc::UsabilityStatus::kRejectUnusable) {
    return 2;
  }
  return 0;
}

class BoundedBatchDataSource final : public muon::pipeline::IDataSource {
 public:
  BoundedBatchDataSource(std::shared_ptr<muon::pipeline::IDataSource> inner,
                         std::size_t max_batches)
      : inner_(std::move(inner)), max_batches_(max_batches) {}

  [[nodiscard]] std::string_view Name() const noexcept override {
    return inner_ ? inner_->Name() : "BoundedBatchDataSource";
  }

  [[nodiscard]] bool DeclareOutputColumns(muon::edm::BatchSchema& schema,
                                          std::string_view owner_name,
                                          std::string& error_out) const override {
    return inner_ && inner_->DeclareOutputColumns(schema, owner_name, error_out);
  }

  [[nodiscard]] bool Open(const muon::edm::BatchSchema& schema,
                          std::string& error_out) override {
    emitted_ = 0U;
    return inner_ && inner_->Open(schema, error_out);
  }

  [[nodiscard]] bool NextBatch(muon::edm::BatchFrame& frame_out,
                               std::uint64_t& batch_id_out,
                               std::uint64_t& seq_no_out,
                               std::uint64_t& event_key_out,
                               bool& eof_out,
                               std::string& error_out) override {
    if (!inner_) {
      eof_out = true;
      return true;
    }
    if (max_batches_ > 0U && emitted_ >= max_batches_) {
      eof_out = true;
      return true;
    }
    if (!inner_->NextBatch(frame_out, batch_id_out, seq_no_out, event_key_out, eof_out,
                           error_out)) {
      return false;
    }
    if (!eof_out) {
      ++emitted_;
    }
    return true;
  }

  void Close() noexcept override {
    if (inner_) inner_->Close();
  }

  [[nodiscard]] std::uint64_t TotalBatchesRead() const noexcept override {
    return emitted_;
  }

  [[nodiscard]] std::optional<std::string> EmbeddedConditionsBundleZstd() const override {
    return inner_ ? inner_->EmbeddedConditionsBundleZstd() : std::nullopt;
  }

  [[nodiscard]] std::string SourceProvenanceJson() const override {
    return inner_ ? inner_->SourceProvenanceJson() : std::string{};
  }

  [[nodiscard]] std::string SourcePath() const override {
    return inner_ ? inner_->SourcePath() : std::string{};
  }

  [[nodiscard]] std::optional<std::int64_t> InitialTimestampUtcNs() const noexcept override {
    return inner_ ? inner_->InitialTimestampUtcNs() : std::nullopt;
  }

 private:
  std::shared_ptr<muon::pipeline::IDataSource> inner_;
  std::size_t max_batches_{0U};
  std::uint64_t emitted_{0U};
};

class SweepCollectorSink final : public muon::pipeline::IDataSink {
 public:
  [[nodiscard]] std::string_view Name() const noexcept override { return "SweepCollectorSink"; }

  [[nodiscard]] bool Open(const muon::edm::BatchSchema& schema, std::string&) override {
    events_slot_ = schema.FindSlot("events");
    if (events_slot_ == muon::edm::kInvalidSlotId) {
      for (const auto& sp : schema.specs()) {
        if (sp.type_name == muon::edm::EventHeader::kTypeName) events_slot_ = sp.slot;
      }
    }
    hits_slot_ = schema.FindSlot("hits.strip");
    if (hits_slot_ == muon::edm::kInvalidSlotId) hits_slot_ = schema.FindSlot("hits");
    if (hits_slot_ == muon::edm::kInvalidSlotId) {
      for (const auto& sp : schema.specs()) {
        if (sp.type_name == muon::edm::StripHit::kTypeName) hits_slot_ = sp.slot;
      }
    }
    clusters_slot_ = schema.FindSlot("event.clusters");
    if (clusters_slot_ == muon::edm::kInvalidSlotId) clusters_slot_ = schema.FindSlot("clusters");
    if (clusters_slot_ == muon::edm::kInvalidSlotId) {
      for (const auto& sp : schema.specs()) {
        if (sp.type_name == muon::edm::Cluster1D::kTypeName) clusters_slot_ = sp.slot;
      }
    }
    sp_slot_ = schema.FindSlot("spacepoints");
    if (sp_slot_ == muon::edm::kInvalidSlotId) {
      for (const auto& sp : schema.specs()) {
        if (sp.type_name == muon::edm::SpacePoint::kTypeName) sp_slot_ = sp.slot;
      }
    }
    tracks_slot_ = schema.FindSlot("tracks.world");
    if (tracks_slot_ == muon::edm::kInvalidSlotId) tracks_slot_ = schema.FindSlot("tracks");
    if (tracks_slot_ == muon::edm::kInvalidSlotId) {
      for (const auto& sp : schema.specs()) {
        if (sp.type_name == muon::edm::Track::kTypeName) tracks_slot_ = sp.slot;
      }
    }
    return true;
  }

  [[nodiscard]] bool Consume(const muon::edm::BatchFrame& frame, std::string&) override {
    ++sink_batches;
    if (events_slot_ != muon::edm::kInvalidSlotId && frame.SlotWritten(events_slot_)) {
      saw_events_slot = true;
      events_seen += frame.ConstColumn<muon::edm::EventHeader>(events_slot_).size();
    }
    if (hits_slot_ != muon::edm::kInvalidSlotId && frame.SlotWritten(hits_slot_)) {
      saw_hits_slot = true;
      hits_seen += frame.ConstColumn<muon::edm::StripHit>(hits_slot_).size();
    }
    if (clusters_slot_ != muon::edm::kInvalidSlotId && frame.SlotWritten(clusters_slot_)) {
      saw_clusters_slot = true;
      clusters_seen += frame.ConstColumn<muon::edm::Cluster1D>(clusters_slot_).size();
    }
    if (sp_slot_ != muon::edm::kInvalidSlotId && frame.SlotWritten(sp_slot_)) {
      saw_sp_slot = true;
      spacepoints_seen += frame.ConstColumn<muon::edm::SpacePoint>(sp_slot_).size();
    }
    if (tracks_slot_ != muon::edm::kInvalidSlotId && frame.SlotWritten(tracks_slot_)) {
      saw_tracks_slot = true;
      for (const auto& tr : frame.ConstColumn<muon::edm::Track>(tracks_slot_).rows()) {
        ++tracks_seen;
        sum_rmse_mm += std::hypot(tr.rmse_x_mm, tr.rmse_y_mm);
        if (tr.ndf > 0U) {
          sum_chi2_ndf += tr.chi2 / static_cast<double>(tr.ndf);
          ++tracks_with_ndf;
        }
      }
    }
    return true;
  }

  [[nodiscard]] bool Close(std::string&) override { return true; }

  std::uint64_t sink_batches{0U};
  std::uint64_t events_seen{0U};
  std::uint64_t hits_seen{0U};
  std::uint64_t clusters_seen{0U};
  std::uint64_t spacepoints_seen{0U};
  std::uint64_t tracks_seen{0U};
  std::uint64_t tracks_with_ndf{0U};
  double sum_chi2_ndf{0.0};
  double sum_rmse_mm{0.0};
  bool saw_events_slot{false};
  bool saw_hits_slot{false};
  bool saw_clusters_slot{false};
  bool saw_sp_slot{false};
  bool saw_tracks_slot{false};

 private:
  muon::edm::SlotId events_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId hits_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId clusters_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId sp_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId tracks_slot_{muon::edm::kInvalidSlotId};
};

struct SweepScalarValue {
  std::string param_str{};
  nlohmann::json json_val{};
};

struct SweepAxisSpec {
  std::string stage_id{};
  std::string param_key{};
  std::string full_key{};
  std::size_t stage_index{0U};
  std::vector<SweepScalarValue> values{};
};

struct SweepPointResult {
  std::size_t grid_index{0U};
  std::vector<std::pair<std::string, SweepScalarValue>> overrides{};
  std::uint64_t batches_processed{0U};
  std::uint64_t events_processed{0U};
  std::uint64_t hits_total{0U};
  std::uint64_t clusters_total{0U};
  std::uint64_t spacepoints_total{0U};
  std::uint64_t tracks_total{0U};
  double tracks_per_event{0.0};
  double mean_chi2_ndf{0.0};
  double mean_rmse_mm{0.0};
  double elapsed_ms{0.0};
};

std::string TrimAsciiWhitespace(std::string_view sv) {
  std::size_t b = 0U;
  while (b < sv.size() && std::isspace(static_cast<unsigned char>(sv[b])) != 0) ++b;
  std::size_t e = sv.size();
  while (e > b && std::isspace(static_cast<unsigned char>(sv[e - 1U])) != 0) --e;
  return std::string(sv.substr(b, e - b));
}

bool ParseSweepValueList(std::string_view rhs,
                         std::vector<SweepScalarValue>& out_vals,
                         std::string& err_out) {
  if (rhs.empty()) {
    err_out = "empty value list";
    return false;
  }

  struct RawToken {
    std::string text{};
    bool quoted{false};
  };
  std::vector<RawToken> tokens;
  RawToken cur{};
  bool in_quotes = false;
  char quote_ch = '\0';
  bool saw_any_char_in_tok = false;

  for (std::size_t i = 0U; i < rhs.size(); ++i) {
    const char c = rhs[i];
    if (c == '\\') {
      if (i + 1U >= rhs.size()) {
        err_out = "trailing backslash escape in value list";
        return false;
      }
      cur.text.push_back(rhs[++i]);
      saw_any_char_in_tok = true;
      continue;
    }
    if (in_quotes) {
      if (c == quote_ch) {
        in_quotes = false;
      } else {
        cur.text.push_back(c);
      }
      continue;
    }
    if (c == '"' || c == '\'') {
      in_quotes = true;
      quote_ch = c;
      cur.quoted = true;
      saw_any_char_in_tok = true;
      continue;
    }
    if (c == ',') {
      if (!saw_any_char_in_tok && !cur.quoted && TrimAsciiWhitespace(cur.text).empty()) {
        err_out = "empty comma-separated value token";
        return false;
      }
      tokens.push_back(std::move(cur));
      cur = RawToken{};
      saw_any_char_in_tok = false;
      continue;
    }
    cur.text.push_back(c);
    if (std::isspace(static_cast<unsigned char>(c)) == 0) {
      saw_any_char_in_tok = true;
    }
  }
  if (in_quotes) {
    err_out = "unterminated quoted string in value list";
    return false;
  }
  if (!saw_any_char_in_tok && !cur.quoted && TrimAsciiWhitespace(cur.text).empty()) {
    err_out = "empty trailing value token";
    return false;
  }
  tokens.push_back(std::move(cur));

  for (const auto& tok : tokens) {
    SweepScalarValue sv{};
    if (tok.quoted) {
      sv.param_str = tok.text;
      sv.json_val = tok.text;
      out_vals.push_back(std::move(sv));
      continue;
    }
    const std::string t = TrimAsciiWhitespace(tok.text);
    if (t.empty()) {
      err_out = "empty scalar value";
      return false;
    }
    if (t == "true") {
      sv.param_str = "true";
      sv.json_val = true;
    } else if (t == "false") {
      sv.param_str = "false";
      sv.json_val = false;
    } else {
      bool parsed_num = false;
      const bool looks_int_candidate =
          t.find('.') == std::string::npos && t.find('e') == std::string::npos &&
          t.find('E') == std::string::npos;
      if (looks_int_candidate) {
        errno = 0;
        char* endp = nullptr;
        const long long iv = std::strtoll(t.c_str(), &endp, 10);
        if (errno == 0 && endp != t.c_str() && *endp == '\0') {
          sv.param_str = t;
          sv.json_val = static_cast<std::int64_t>(iv);
          parsed_num = true;
        }
      }
      if (!parsed_num) {
        errno = 0;
        char* endp = nullptr;
        const double dv = std::strtod(t.c_str(), &endp);
        if (errno == 0 && endp != t.c_str() && *endp == '\0') {
          if (!std::isfinite(dv)) {
            err_out = "non-finite numeric value '" + t + "'";
            return false;
          }
          sv.param_str = t;
          sv.json_val = dv;
          parsed_num = true;
        }
      }
      if (!parsed_num) {
        sv.param_str = t;
        sv.json_val = t;
      }
    }
    out_vals.push_back(std::move(sv));
  }
  return !out_vals.empty();
}

bool ParseSweepSetSpecs(const std::vector<std::string>& raw_sets,
                        const muon::pipeline::PipelineConfig& base_cfg,
                        std::vector<SweepAxisSpec>& axes_out,
                        std::string& err_out) {
  axes_out.clear();
  if (raw_sets.empty()) {
    err_out = "at least one --set <stage_id.param_key=val1,val2,...> is required";
    return false;
  }

  std::unordered_map<std::string, std::size_t> stage_idx_by_id;
  for (std::size_t i = 0U; i < base_cfg.stages.size(); ++i) {
    stage_idx_by_id[base_cfg.stages[i].id] = i;
  }

  std::unordered_map<std::string, std::size_t> axis_idx_by_key;
  for (const auto& raw : raw_sets) {
    const std::size_t eq = raw.find('=');
    if (eq == std::string::npos || eq == 0U || eq + 1U > raw.size()) {
      err_out = "invalid --set '" + raw +
                "' (expected <stage_id>.<param_key>=<val1>[,<val2>...])";
      return false;
    }
    const std::string lhs = TrimAsciiWhitespace(std::string_view(raw).substr(0U, eq));
    const std::string_view rhs = std::string_view(raw).substr(eq + 1U);
    const std::size_t dot = lhs.find('.');
    if (dot == std::string::npos || dot == 0U || dot + 1U >= lhs.size()) {
      err_out = "invalid --set target '" + lhs +
                "' (expected <stage_id>.<param_key>=<val1>[,<val2>...])";
      return false;
    }
    const std::string stage_id = TrimAsciiWhitespace(std::string_view(lhs).substr(0U, dot));
    const std::string param_key = TrimAsciiWhitespace(std::string_view(lhs).substr(dot + 1U));
    if (stage_id.empty() || param_key.empty()) {
      err_out = "invalid --set target '" + lhs + "'";
      return false;
    }

    const auto sit = stage_idx_by_id.find(stage_id);
    if (sit == stage_idx_by_id.end()) {
      std::string valid_ids;
      for (std::size_t i = 0U; i < base_cfg.stages.size(); ++i) {
        if (i > 0U) valid_ids += ", ";
        valid_ids += base_cfg.stages[i].id;
      }
      err_out = "unknown stage_id '" + stage_id + "' in --set '" + raw +
                "' (available stages in '" + base_cfg.name + "': " + valid_ids + ")";
      return false;
    }

    std::vector<SweepScalarValue> vals;
    std::string val_err;
    if (!ParseSweepValueList(rhs, vals, val_err)) {
      err_out = "invalid --set '" + raw + "': " + val_err;
      return false;
    }

    const std::string full_key = stage_id + "." + param_key;
    const auto ait = axis_idx_by_key.find(full_key);
    if (ait == axis_idx_by_key.end()) {
      SweepAxisSpec ax{};
      ax.stage_id = stage_id;
      ax.param_key = param_key;
      ax.full_key = full_key;
      ax.stage_index = sit->second;
      ax.values = std::move(vals);
      axis_idx_by_key[full_key] = axes_out.size();
      axes_out.push_back(std::move(ax));
    } else {
      auto& existing = axes_out[ait->second].values;
      existing.insert(existing.end(), vals.begin(), vals.end());
    }
  }
  return !axes_out.empty();
}

std::string CsvEscapeCell(std::string_view s) {
  const bool needs_quote = s.find_first_of(",\"\r\n") != std::string_view::npos;
  if (!needs_quote) return std::string(s);
  std::string out;
  out.reserve(s.size() + 4U);
  out.push_back('"');
  for (const char c : s) {
    if (c == '"') out.push_back('"');
    out.push_back(c);
  }
  out.push_back('"');
  return out;
}

std::string FormatFixedDouble(double v, int prec) {
  std::ostringstream oss;
  oss << std::fixed << std::setprecision(prec) << v;
  return oss.str();
}

std::string FormatOverridesCompact(
    const std::vector<std::pair<std::string, SweepScalarValue>>& ovs) {
  std::string out;
  for (std::size_t i = 0U; i < ovs.size(); ++i) {
    if (i > 0U) out += ", ";
    out += ovs[i].first + "=" + ovs[i].second.param_str;
  }
  return out;
}

std::uint64_t FindLastExecutedStageTypeRows(
    const std::vector<muon::pipeline::StageMetricsSnapshot>& snaps,
    std::string_view edm_type_name,
    bool& found_out) {
  found_out = false;
  std::uint64_t rows = 0U;
  for (const auto& ms : snaps) {
    for (const auto& oc : ms.output_columns) {
      if (oc.type_name == edm_type_name) {
        found_out = true;
        rows = oc.rows;
      }
    }
  }
  return rows;
}

int HandleSweep(const std::string& input_path,
                const std::string& config_path,
                const std::vector<std::string>& raw_sets,
                const UniformCondCliFlags& cond_flags,
                std::size_t max_batches,
                std::uint32_t workers,
                const std::vector<std::string>& extra_plugins,
                const std::string& format_arg,
                bool json_flag,
                const std::string& output_path) {
  std::string fmt = json_flag ? std::string("json") : format_arg;
  if (fmt.empty()) fmt = "table";
  if (fmt != "table" && fmt != "json" && fmt != "csv" && fmt != "markdown" && fmt != "md") {
    std::cerr << "sweep error: unsupported --format '" << fmt
              << "' (expected table|json|csv|markdown)\n";
    return 1;
  }

  std::string err;
  const std::string cfg_path = ResolveDefaultTopologyConfig(config_path);
  muon::pipeline::PipelineConfig base_cfg;
  if (!muon::pipeline::LoadPipelineConfigFromToml(cfg_path, base_cfg, err)) {
    std::cerr << "sweep config error: " << err << "\n";
    return 1;
  }

  std::vector<SweepAxisSpec> axes;
  if (!ParseSweepSetSpecs(raw_sets, base_cfg, axes, err)) {
    std::cerr << "sweep error: " << err << "\n";
    return 1;
  }

  const auto files = CollectInputFiles(input_path, 0U);
  if (files.empty()) {
    std::cerr << "sweep error: no .dat/.mcap/.edm input files found at '" << input_path << "'\n";
    return 1;
  }
  for (const auto& f : files) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(f, ec)) {
      std::cerr << "sweep error: input file not found: '" << f << "'\n";
      return 1;
    }
  }

  std::size_t min_target_stage_idx = base_cfg.stages.size();
  std::size_t total_points = 1U;
  for (const auto& ax : axes) {
    min_target_stage_idx = std::min(min_target_stage_idx, ax.stage_index);
    if (ax.values.size() > (100000U / total_points)) {
      std::cerr << "sweep error: Cartesian parameter grid exceeds 100000 points\n";
      return 1;
    }
    total_points *= ax.values.size();
  }

  std::vector<SweepPointResult> results;
  results.reserve(total_points);

  for (std::size_t grid_idx = 0U; grid_idx < total_points; ++grid_idx) {
    std::vector<std::size_t> coords(axes.size(), 0U);
    std::size_t rem = grid_idx;
    for (std::size_t k = axes.size(); k > 0U; --k) {
      const std::size_t dim = axes[k - 1U].values.size();
      coords[k - 1U] = rem % dim;
      rem /= dim;
    }

    SweepPointResult pt{};
    pt.grid_index = grid_idx;
    pt.overrides.reserve(axes.size());
    for (std::size_t a = 0U; a < axes.size(); ++a) {
      pt.overrides.emplace_back(axes[a].full_key, axes[a].values[coords[a]]);
    }

    const auto t_start = std::chrono::steady_clock::now();
    std::uint64_t total_tracks_with_ndf = 0U;
    double total_sum_chi2_ndf = 0.0;
    double total_sum_rmse_mm = 0.0;

    for (const auto& file_path : files) {
      if (max_batches > 0U && pt.batches_processed >= max_batches) {
        break;
      }
      const std::size_t remaining_batches =
          (max_batches > 0U)
              ? static_cast<std::size_t>(max_batches - pt.batches_processed)
              : 0U;

      muon::pipeline::PipelineConfig cfg = base_cfg;
      for (std::size_t a = 0U; a < axes.size(); ++a) {
        cfg.stages[axes[a].stage_index].params.Set(
            axes[a].param_key, axes[a].values[coords[a]].param_str);
      }

      const std::string ext = std::filesystem::path(file_path).extension().string();
      cfg.sources[0].path = file_path;
      if (ext == ".edm") {
        cfg.sources[0].kind = "edm";
      } else if (ext == ".mcap") {
        cfg.sources[0].kind = "mcap";
      } else {
        cfg.sources[0].kind = "raw_dat";
      }

      muon::pipeline::CompileOptions opts{};
      opts.extra_plugins = extra_plugins;
      opts.allow_provenance_mismatch = cond_flags.allow_provenance_mismatch;
      if (workers > 0U) opts.override_workers = workers;
      if (cfg.metrics == muon::pipeline::MetricsMode::kOff) {
        opts.override_metrics = muon::pipeline::MetricsMode::kBasic;
      }
      if (cond_flags.HasAnyOverride()) {
        v3::ConditionsBindingConfig bind{};
        if (!cond_flags.BuildBinding(cfg.conditions.binding, bind, err)) {
          std::cerr << "sweep conditions error: " << err << "\n";
          return 1;
        }
        opts.override_conditions_binding = std::move(bind);
      }
      auto tun = cfg.tuning;
      if (!cond_flags.ApplyTuning(tun, err)) {
        std::cerr << "sweep tuning error: " << err << "\n";
        return 1;
      }
      opts.override_tuning = tun;

      std::shared_ptr<muon::pipeline::IDataSource> primary_tracked_src;
      if (ext == ".edm") {
        muon::io::EdmInspectSummary einfo;
        if (!muon::io::InspectEdmFile(file_path, einfo, err)) {
          std::cerr << "sweep edm inspect error (" << file_path << "): " << err << "\n";
          return 1;
        }
        std::unordered_set<std::string> present_tags;
        for (const auto& cs : einfo.columns) {
          present_tags.insert(cs.tag);
        }
        const bool has_raw_bytes = present_tags.count("raw.bytes") > 0U;
        if (has_raw_bytes) {
          std::shared_ptr<muon::pipeline::IDataSource> raw_edm_src =
              std::make_shared<muon::io::EdmFileSource>(file_path);
          if (remaining_batches > 0U) {
            raw_edm_src = std::make_shared<BoundedBatchDataSource>(raw_edm_src, remaining_batches);
          }
          primary_tracked_src = raw_edm_src;
          opts.preattached_sources[cfg.sources[0].id] = raw_edm_src;
        } else {
          std::optional<std::size_t> last_present;
          for (std::size_t i = 0U; i < cfg.stages.size(); ++i) {
            auto st = muon::pipeline::StageRegistry::Instance().Create(cfg.stages[i].type);
            if (!st) continue;
            const auto desc = st->Describe();
            bool has_outputs = false;
            bool all_present = true;
            for (const auto& p : desc.ports) {
              if (!p.is_output) continue;
              has_outputs = true;
              const std::string eff_tag =
                  muon::pipeline::ResolveEffectivePortTag(cfg.stages[i], desc, p.port);
              if (present_tags.count(eff_tag) == 0U) {
                all_present = false;
                break;
              }
            }
            if (has_outputs && all_present) {
              last_present = i;
            }
          }
          if (!last_present.has_value()) {
            std::cerr << "sweep edm error: '" << file_path
                      << "' does not contain any complete stage output\n";
            return 1;
          }
          if (*last_present + 1U >= cfg.stages.size()) {
            std::cerr << "sweep edm error: '" << file_path
                      << "' already contains final stage output (no downstream stage to resume)\n";
            return 1;
          }
          if (min_target_stage_idx <= *last_present) {
            std::cerr << "sweep edm error: checkpoint '" << file_path << "' resumes at stage '"
                      << cfg.stages[*last_present + 1U].id
                      << "', after overridden upstream stage '"
                      << cfg.stages[min_target_stage_idx].id << "'\n";
            return 1;
          }
          opts.from_stage = cfg.stages[*last_present + 1U].id;
          std::shared_ptr<muon::pipeline::IDataSource> res_src =
              std::make_shared<muon::io::EdmFileSource>(file_path);
          if (remaining_batches > 0U) {
            res_src = std::make_shared<BoundedBatchDataSource>(res_src, remaining_batches);
          }
          primary_tracked_src = res_src;
          opts.resume_source = res_src;
          opts.preattached_sources[cfg.sources[0].id] = res_src;
        }
      } else {
        for (std::size_t si = 0U; si < cfg.sources.size(); ++si) {
          const auto& s = cfg.sources[si];
          if (s.path.empty()) continue;
          auto src = muon::io::CreateDataSourceFromSpec(s, err);
          if (!src) {
            std::cerr << "sweep source error (" << s.id << "): " << err << "\n";
            return 1;
          }
          ConfigureRawDatSourceTiming(src, cond_flags);
          if (si == 0U && remaining_batches > 0U) {
            src = std::make_shared<BoundedBatchDataSource>(src, remaining_batches);
          }
          if (si == 0U) {
            primary_tracked_src = src;
          }
          opts.preattached_sources[s.id] = src;
        }
      }

      std::unique_ptr<muon::pipeline::CompiledPipeline> pipe;
      if (!muon::pipeline::PipelineCompiler::Compile(cfg, opts, pipe, err)) {
        std::cerr << "sweep compile error (point " << grid_idx << "): " << err << "\n";
        return 1;
      }

      const std::string out_id =
          pipe->config().outputs.empty() ? std::string("default") : pipe->config().outputs[0].id;
      auto sink = std::make_shared<SweepCollectorSink>();
      if (!pipe->AttachSink(out_id, sink, err)) {
        std::cerr << "sweep attach sink error: " << err << "\n";
        return 1;
      }
      if (!pipe->Run(err)) {
        std::cerr << "sweep execution error (point " << grid_idx << "): " << err << "\n";
        return 1;
      }
      if (grid_idx == 0U) {
        WarnIfOverlayUnused(cond_flags, pipe->conditions_receipt());
      }

      const auto snaps = pipe->MetricsSnapshots();
      pt.batches_processed +=
          primary_tracked_src ? primary_tracked_src->TotalBatchesRead() : sink->sink_batches;

      bool found_stage_rows = false;
      if (sink->saw_events_slot) {
        pt.events_processed += sink->events_seen;
      } else {
        const auto r =
            FindLastExecutedStageTypeRows(snaps, muon::edm::EventHeader::kTypeName, found_stage_rows);
        if (found_stage_rows) pt.events_processed += r;
      }

      const auto stage_hits =
          FindLastExecutedStageTypeRows(snaps, muon::edm::StripHit::kTypeName, found_stage_rows);
      if (found_stage_rows) {
        pt.hits_total += stage_hits;
      } else if (sink->saw_hits_slot) {
        pt.hits_total += sink->hits_seen;
      }

      if (sink->saw_clusters_slot) {
        pt.clusters_total += sink->clusters_seen;
      } else {
        const auto r =
            FindLastExecutedStageTypeRows(snaps, muon::edm::Cluster1D::kTypeName, found_stage_rows);
        if (found_stage_rows) pt.clusters_total += r;
      }

      if (sink->saw_sp_slot) {
        pt.spacepoints_total += sink->spacepoints_seen;
      } else {
        const auto r =
            FindLastExecutedStageTypeRows(snaps, muon::edm::SpacePoint::kTypeName, found_stage_rows);
        if (found_stage_rows) pt.spacepoints_total += r;
      }

      pt.tracks_total += sink->tracks_seen;
      total_tracks_with_ndf += sink->tracks_with_ndf;
      total_sum_chi2_ndf += sink->sum_chi2_ndf;
      total_sum_rmse_mm += sink->sum_rmse_mm;
    }

    pt.elapsed_ms = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - t_start)
                        .count();
    pt.tracks_per_event =
        (pt.events_processed > 0U)
            ? (static_cast<double>(pt.tracks_total) / static_cast<double>(pt.events_processed))
            : 0.0;
    pt.mean_chi2_ndf =
        (total_tracks_with_ndf > 0U)
            ? (total_sum_chi2_ndf / static_cast<double>(total_tracks_with_ndf))
            : 0.0;
    pt.mean_rmse_mm =
        (pt.tracks_total > 0U)
            ? (total_sum_rmse_mm / static_cast<double>(pt.tracks_total))
            : 0.0;
    results.push_back(std::move(pt));
  }

  std::string formatted;
  if (fmt == "json") {
    nlohmann::json pts_arr = nlohmann::json::array();
    for (const auto& pt : results) {
      nlohmann::json ov_obj = nlohmann::json::object();
      for (const auto& kv : pt.overrides) {
        ov_obj[kv.first] = kv.second.json_val;
      }
      pts_arr.push_back({
          {"grid_index", pt.grid_index},
          {"overrides", std::move(ov_obj)},
          {"batches_processed", pt.batches_processed},
          {"events_processed", pt.events_processed},
          {"hits_total", pt.hits_total},
          {"clusters_total", pt.clusters_total},
          {"spacepoints_total", pt.spacepoints_total},
          {"tracks_total", pt.tracks_total},
          {"tracks_per_event", pt.tracks_per_event},
          {"mean_chi2_ndf", pt.mean_chi2_ndf},
          {"mean_rmse_mm", pt.mean_rmse_mm},
          {"elapsed_ms", pt.elapsed_ms},
      });
    }
    const nlohmann::json root{
        {"schema", "muon.pipe.sweep.v1"},
        {"input", input_path},
        {"topology", cfg_path},
        {"pipeline", base_cfg.name},
        {"points", std::move(pts_arr)},
    };
    formatted = root.dump(2) + "\n";
  } else if (fmt == "csv") {
    std::ostringstream oss;
    oss << "grid_index";
    for (const auto& ax : axes) {
      oss << ',' << CsvEscapeCell(ax.full_key);
    }
    oss << ",overrides,batches_processed,events_processed,hits_total,clusters_total,"
           "spacepoints_total,tracks_total,tracks_per_event,mean_chi2_ndf,mean_rmse_mm,"
           "elapsed_ms\n";
    for (const auto& pt : results) {
      oss << pt.grid_index;
      for (const auto& kv : pt.overrides) {
        oss << ',' << CsvEscapeCell(kv.second.param_str);
      }
      oss << ',' << CsvEscapeCell(FormatOverridesCompact(pt.overrides))
          << ',' << pt.batches_processed
          << ',' << pt.events_processed
          << ',' << pt.hits_total
          << ',' << pt.clusters_total
          << ',' << pt.spacepoints_total
          << ',' << pt.tracks_total
          << ',' << FormatFixedDouble(pt.tracks_per_event, 6)
          << ',' << FormatFixedDouble(pt.mean_chi2_ndf, 6)
          << ',' << FormatFixedDouble(pt.mean_rmse_mm, 6)
          << ',' << FormatFixedDouble(pt.elapsed_ms, 3) << '\n';
    }
    formatted = oss.str();
  } else {
    const bool is_md = (fmt == "markdown" || fmt == "md");
    const std::array<std::string, 12> headers{{
        "grid_index",
        "overrides",
        "batches",
        "events",
        "hits",
        "clusters",
        "spacepoints",
        "tracks",
        "tracks/ev",
        "mean_chi2_ndf",
        "mean_rmse_mm",
        "elapsed_ms",
    }};
    std::vector<std::array<std::string, 12>> rows;
    rows.reserve(results.size());
    std::array<std::size_t, 12> widths{};
    for (std::size_t c = 0U; c < headers.size(); ++c) {
      widths[c] = headers[c].size();
    }
    for (const auto& pt : results) {
      std::array<std::string, 12> r{{
          std::to_string(pt.grid_index),
          FormatOverridesCompact(pt.overrides),
          std::to_string(pt.batches_processed),
          std::to_string(pt.events_processed),
          std::to_string(pt.hits_total),
          std::to_string(pt.clusters_total),
          std::to_string(pt.spacepoints_total),
          std::to_string(pt.tracks_total),
          FormatFixedDouble(pt.tracks_per_event, 4),
          FormatFixedDouble(pt.mean_chi2_ndf, 4),
          FormatFixedDouble(pt.mean_rmse_mm, 4),
          FormatFixedDouble(pt.elapsed_ms, 2),
      }};
      for (std::size_t c = 0U; c < r.size(); ++c) {
        widths[c] = std::max(widths[c], r[c].size());
      }
      rows.push_back(std::move(r));
    }

    std::ostringstream oss;
    if (is_md) {
      oss << "|";
      for (std::size_t c = 0U; c < headers.size(); ++c) {
        oss << ' ' << std::setw(static_cast<int>(widths[c])) << std::left << headers[c] << " |";
      }
      oss << "\n|";
      for (std::size_t c = 0U; c < headers.size(); ++c) {
        oss << ' ' << std::string(widths[c], '-') << " |";
      }
      oss << '\n';
      for (const auto& r : rows) {
        oss << "|";
        for (std::size_t c = 0U; c < r.size(); ++c) {
          oss << ' ' << std::setw(static_cast<int>(widths[c]))
              << (c == 1U ? std::left : std::right) << r[c] << " |";
        }
        oss << '\n';
      }
    } else {
      oss << "# muon-pipe sweep | pipeline: " << base_cfg.name
          << " | topology: " << cfg_path
          << " | input: " << input_path
          << " | points: " << results.size() << '\n';
      for (std::size_t c = 0U; c < headers.size(); ++c) {
        if (c > 0U) oss << "  ";
        oss << std::setw(static_cast<int>(widths[c]))
            << (c == 1U ? std::left : std::right) << headers[c];
      }
      oss << '\n';
      for (std::size_t c = 0U; c < headers.size(); ++c) {
        if (c > 0U) oss << "  ";
        oss << std::string(widths[c], '-');
      }
      oss << '\n';
      for (const auto& r : rows) {
        for (std::size_t c = 0U; c < r.size(); ++c) {
          if (c > 0U) oss << "  ";
          oss << std::setw(static_cast<int>(widths[c]))
              << (c == 1U ? std::left : std::right) << r[c];
        }
        oss << '\n';
      }
    }
    formatted = oss.str();
  }

  if (!output_path.empty()) {
    const auto parent = std::filesystem::path(output_path).parent_path();
    if (!parent.empty()) {
      std::error_code ec;
      std::filesystem::create_directories(parent, ec);
    }
    std::ofstream ofs(output_path, std::ios::out | std::ios::trunc);
    if (!ofs.is_open()) {
      std::cerr << "sweep error: failed to open --output '" << output_path << "'\n";
      return 1;
    }
    ofs << formatted;
    if (!ofs.good()) {
      std::cerr << "sweep error: failed writing --output '" << output_path << "'\n";
      return 1;
    }
  }
  std::cout << formatted;
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  muon::cli::InitCliExecutablePath(argc > 0 ? argv[0] : nullptr);
  RegisterAllBuiltinStages();

  CLI::App app{"muon-pipe — Standalone Hardware-Free MuonCore Offline Science CLI"};
  app.require_subcommand(1);
  app.fallthrough();
  muon::conditions::ConfigureCliConfigFile(
      app, "--cli-config", "MUON_PIPE_CLI_CONFIG", "Read CLI11 options from TOML/INI file", argc,
      argv);

  // 1. run
  auto* cmd_run = app.add_subcommand("run", "Execute a declarative TOML pipeline DAG");
  std::string run_config, run_input, run_input_aux, run_output, run_output_dir, run_until,
      run_from, run_keep, run_metrics_out, run_metrics_mode;
  std::vector<std::string> run_plugins, run_taps;
  std::uint32_t run_workers = 0U;
  UniformCondCliFlags run_cond{};
  cmd_run->add_option("--config", run_config, "Pipeline TOML recipe")->required()->envname("MUON_PIPE_CONFIG");
  cmd_run->add_option("-i,--input", run_input, "Primary input (.dat, .mcap, .edm)")->envname("MUON_PIPE_INPUT");
  cmd_run->add_option("--input-aux", run_input_aux, "Auxiliary sensor CSV input")->envname("MUON_PIPE_INPUT_AUX");
  cmd_run->add_option("--output,-o", run_output, "Output file (.jsonl, .edm, .mcap)")->envname("MUON_PIPE_OUTPUT");
  cmd_run->add_option("--output-dir", run_output_dir, "Directory for [[outputs]]")->envname("MUON_PIPE_OUTPUT_DIR");
  cmd_run->add_option("--until", run_until, "Truncate DAG execution at stage ID");
  cmd_run->add_option("--from", run_from, "Resume DAG execution from stage ID");
  cmd_run->add_option("--keep", run_keep, "Comma-separated stage outputs to keep in .edm");
  cmd_run->add_option("--plugin", run_plugins, "Dynamic plugin shared library (.so)");
  cmd_run->add_option("--metrics-out", run_metrics_out, "Write per-stage NodeMetrics CSV");
  cmd_run->add_option("--metrics", run_metrics_mode, "Metrics mode (off|basic|physics_hist)")
      ->check(CLI::IsMember({"off", "basic", "physics_hist"}));
  cmd_run->add_option("--workers,-j", run_workers, "TBB worker threads (0=auto)")->envname("MUON_PIPE_WORKERS");
  cmd_run->add_option("--tap", run_taps, "Intermediate tap spec `stage[:rate_hz[:out.jsonl]]`");
  run_cond.AttachTo(cmd_run);

  // 2a. calibrate / extract
  auto* cmd_cal = app.add_subcommand(
      "calibrate", "Extract pedestal baselines from .dat/.mcap -> planar.pedestal.cond.ecsv + optional --out-candidate");
  cmd_cal->alias("extract");
  muon::cli::ExtractCliOptions cal_opt{};
  cmd_cal->add_option("-i,--input", cal_opt.input_paths,
                      "Baseline run dir, .mcap, or .dat (repeatable)")
      ->required();
  cmd_cal->add_option("-o,--output", cal_opt.out_file, "Output candidate planar.pedestal.cond.ecsv path");
  cmd_cal->add_option("--out-csv", cal_opt.out_csv, "Optional raw pedestal CSV path");
  cmd_cal->add_option("--out-meta", cal_opt.out_meta, "Optional pedestal metadata JSON");
  cmd_cal->add_option("--out-candidate", cal_opt.out_candidate_db, "Optional candidate overlay SQLite DB");
  cmd_cal->add_option("--channel-map,--site-config", cal_opt.channel_map_path, "Channel map .cond.ecsv or package dir");
  cmd_cal->add_option("--db,--conditions-db", cal_opt.conditions_db_path, "Read-only v3 conditions SQLite DB");
  cmd_cal->add_option("--conditions-package", cal_opt.conditions_package_dir, "Conditions package dir");
  cmd_cal->add_option("--overlay", cal_opt.candidate_overlays, "Candidate overlay SQLite DB");
  cmd_cal->add_option("--override", cal_opt.cli_overrides, "Ephemeral override <type>=<file_or_inline>");
  cmd_cal->add_option("--bind", cal_opt.bind_file, "Conditions binding TOML path");
  cmd_cal->add_option("--condition-set", cal_opt.condition_set, "Condition set");
  cmd_cal->add_option("--detector", cal_opt.detector_model, "Detector model preset");
  cmd_cal->add_option("--polarity", cal_opt.polarity, "Signal polarity (negative|positive)");
  cmd_cal->add_option("--regime", cal_opt.regime_str, "Operating regime (QUIET|EXCAVATING)");
  cmd_cal->add_option("--hv", cal_opt.hv_str, "HV state (on_nominal|on_reduced|off|unknown)");
  cmd_cal->add_option("--device-id", cal_opt.cfg.device_id, "Detector/device ID");
  cmd_cal->add_option("--campaign-id", cal_opt.cfg.campaign_id, "Campaign ID");
  cmd_cal->add_option("--run-id", cal_opt.cfg.source_baseline_run_id_override, "Source baseline run ID");
  cmd_cal->add_option("--snapshot-id", cal_opt.cfg.snapshot_id, "Snapshot ID");
  cmd_cal->add_option("--threads,-j", cal_opt.threads, "Worker thread count [1..64]")->check(CLI::Range(1ULL, 64ULL));
  cmd_cal->add_option("--valid-from-utc-ns", cal_opt.valid_from_utc_ns, "Valid-from UTC ns")
      ->check(CLI::NonNegativeNumber);

  // 2b. build-thresholds
  auto* cmd_build_th = app.add_subcommand(
      "build-thresholds", "Generate board-independent planar.trigger_threshold.cond.ecsv + DAQ CSV");
  muon::cli::BuildThresholdsCliOptions build_th_opt{};
  cmd_build_th->add_option("--pedestal,--pedestal-csv", build_th_opt.pedestal_path,
                           "Input planar.pedestal.cond.ecsv or CSV")
      ->required();
  auto* opt_build_th_policy =
      cmd_build_th->add_option("--policy", build_th_opt.policy_preset,
                               "Policy preset (field_tbm_4sigma|lab_3sigma)");
  cmd_build_th->add_option("--convention,--threshold-convention", build_th_opt.convention_str,
                           "Firmware threshold convention (field_relative|lab_absolute)");
  auto* opt_build_th_ksigma =
      cmd_build_th->add_option("--k-sigma", build_th_opt.k_sigma_override, "Optional k_sigma override (> 0)");
  cmd_build_th->add_option("-o,--output", build_th_opt.out_file,
                           "Output candidate planar.trigger_threshold.cond.ecsv");
  cmd_build_th->add_option("--out-csv", build_th_opt.out_csv, "Alias output path");
  cmd_build_th->add_option("--out-meta", build_th_opt.out_meta, "Optional metadata JSON");
  cmd_build_th->add_option("--daq-th-csv", build_th_opt.daq_th_csv, "Output 4-col DAQ wire CSV");
  cmd_build_th->add_option("--out-candidate", build_th_opt.out_candidate_db,
                           "Optional candidate overlay SQLite DB");
  cmd_build_th->add_option("--channel-map,--site-config", build_th_opt.channel_map_path,
                           "Channel map .cond.ecsv or package dir");
  cmd_build_th->add_option("--db,--conditions-db", build_th_opt.conditions_db_path,
                           "Read-only v3 conditions SQLite DB");
  cmd_build_th->add_option("--conditions-package", build_th_opt.conditions_package_dir,
                           "Conditions package dir");
  cmd_build_th->add_option("--overlay", build_th_opt.candidate_overlays, "Candidate overlay DB");
  cmd_build_th->add_option("--override", build_th_opt.cli_overrides, "Ephemeral override");
  cmd_build_th->add_option("--bind", build_th_opt.bind_file, "Binding TOML");
  cmd_build_th->add_option("--condition-set", build_th_opt.condition_set, "Condition set");
  cmd_build_th->add_option("--detector", build_th_opt.detector_model, "Detector model");
  cmd_build_th->add_option("--hot-mask", build_th_opt.hot_mask_arg, "Comma-separated adm:chip:ch");
  cmd_build_th->add_option("--device-id", build_th_opt.opts.device_id, "Device ID");
  cmd_build_th->add_option("--snapshot-id", build_th_opt.opts.snapshot_id, "Snapshot ID");
  cmd_build_th->add_option("--field-relative-mode", build_th_opt.field_relative_mode_str,
                           "legacy_two_sided | negative_going_exact");
  cmd_build_th->add_option("--valid-from-utc-ns", build_th_opt.valid_from_utc_ns, "Valid-from UTC ns")
      ->check(CLI::NonNegativeNumber);

  // 2c. publish-pose
  auto* cmd_pose = app.add_subcommand(
      "publish-pose", "Emit station.extrinsics.cond.toml / stage into --out-candidate overlay DB");
  muon::cli::PublishPoseCliOptions pose_opt{};
  cmd_pose->add_option("-o,--output", pose_opt.out_file, "Output station.extrinsics.cond.toml");
  cmd_pose->add_option("--out-candidate", pose_opt.out_candidate_db, "Candidate overlay SQLite DB");
  cmd_pose->add_option("--db,--conditions-db", pose_opt.conditions_db_path, "Read-only DB check");
  cmd_pose->add_option("--conditions-package", pose_opt.conditions_package_dir,
                       "Conditions package dir");
  cmd_pose->add_option("--mount-rotation", pose_opt.mount_rotation_csv, "roll,pitch,yaw deg")->required();
  cmd_pose->add_option("--origin-m", pose_opt.origin_m_csv, "Origin x,y,z meters");
  cmd_pose->add_option("--detector", pose_opt.detector_model, "Detector model");
  cmd_pose->add_option("--source", pose_opt.source, "Position source");
  cmd_pose->add_option("--author", pose_opt.author, "Author");
  cmd_pose->add_option("--valid-from-utc-ns", pose_opt.valid_from_utc_ns, "Valid-from UTC ns")
      ->check(CLI::NonNegativeNumber);

  // 2d. inspect-calib
  auto* cmd_inspect_calib = app.add_subcommand(
      "inspect-calib", "Inspect and validate calibration .cond.ecsv/.cond.toml or CSV artifact");
  muon::cli::InspectCalibCliOptions inspect_calib_opt{};
  cmd_inspect_calib->add_option("-i,--input", inspect_calib_opt.input_path, "Input artifact")->required();

  // 3. list-stages
  auto* cmd_list = app.add_subcommand("list-stages", "List registered built-in and plugin stages");
  std::vector<std::string> list_plugins;
  cmd_list->add_option("--plugin", list_plugins, "Load plugin .so before listing");

  // 4. inspect
  auto* cmd_insp = app.add_subcommand("inspect", "Inspect .dat, .mcap, .edm, or .arrow file (+ provenance)");
  std::string inspect_file_pos, inspect_file_opt;
  cmd_insp->add_option("file", inspect_file_pos, "Input file to inspect");
  cmd_insp->add_option("-i,--input", inspect_file_opt, "Input file to inspect");

  // 5. convert
  auto* cmd_conv = app.add_subcommand("convert", "Convert raw .dat capture to Zstd MCAP");
  std::string conv_in, conv_out, conv_run_id;
  std::size_t conv_batch = 32U;
  cmd_conv->add_option("-i,--input", conv_in, "Input raw .dat file")->required();
  cmd_conv->add_option("--output,-o", conv_out, "Output .mcap file")->required();
  cmd_conv->add_option("--run-id", conv_run_id, "Run provenance ID");
  cmd_conv->add_option("--frames-per-msg", conv_batch, "FX3 frames per MCAP message");

  // 6. align
  auto* cmd_align = app.add_subcommand(
      "align", "Solve N-layer internal detector alignment -> planar.alignment.cond.toml + --out-candidate");
  std::string align_input, align_config, align_output, align_out_candidate,
      align_trigger_reason = "manual_calibration";
  std::int64_t align_valid_from = -1;
  bool align_force = false;
  bool align_from_base_survey = false;
  std::size_t align_iters = 10U, align_max_segs = 4U, align_target_tracks = 0U;
  UniformCondCliFlags align_cond{};
  cmd_align->add_option("-i,--input", align_input, "Input .mcap/.dat file or run dir")->required();
  cmd_align->add_option("-c,--config", align_config, "Pipeline TOML recipe");
  cmd_align->add_option("-o,--output", align_output, "Output planar.alignment.cond.toml");
  cmd_align->add_option("--out-candidate", align_out_candidate, "Candidate overlay SQLite DB");
  cmd_align->add_flag("--force", align_force, "Write candidate even if Shadow-Canary gate warns");
  cmd_align->add_flag("--from-base-survey", align_from_base_survey,
                      "Force cold-start Pass-1 from base_survey_only (ignore active planar.alignment)");
  cmd_align->add_option("--trigger-reason", align_trigger_reason, "Trigger reason");
  cmd_align->add_option("--valid-from-utc-ns", align_valid_from, "Valid-from UTC ns")
      ->check(CLI::NonNegativeNumber);
  cmd_align->add_option("--max-iterations", align_iters, "Max alignment Gauss-Newton iterations");
  cmd_align->add_option("--max-segments", align_max_segs, "Max segments (0=all)");
  cmd_align->add_option("--target-tracks", align_target_tracks, "Early-stop track cap");
  align_cond.AttachTo(cmd_align);

  // 7. export
  auto* cmd_export = app.add_subcommand(
      "export",
      "Export reconstructed tracks & observables (arrow|csv|json|svg; optional parquet|root)");
  std::string export_input, export_config, export_output, export_fmt = "auto",
                                                          export_working_point = "all";
  UniformCondCliFlags export_cond{};
  cmd_export->add_option("-i,--input", export_input, "Input .mcap/.dat/.edm or dir")->required();
  cmd_export->add_option("-c,--config", export_config, "Pipeline TOML recipe");
  cmd_export->add_option("-o,--output", export_output, "Output dataset file path")->required();
  cmd_export->add_option("--format", export_fmt,
                         "Output format (auto|arrow|csv|json|svg|parquet|root)");
  cmd_export->add_option("--working-point", export_working_point,
                         "Working-point filter (all|tight|mva|mva_guarded)")
      ->check(CLI::IsMember({"all", "tight", "mva", "mva_guarded"}));
  export_cond.AttachTo(cmd_export);

  // 8. qc
  auto* cmd_qc = app.add_subcommand("qc", "Generate modular Muon::Qc QA scorecard");
  std::string qc_run_dir, qc_config, qc_output, qc_emit_hot_mask, qc_profile = "open_sky_bench",
      qc_out_candidate, qc_out_candidate_dir;
  bool qc_include_hist = false, qc_list_components = false, qc_fail_on_reject = false,
       qc_fail_on_warn = false, qc_auto_recalibrate = false;
  std::vector<std::string> qc_calib_search_dirs;
  std::size_t qc_max_segs = 0U, qc_max_calib_segs = 24U, qc_min_calib_tracks = 200U;
  UniformCondCliFlags qc_cond{};
  cmd_qc->add_option("-i,--input,-r,--run-dir", qc_run_dir, "Run directory or MCAP/.dat file");
  cmd_qc->add_option("-c,--config", qc_config, "Pipeline TOML recipe");
  cmd_qc->add_option("-o,--output", qc_output, "Optional QC JSON report output path");
  cmd_qc->add_option("--emit-hot-mask", qc_emit_hot_mask, "Write hot-strip CSV");
  cmd_qc->add_option("--profile", qc_profile, "QC profile preset or TOML path");
  cmd_qc->add_flag("--include-histograms", qc_include_hist, "Include Boost.Histogram arrays");
  cmd_qc->add_flag("--list-qc-components", qc_list_components, "List QC components and exit");
  cmd_qc->add_flag("--fail-on-reject", qc_fail_on_reject, "Exit 2 on REJECT_UNUSABLE");
  cmd_qc->add_flag("--fail-on-warn", qc_fail_on_warn, "Exit 2 unless overall_pass");
  cmd_qc->add_option("--max-segments", qc_max_segs, "Max segments (0=all)");
  cmd_qc->add_flag("--auto-recalibrate", qc_auto_recalibrate, "Trigger closed-loop candidate recalibration");
  cmd_qc->add_option("--calib-search-dir", qc_calib_search_dirs, "Calibration archive search dir");
  cmd_qc->add_option("--max-calib-segments", qc_max_calib_segs, "Max cosmic calib segments");
  cmd_qc->add_option("--min-calib-tracks", qc_min_calib_tracks, "Min Shadow-Canary tracks");
  cmd_qc->add_option("--out-candidate", qc_out_candidate, "Candidate overlay SQLite DB");
  cmd_qc->add_option("--out-candidate-dir", qc_out_candidate_dir, "Candidate file output dir");
  qc_cond.AttachTo(cmd_qc);

  // 9. recalibrate
  auto* cmd_recal = app.add_subcommand(
      "recalibrate", "Closed-loop QC diagnosis & candidate calibration generation");
  std::string rec_run_dir, rec_config, rec_output, rec_profile = "open_sky_bench",
      rec_out_candidate, rec_out_candidate_dir;
  std::vector<std::string> rec_calib_search_dirs;
  std::size_t rec_max_segs = 0U, rec_max_calib_segs = 24U, rec_min_calib_tracks = 200U;
  bool rec_include_hist = false;
  UniformCondCliFlags rec_cond{};
  cmd_recal->add_option("-r,--run-dir,-i,--input", rec_run_dir, "Target run dir or capture")->required();
  cmd_recal->add_option("-c,--config", rec_config, "Pipeline TOML recipe");
  cmd_recal->add_option("-o,--output", rec_output, "Output AutoRecalibrationReport JSON");
  cmd_recal->add_option("--profile", rec_profile, "QC profile preset or TOML path");
  cmd_recal->add_option("--calib-search-dir", rec_calib_search_dirs, "Calibration archive dir");
  cmd_recal->add_option("--max-segments", rec_max_segs, "Max target segments");
  cmd_recal->add_option("--max-calib-segments", rec_max_calib_segs, "Max cosmic calib segments");
  cmd_recal->add_option("--min-calib-tracks", rec_min_calib_tracks, "Min Shadow-Canary tracks");
  cmd_recal->add_flag("--include-histograms", rec_include_hist, "Include Boost.Histogram arrays");
  cmd_recal->add_option("--out-candidate", rec_out_candidate, "Candidate overlay SQLite DB");
  cmd_recal->add_option("--out-candidate-dir", rec_out_candidate_dir, "Candidate file output dir");
  rec_cond.AttachTo(cmd_recal);

  // 10. tune
  auto* cmd_tune = app.add_subcommand(
      "tune", "5-stage chamber response tuning -> planar.chamber_response.cond.toml + --out-candidate");
  std::string tune_input, tune_neg_input, tune_output, tune_out_candidate;
  std::size_t tune_max_segs = 0U;
  bool tune_align_polish_flag = true;
  muon::calibration::ChamberResponseTuningOptions tune_opts{};
  UniformCondCliFlags tune_cond{};
  cmd_tune->add_option("-i,--input", tune_input, "Cosmic commissioning file or dir")->required();
  cmd_tune->add_option("--negative-control-input", tune_neg_input, "Optional HV-off negative control");
  cmd_tune->add_option("-c,--config", tune_opts.config_path, "Pipeline TOML recipe");
  cmd_tune->add_option("-o,--output", tune_output, "Output planar.chamber_response.cond.toml");
  cmd_tune->add_option("--out-alignment", tune_opts.out_alignment_file,
                       "Optional polished planar.alignment.cond.toml output path");
  cmd_tune->add_option("--out-candidate", tune_out_candidate, "Candidate overlay SQLite DB");
  auto* opt_tune_polish = cmd_tune->add_flag(
      "--align-polish,!--no-align-polish", tune_align_polish_flag,
      "Run automatic post-tune alignment polish pass (default: enabled when writing --out-candidate or --out-alignment)");
  cmd_tune->add_option("--valid-from-utc-ns", tune_opts.valid_from_utc_ns, "Valid-from UTC ns")
      ->check(CLI::NonNegativeNumber);
  cmd_tune->add_option("--max-top-strip-occ", tune_opts.max_top_strip_occupancy, "T5 max top-strip occ");
  cmd_tune->add_option("--min-tag-probe-eff", tune_opts.min_tag_probe_eff, "T5 min Tag-and-Probe eff");
  cmd_tune->add_option("--max-vertical-spike-frac", tune_opts.max_vertical_spike_fraction,
                       "T5 max vertical-spike fraction");
  cmd_tune->add_option("--profile-id", tune_opts.profile_id, "Profile identifier");
  cmd_tune->add_option("--scorer-mode", tune_opts.scorer_mode, "Scorer mode");
  cmd_tune->add_option("--max-segments", tune_max_segs, "Max segments (0=all)");
  cmd_tune->add_flag("--force", tune_opts.force_candidate, "Force candidate output even if unqualified");
  tune_cond.AttachTo(cmd_tune);

  // 11. sweep
  auto* cmd_sweep = app.add_subcommand(
      "sweep", "Evaluate a Cartesian grid of stage parameter overrides over .dat/.mcap/.edm input");
  std::string sweep_input, sweep_config, sweep_format = "table", sweep_output;
  std::vector<std::string> sweep_sets, sweep_plugins;
  std::size_t sweep_max_batches = 0U;
  std::uint32_t sweep_workers = 0U;
  bool sweep_json = false;
  UniformCondCliFlags sweep_cond{};
  cmd_sweep->add_option("-i,--input", sweep_input, "Primary input (.dat, .mcap, .edm, or dir)")
      ->required()
      ->envname("MUON_PIPE_INPUT");
  cmd_sweep->add_option("-c,--config", sweep_config,
                        "Pipeline TOML recipe path, filename, or stem (default: T1_standard_muon.toml)")
      ->envname("MUON_PIPE_CONFIG");
  cmd_sweep->add_option("--set", sweep_sets,
                        "Stage parameter override list `<stage_id.param_key=val1,val2,...>` (repeatable)")
      ->required();
  cmd_sweep->add_option("--max-batches", sweep_max_batches,
                        "Maximum input batches to process per grid point (0=all)");
  cmd_sweep->add_option("--workers,-j", sweep_workers, "TBB worker threads (0=auto)")
      ->envname("MUON_PIPE_WORKERS");
  cmd_sweep->add_option("--plugin", sweep_plugins, "Dynamic plugin shared library (.so)");
  cmd_sweep->add_option("--format", sweep_format, "Output format (table|json|csv|markdown)")
      ->check(CLI::IsMember({"table", "json", "csv", "markdown", "md"}));
  cmd_sweep->add_flag("--json", sweep_json, "Emit JSON output (`muon.pipe.sweep.v1`)");
  cmd_sweep->add_option("-o,--output", sweep_output, "Optional scorecard output file path");
  sweep_cond.AttachTo(cmd_sweep);

  // 12 & 13: conditions (8 verbs) & mcap pack-standalone
  muon::cli::RegisterConditionsSubcommands(app);
  muon::cli::RegisterMcapSubcommands(app);

  CLI11_PARSE(app, argc, argv);

  if (*cmd_run) {
    return HandleRun(run_config, run_input, run_input_aux, run_output, run_output_dir, run_until,
                     run_from, run_keep, run_plugins, run_metrics_out, run_metrics_mode, run_cond,
                     run_workers, run_taps);
  }
  if (*cmd_cal) return muon::cli::RunCalibExtract(cal_opt);
  if (*cmd_build_th) {
    build_th_opt.has_explicit_policy = (opt_build_th_policy->count() > 0U);
    build_th_opt.has_k_sigma_override = (opt_build_th_ksigma->count() > 0U);
    return muon::cli::RunCalibBuildThresholds(build_th_opt);
  }
  if (*cmd_pose) return muon::cli::RunCalibPublishPose(pose_opt);
  if (*cmd_inspect_calib) return muon::cli::RunCalibInspect(inspect_calib_opt);
  if (*cmd_list) return HandleListStages(list_plugins);
  if (*cmd_insp) {
    const std::string resolved = !inspect_file_opt.empty() ? inspect_file_opt : inspect_file_pos;
    if (resolved.empty()) {
      std::cerr << "inspect error: input file path required\n";
      return 1;
    }
    return HandleInspect(resolved);
  }
  if (*cmd_conv) {
    std::string err;
    if (!muon::io::ConvertDatToMcap(conv_in, conv_out, conv_run_id, conv_batch, err)) {
      std::cerr << "convert error: " << err << "\n";
      return 1;
    }
    std::cout << "Converted '" << conv_in << "' -> '" << conv_out << "'\n";
    return 0;
  }
  if (*cmd_align) {
    return HandleAlign(align_input, align_config, align_output, align_out_candidate, align_cond,
                       align_trigger_reason, align_valid_from, align_force, align_iters,
                       align_max_segs, align_target_tracks, align_from_base_survey);
  }
  if (*cmd_export) {
    return HandleExport(
        export_input, export_config, export_output, export_fmt, export_cond, export_working_point);
  }
  if (*cmd_qc) {
    return HandleQc(qc_run_dir, qc_config, qc_output, qc_cond, qc_emit_hot_mask, qc_profile,
                    qc_include_hist, qc_list_components, qc_max_segs, qc_auto_recalibrate,
                    qc_calib_search_dirs, qc_max_calib_segs, qc_min_calib_tracks, qc_out_candidate,
                    qc_out_candidate_dir, qc_fail_on_reject, qc_fail_on_warn);
  }
  if (*cmd_recal) {
    muon::qc::RegisterBuiltinQcComponents();
    std::string m_err;
    const std::string cfg_path = ResolveDefaultTopologyConfig(rec_config);
    muon::calibration::AutoRecalibrationOptions ropts{};
    ropts.target_run_dir = rec_run_dir;
    ropts.max_target_segments = rec_max_segs;
    ropts.config_path = cfg_path;
    ropts.qc_profile_name = rec_profile;
    ropts.qc_configs_dir = muon::cli::ResolveQcConfigsDir();
    ropts.detector_model = rec_cond.detector_model;
    if (rec_cond.HasAnyOverride()) {
      muon::pipeline::PipelineConfig base_cfg;
      if (!muon::pipeline::LoadPipelineConfigFromToml(cfg_path, base_cfg, m_err)) {
        std::cerr << "recalibrate config error: " << m_err << "\n";
        return 1;
      }
      v3::ConditionsBindingConfig bind{};
      if (!rec_cond.BuildBinding(base_cfg.conditions.binding, bind, m_err)) {
        std::cerr << "recalibrate error: " << m_err << "\n";
        return 1;
      }
      ropts.conditions_binding = std::move(bind);
    }
    ropts.out_candidate_overlay_db =
        rec_out_candidate.empty() ? std::string{}
                                  : v3::ResolveConditionsDbFilePath(rec_out_candidate, true);
    ropts.out_candidate_dir = rec_out_candidate_dir;
    ropts.dut_layers = ParseChamberListCsv(rec_cond.dut_layers_csv);
    if (!ParseMountRotationCsv(rec_cond.mount_rotation_csv, ropts.has_mount_rotation_deg,
                               ropts.mount_rotation_deg, m_err)) {
      std::cerr << "recalibrate error: " << m_err << "\n";
      return 1;
    }
    ropts.calib_search_dirs = rec_calib_search_dirs;
    ropts.max_calib_segments = rec_max_calib_segs;
    ropts.min_calib_tracks = rec_min_calib_tracks;
    ropts.include_histograms = rec_include_hist;
    ropts.source_factory = [rec_cond](const muon::pipeline::SourceSpec& s, std::string& e) {
      auto src = muon::io::CreateDataSourceFromSpec(s, e);
      if (src) ConfigureRawDatSourceTiming(src, rec_cond);
      return src;
    };
    const auto rep = muon::calibration::RunAutoRecalibration(ropts);
    if (!rep.ok) {
      std::cerr << "recalibrate error: " << rep.error << "\n";
      return 1;
    }
    const std::string dumped =
        muon::calibration::AutoRecalibrationReportToJsonString(rep, rec_include_hist);
    if (!rec_output.empty()) {
      std::ofstream ofs(rec_output, std::ios::out | std::ios::trunc);
      if (ofs.is_open()) ofs << dumped;
    }
    std::cout << dumped;
    return rep.final_qc.overall_pass ? 0 : 1;
  }
  if (*cmd_tune) {
    std::string err;
    const std::string cfg_path = ResolveDefaultTopologyConfig(tune_opts.config_path);
    tune_opts.config_path = cfg_path;
    tune_opts.input_files = CollectInputFiles(tune_input, tune_max_segs);
    tune_opts.detector_model = tune_cond.detector_model;
    if (tune_cond.HasAnyOverride()) {
      muon::pipeline::PipelineConfig base_cfg;
      if (!muon::pipeline::LoadPipelineConfigFromToml(cfg_path, base_cfg, err)) {
        std::cerr << "tune config error: " << err << "\n";
        return 1;
      }
      v3::ConditionsBindingConfig bind{};
      if (!tune_cond.BuildBinding(base_cfg.conditions.binding, bind, err)) {
        std::cerr << "tune error: " << err << "\n";
        return 1;
      }
      tune_opts.conditions_binding = std::move(bind);
    } else {
      tune_opts.conditions_binding = std::nullopt;
    }
    tune_opts.dut_layers = ParseChamberListCsv(tune_cond.dut_layers_csv);
    tune_opts.disabled_layers = ParseChamberListCsv(tune_cond.disabled_layers_csv);
    tune_opts.hot_mask_spec = tune_cond.hot_mask_spec;
    tune_opts.hot_strip_occupancy_limit = tune_cond.hot_strip_occ_limit;
    tune_opts.clip_box = tune_cond.clip_box;
    tune_opts.out_candidate_file_or_dir = tune_output;
    tune_opts.out_candidate_overlay_db =
        tune_out_candidate.empty() ? std::string{}
                                   : v3::ResolveConditionsDbFilePath(tune_out_candidate, true);
    if (opt_tune_polish->count() > 0U) {
      tune_opts.polish_alignment = tune_align_polish_flag;
    } else {
      std::error_code dir_ec;
      const bool out_is_dir =
          !tune_output.empty() &&
          (std::filesystem::is_directory(tune_output, dir_ec) ||
           tune_output.back() == '/' || tune_output.back() == '\\');
      tune_opts.polish_alignment =
          !tune_opts.out_candidate_overlay_db.empty() ||
          !tune_opts.out_alignment_file.empty() ||
          out_is_dir;
    }
    if (!ParseMountRotationCsv(tune_cond.mount_rotation_csv, tune_opts.has_mount_rotation_deg,
                               tune_opts.mount_rotation_deg, err)) {
      std::cerr << "tune error: " << err << "\n";
      return 1;
    }
    if (!tune_neg_input.empty()) {
      tune_opts.negative_control_files = CollectInputFiles(tune_neg_input, tune_max_segs);
    }
    tune_opts.source_factory = [tune_cond](const muon::pipeline::SourceSpec& s, std::string& e) {
      auto src = muon::io::CreateDataSourceFromSpec(s, e);
      if (src) ConfigureRawDatSourceTiming(src, tune_cond);
      return src;
    };
    const auto rep = muon::calibration::RunChamberResponseTuning(tune_opts);
    if (!rep.ok) {
      std::cerr << "tune error: " << rep.error << "\n";
      return 1;
    }
    std::cout << rep.payload_toml << "\n";
    return rep.qualified ? 0 : 1;
  }
  if (*cmd_sweep) {
    return HandleSweep(sweep_input, sweep_config, sweep_sets, sweep_cond, sweep_max_batches,
                       sweep_workers, sweep_plugins, sweep_format, sweep_json, sweep_output);
  }
  return 0;
}
