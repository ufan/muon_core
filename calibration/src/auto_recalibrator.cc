#include "muon/calibration/auto_recalibrator.hh"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <memory>
#include <set>
#include <sstream>
#include <system_error>
#include <tuple>
#include <unistd.h>

#include <nlohmann/json.hpp>

#include "muon/calibration/alignment_calibrator.hh"
#include "muon/calibration/baseline_extractor.hh"
#include "muon/calibration/chamber_response_tuner.hh"
#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/registry.hh"
#include "muon/preprocess/raw_chunk_source.hh"
#include "muon/qc/qc_engine.hh"

namespace muon::calibration {

namespace {

namespace fs = std::filesystem;
namespace v3 = muon::conditions::v3;

std::string ToLower(std::string s) {
  for (char& ch : s) {
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  }
  return s;
}

bool IsSupportedCaptureExt(const fs::path& p) {
  const std::string ext = ToLower(p.extension().string());
  return ext == ".dat" || ext == ".mcap" || ext == ".edm";
}

bool NaturalPathLess(const std::string& a, const std::string& b) {
  const std::string na = fs::path(a).filename().string();
  const std::string nb = fs::path(b).filename().string();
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

std::vector<std::string> CollectCaptureFiles(const fs::path& p,
                                             std::size_t max_segments,
                                             std::uint64_t max_total_bytes = 0U) {
  std::vector<std::string> out;
  std::error_code ec;
  if (!fs::exists(p, ec)) return out;
  if (fs::is_regular_file(p, ec)) {
    if (IsSupportedCaptureExt(p) && fs::file_size(p, ec) > 0U) out.push_back(p.string());
    return out;
  }
  if (!fs::is_directory(p, ec)) return out;
  for (const auto& entry : fs::directory_iterator(p, ec)) {
    if (entry.is_regular_file(ec) && IsSupportedCaptureExt(entry.path()) &&
        fs::file_size(entry.path(), ec) > 0U) {
      out.push_back(entry.path().string());
    }
  }
  std::sort(out.begin(), out.end(), NaturalPathLess);
  if (max_segments > 0U && out.size() > max_segments) out.resize(max_segments);
  if (max_total_bytes > 0U && out.size() > 1U) {
    std::uint64_t sum = 0U;
    std::size_t keep = 0U;
    for (const auto& fp : out) {
      const auto sz = fs::file_size(fp, ec);
      if (keep > 0U && sum + sz > max_total_bytes) break;
      sum += sz;
      ++keep;
    }
    if (keep > 0U && keep < out.size()) out.resize(keep);
  }
  return out;
}

int UsabilityRank(muon::qc::UsabilityStatus s) noexcept {
  switch (s) {
    case muon::qc::UsabilityStatus::kScienceReady:
      return 0;
    case muon::qc::UsabilityStatus::kDegradedUsable:
      return 1;
    case muon::qc::UsabilityStatus::kInconclusiveLowStats:
      return 2;
    case muon::qc::UsabilityStatus::kRecalibrationNeeded:
      return 3;
    case muon::qc::UsabilityStatus::kRejectUnusable:
      return 4;
  }
  return 4;
}

double MaxAbsPullMean(const muon::qc::QcReport& rep) noexcept {
  double m = 0.0;
  for (const auto& lp : rep.layer_pulls) {
    if (lp.entries_x == 0U && lp.entries_y == 0U) continue;
    m = std::max({m, std::fabs(lp.pull_mean_x), std::fabs(lp.pull_mean_y)});
  }
  return m;
}

double MaxPullMadDev(const muon::qc::QcReport& rep) noexcept {
  double d = 0.0;
  for (const auto& lp : rep.layer_pulls) {
    if (lp.entries_x > 0U && lp.pull_mad_sigma_x > 0.0) {
      d = std::max(d, std::fabs(lp.pull_mad_sigma_x - 1.0));
    }
    if (lp.entries_y > 0U && lp.pull_mad_sigma_y > 0.0) {
      d = std::max(d, std::fabs(lp.pull_mad_sigma_y - 1.0));
    }
  }
  return d;
}

bool EvaluateQcOnFiles(const std::vector<std::string>& files,
                       const std::string& target_label,
                       const AutoRecalibrationOptions& opts,
                       const std::string& candidate_overlay_db,
                       const muon::qc::QcProfile& profile,
                       muon::qc::QcReport& report_out,
                       std::shared_ptr<const v3::PlanarEffectiveGeometry>& geom_out,
                       std::shared_ptr<const v3::PlanarChannelMap>& cmap_out,
                       std::string& cmap_sha_out,
                       std::string& error_out) {
  if (files.empty()) {
    error_out = "no capture files found for QC evaluation at '" + target_label + "'";
    return false;
  }
  muon::pipeline::PipelineConfig base_cfg;
  if (!muon::pipeline::LoadPipelineConfigFromToml(opts.config_path, base_cfg, error_out)) {
    error_out = "failed loading pipeline config '" + opts.config_path + "': " + error_out;
    return false;
  }

  auto engine = std::make_shared<muon::qc::QcEngine>();
  bool configured = false;

  class ForwardingSink final : public muon::pipeline::IDataSink {
   public:
    explicit ForwardingSink(std::shared_ptr<muon::qc::QcEngine> eng) : eng_(std::move(eng)) {}
    std::string_view Name() const noexcept override { return "auto_recal_qc_sink"; }
    bool Open(const muon::edm::BatchSchema&, std::string&) override { return true; }
    bool Consume(const muon::edm::BatchFrame& frame, std::string&) override {
      eng_->Observe(frame);
      return true;
    }
    bool Close(std::string&) override { return true; }

   private:
    std::shared_ptr<muon::qc::QcEngine> eng_;
  };

  for (const auto& fpath : files) {
    muon::pipeline::PipelineConfig cfg = base_cfg;
    if (!cfg.sources.empty()) {
      cfg.sources[0].path = fpath;
      const std::string ext = ToLower(fs::path(fpath).extension().string());
      cfg.sources[0].kind = (ext == ".mcap") ? "mcap" : ((ext == ".edm") ? "edm" : "raw_dat");
    }
    if (opts.conditions_binding.has_value()) {
      cfg.conditions.binding = *opts.conditions_binding;
    }
    if (!opts.conditions_db_path.empty()) {
      cfg.conditions.binding.db_path = opts.conditions_db_path;
      cfg.conditions.binding.package_dir.reset();
      if (!cfg.conditions.binding.spec.defaults.source.empty()) {
        cfg.conditions.binding.spec.sources.erase(cfg.conditions.binding.spec.defaults.source);
        cfg.conditions.binding.spec.defaults.source.clear();
      }
      cfg.conditions.binding.spec.sources.erase("base");
    }
    if (!opts.conditions_package_dir.empty()) {
      cfg.conditions.binding.package_dir = opts.conditions_package_dir;
      cfg.conditions.binding.db_path.reset();
      if (!cfg.conditions.binding.spec.defaults.source.empty()) {
        cfg.conditions.binding.spec.sources.erase(cfg.conditions.binding.spec.defaults.source);
        cfg.conditions.binding.spec.defaults.source.clear();
      }
      cfg.conditions.binding.spec.sources.erase("base");
    }
    if (!candidate_overlay_db.empty()) {
      cfg.conditions.binding.candidate_overlay_paths = {candidate_overlay_db};
      cfg.conditions.binding.spec.defaults.condition_set = v3::kConditionSetLatestReconciled;
    }
    if (!opts.dut_layers.empty()) cfg.tuning.dut_chambers = opts.dut_layers;
    if (opts.has_mount_rotation_deg) {
      cfg.tuning.has_override_pose_deg = true;
      cfg.tuning.override_pose_deg = opts.mount_rotation_deg;
    }

    muon::pipeline::CompileOptions copts{};
    if (opts.source_factory && !cfg.sources.empty()) {
      auto pre_src = opts.source_factory(cfg.sources[0], error_out);
      if (!pre_src) {
        return false;
      }
      copts.preattached_sources[cfg.sources[0].id] = std::move(pre_src);
    }
    std::unique_ptr<muon::pipeline::CompiledPipeline> pipe;
    if (!muon::pipeline::PipelineCompiler::Compile(cfg, copts, pipe, error_out)) {
      error_out = "QC compile failed on '" + fpath + "': " + error_out;
      return false;
    }
    if (!configured) {
      if (pipe->initial_conditions_slice()) {
        geom_out = pipe->initial_conditions_slice()->GetDerived<v3::PlanarEffectiveGeometry>();
        const auto cslot =
            v3::ConditionTypeRegistry::Instance().SlotForType(v3::PlanarChannelMap::kTypeId);
        cmap_out = pipe->initial_conditions_slice()->Get<v3::PlanarChannelMap>(cslot);
        for (const auto& re : pipe->conditions_receipt().entries) {
          if (re.condition_type == v3::PlanarChannelMap::kTypeId &&
              !re.payload_sha256s.empty()) {
            cmap_sha_out = re.payload_sha256s.front();
          }
        }
      }
      if (!engine->Configure(profile, pipe->resolved_conditions(), pipe->schema(), error_out)) {
        return false;
      }
      configured = true;
    }
    const std::string out_id =
        pipe->config().outputs.empty() ? std::string("default") : pipe->config().outputs[0].id;
    auto sink = std::make_shared<ForwardingSink>(engine);
    if (!pipe->AttachSink(out_id, sink, error_out) || !pipe->Run(error_out)) {
      return false;
    }
  }

  engine->SetRunMetadata("", target_label, files.size(), 1U);
  report_out = engine->BuildReport();
  return true;
}

struct RankedDir {
  fs::path dir{};
  double score{0.0};
  std::size_t file_count{0U};
};

void GatherCandidateDirs(const AutoRecalibrationOptions& opts,
                         std::vector<RankedDir>& baseline_dirs_out,
                         std::vector<RankedDir>& cosmic_dirs_out) {
  std::vector<fs::path> roots;
  std::error_code ec;
  const fs::path tp(opts.target_run_dir);
  const fs::path base_target = fs::is_regular_file(tp, ec) ? tp.parent_path() : tp;
  roots.push_back(base_target);
  if (base_target.has_parent_path()) {
    roots.push_back(base_target.parent_path());
    if (base_target.parent_path().has_parent_path()) {
      roots.push_back(base_target.parent_path().parent_path());
    }
  }
  for (const auto& s : opts.calib_search_dirs) {
    if (!s.empty()) roots.emplace_back(s);
  }

  std::set<std::string> visited;
  auto consider_dir = [&](const fs::path& d, int depth) {
    if (!fs::is_directory(d, ec)) return;
    std::string key = fs::weakly_canonical(d, ec).string();
    if (key.empty()) key = d.string();
    if (!visited.insert(key).second) return;

    std::size_t dat_cnt = 0U;
    std::uint64_t total_bytes = 0U;
    for (const auto& entry : fs::directory_iterator(d, ec)) {
      if (entry.is_regular_file(ec) && IsSupportedCaptureExt(entry.path())) {
        const auto sz = fs::file_size(entry.path(), ec);
        if (sz > 0U) {
          ++dat_cnt;
          total_bytes += sz;
        }
      }
    }
    if (dat_cnt == 0U) return;

    const std::string low = ToLower(d.string());
    const bool is_baseline_dir =
        low.find("baseline") != std::string::npos || low.find("0x0f") != std::string::npos;
    if (is_baseline_dir) {
      double bscore = (low.find("nohv") == std::string::npos) ? 200.0 : 120.0;
      bscore -= static_cast<double>(depth) * 5.0;
      baseline_dirs_out.push_back(RankedDir{d, bscore, dat_cnt});
      return;
    }

    double cscore = 100.0 - static_cast<double>(depth) * 6.0;
    if (low.find("cosmic") != std::string::npos || low.find("open_sky") != std::string::npos ||
        low.find("sky") != std::string::npos) {
      cscore += 35.0;
    }
    if (low.find("quiet") != std::string::npos) cscore += 20.0;
    cscore += std::min(30.0, static_cast<double>(total_bytes) / (1024.0 * 1024.0));
    cosmic_dirs_out.push_back(RankedDir{d, cscore, dat_cnt});
  };

  for (const auto& root : roots) {
    consider_dir(root, 0);
    if (!fs::is_directory(root, ec)) continue;
    for (const auto& e1 : fs::directory_iterator(root, ec)) {
      if (!e1.is_directory(ec)) continue;
      consider_dir(e1.path(), 1);
      for (const auto& e2 : fs::directory_iterator(e1.path(), ec)) {
        if (!e2.is_directory(ec)) continue;
        consider_dir(e2.path(), 2);
      }
    }
  }

  auto by_score = [](const RankedDir& a, const RankedDir& b) {
    if (std::fabs(a.score - b.score) > 1e-6) return a.score > b.score;
    return a.dir.string() < b.dir.string();
  };
  std::sort(baseline_dirs_out.begin(), baseline_dirs_out.end(), by_score);
  std::sort(cosmic_dirs_out.begin(), cosmic_dirs_out.end(), by_score);
}

bool TryStageBaselineFromDir(const fs::path& bdir,
                             const v3::PlanarChannelMap* cmap,
                             std::string_view cmap_sha,
                             std::string_view detector_model,
                             const std::string& out_dir,
                             const std::string& overlay_db,
                             std::string& selected_file_out,
                             std::string& sha_out) {
  const auto bfiles = CollectCaptureFiles(bdir, 2U);
  for (const auto& bf : bfiles) {
    if (ToLower(fs::path(bf).extension().string()) != ".dat") continue;
    muon::calibration::BaselineExtractorConfig bcfg{};
    bcfg.require_baseline_trigger_mode = true;
    bcfg.hv_state = (ToLower(bf).find("nohv") != std::string::npos)
                        ? muon::calibration::HvState::kOff
                        : muon::calibration::HvState::kOnNominal;
    muon::calibration::BaselineExtractor extractor(bcfg);
    muon::preprocess::RawDatChunkSource src(bf);
    const auto res = extractor.Extract(src, cmap, true, cmap_sha);
    if (!res.ok || res.snapshot.meta.good_count == 0U) continue;

    v3::ConditionDocument doc;
    std::string err;
    std::map<std::string, std::string> up;
    if (cmap_sha.size() == 64U) up[v3::PlanarChannelMap::kTypeId] = std::string(cmap_sha);
    if (!muon::calibration::ToPlanarPedestalConditionDocument(
            res.snapshot, {bf}, up, detector_model, "negative", doc, err)) {
      continue;
    }
    std::string written_path;
    if (!muon::calibration::WriteCandidatePedestalDocument(
            doc, out_dir, overlay_db, 0, written_path, sha_out, err)) {
      continue;
    }
    selected_file_out = bf;
    return true;
  }
  return false;
}

}  // namespace

AutoRecalibrationReport RunAutoRecalibration(const AutoRecalibrationOptions& opts) {
  AutoRecalibrationReport rep{};
  if (opts.target_run_dir.empty()) {
    rep.error = "RunAutoRecalibration requires target_run_dir";
    return rep;
  }
  if (opts.config_path.empty()) {
    rep.error = "RunAutoRecalibration requires config_path";
    return rep;
  }

  muon::qc::QcProfile profile{};
  if (!muon::qc::LoadQcProfile(opts.qc_profile_name, profile, rep.error, opts.qc_configs_dir)) {
    return rep;
  }

  const auto target_files =
      CollectCaptureFiles(fs::path(opts.target_run_dir), opts.max_target_segments);
  if (target_files.empty()) {
    rep.error = "no .dat/.mcap/.edm files found at '" + opts.target_run_dir + "'";
    return rep;
  }

  std::shared_ptr<const v3::PlanarEffectiveGeometry> target_geom;
  std::shared_ptr<const v3::PlanarChannelMap> target_cmap;
  std::string cmap_sha;
  if (!EvaluateQcOnFiles(target_files, opts.target_run_dir, opts, "", profile, rep.initial_qc,
                         target_geom, target_cmap, cmap_sha, rep.error)) {
    return rep;
  }
  rep.final_qc = rep.initial_qc;
  rep.ok = true;

  if (rep.initial_qc.usability_status != muon::qc::UsabilityStatus::kRecalibrationNeeded) {
    rep.recalibration_needed = false;
    return rep;
  }
  rep.recalibration_needed = true;

  bool ped_fallback_active = false;
  for (const auto& f : rep.initial_qc.findings) {
    if (f.check_id == "pedestal_fallback_fraction" && f.observed_value > 0.5) {
      ped_fallback_active = true;
    }
    if (f.severity != muon::qc::QcSeverity::kWarn && f.severity != muon::qc::QcSeverity::kFail) {
      continue;
    }
    rep.trigger_checks.push_back(f.check_id);
    if (f.check_id == "pull_mean" || f.check_id == "align_residual_mean" ||
        f.check_id == "align_rotational_shear") {
      rep.need_alignment = true;
    } else if (f.check_id == "pull_mad_sigma") {
      rep.need_tuning = true;
    } else if (f.check_id == "pedestal_fallback_fraction" || f.check_id == "hot_strip_occupancy") {
      rep.need_pedestal = true;
    }
  }
  if (ped_fallback_active) rep.need_pedestal = true;
  if (!rep.need_alignment && !rep.need_tuning) {
    rep.need_alignment = true;
    rep.need_tuning = true;
  }

  std::vector<RankedDir> baseline_cands;
  std::vector<RankedDir> cosmic_cands;
  GatherCandidateDirs(opts, baseline_cands, cosmic_cands);
  if (baseline_cands.empty() && cosmic_cands.empty()) {
    return rep;
  }

  rep.recalibration_attempted = true;
  std::error_code ec;
  const fs::path scratch_overlay =
      opts.out_candidate_overlay_db.empty()
          ? (fs::temp_directory_path() /
             ("muon_autorecal_overlay_" + std::to_string(::getpid()) + ".cond.db"))
          : fs::path(opts.out_candidate_overlay_db);
  struct OverlayCleanup {
    fs::path p;
    bool remove_on_exit{false};
    ~OverlayCleanup() {
      if (remove_on_exit && !p.empty()) {
        std::error_code e;
        fs::remove(p, e);
      }
    }
  } cleanup{scratch_overlay, opts.out_candidate_overlay_db.empty()};

  // Step A: Stage 0x0F pedestal baseline into candidate overlay DB (never mutates live --db).
  if (rep.need_pedestal && !baseline_cands.empty()) {
    for (std::size_t bi = 0U; bi < std::min<std::size_t>(2U, baseline_cands.size()); ++bi) {
      std::string sel_bf;
      std::string psha;
      if (TryStageBaselineFromDir(baseline_cands[bi].dir, target_cmap.get(), cmap_sha,
                                  opts.detector_model, opts.out_candidate_dir,
                                  scratch_overlay.string(), sel_bf, psha)) {
        muon::qc::QcReport ped_qc{};
        std::shared_ptr<const v3::PlanarEffectiveGeometry> g_tmp;
        std::shared_ptr<const v3::PlanarChannelMap> c_tmp;
        std::string tmp_sha, perr;
        if (EvaluateQcOnFiles(target_files, opts.target_run_dir, opts, scratch_overlay.string(),
                              profile, ped_qc, g_tmp, c_tmp, tmp_sha, perr) &&
            UsabilityRank(ped_qc.usability_status) <=
                UsabilityRank(rep.initial_qc.usability_status) &&
            (rep.initial_qc.tracks_total == 0U ||
             ped_qc.tracks_total * 2U >= rep.initial_qc.tracks_total)) {
          rep.pedestal_published = true;
          rep.selected_baseline_source = sel_bf;
          rep.pedestal_sha256 = psha;
          rep.final_qc = ped_qc;
          break;
        }
      }
    }
  }

  if (rep.final_qc.usability_status != muon::qc::UsabilityStatus::kRecalibrationNeeded) {
    rep.promoted = true;
    rep.improved = true;
    return rep;
  }

  muon::qc::QcReport best_qc = rep.final_qc;
  auto is_better_qc = [](const muon::qc::QcReport& cand, const muon::qc::QcReport& cur) {
    const int rc = UsabilityRank(cand.usability_status);
    const int r0 = UsabilityRank(cur.usability_status);
    if (rc != r0) return rc < r0;
    const double pm_c = MaxAbsPullMean(cand);
    const double pm_0 = MaxAbsPullMean(cur);
    if (std::fabs(pm_c - pm_0) > 0.015) return pm_c < pm_0;
    return MaxPullMadDev(cand) < MaxPullMadDev(cur) - 0.015;
  };

  const bool target_self_tunable =
      (rep.initial_qc.tracks_full_planes >= 300U && rep.initial_qc.top_strip_occupancy <= 0.16);
  constexpr std::uint64_t kMaxCalibBytes = 36ULL * 1024ULL * 1024ULL;
  const auto target_calib_files =
      CollectCaptureFiles(fs::path(opts.target_run_dir), opts.max_target_segments, kMaxCalibBytes);
  const std::size_t max_tries = std::min<std::size_t>(3U, cosmic_cands.size());

  for (std::size_t ci = 0U; ci < max_tries; ++ci) {
    const auto& cand = cosmic_cands[ci];
    const auto cfiles = CollectCaptureFiles(cand.dir, opts.max_calib_segments, kMaxCalibBytes);
    if (cfiles.empty()) continue;

    // Isolate each candidate trial on a per-attempt scratch overlay copy so a rejected
    // trial never leaks stale windows into subsequent trials or the final overlay.
    const fs::path attempt_overlay =
        scratch_overlay.parent_path() /
        (scratch_overlay.filename().string() + ".try" + std::to_string(ci));
    struct AttemptOverlayCleanup {
      fs::path p;
      ~AttemptOverlayCleanup() {
        std::error_code e;
        fs::remove(p, e);
        fs::remove(fs::path(p.string() + "-wal"), e);
        fs::remove(fs::path(p.string() + "-shm"), e);
      }
    } attempt_cleanup{attempt_overlay};
    fs::remove(attempt_overlay, ec);
    fs::remove(fs::path(attempt_overlay.string() + "-wal"), ec);
    fs::remove(fs::path(attempt_overlay.string() + "-shm"), ec);
    if (fs::exists(scratch_overlay, ec)) {
      fs::copy_file(scratch_overlay, attempt_overlay, fs::copy_options::overwrite_existing, ec);
    }

    bool did_align = false;
    AlignmentCalibrationReport arep{};
    if (rep.need_alignment) {
      AlignmentCalibrationOptions aopts{};
      aopts.input_files = cfiles;
      aopts.config_path = opts.config_path;
      aopts.detector_model = opts.detector_model;
      aopts.conditions_db_path = opts.conditions_db_path;
      aopts.conditions_package_dir = opts.conditions_package_dir;
      aopts.conditions_binding = opts.conditions_binding;
      if (fs::exists(attempt_overlay, ec)) {
        aopts.candidate_overlays = {attempt_overlay.string()};
      }
      aopts.out_candidate_file_or_dir = opts.out_candidate_dir;
      aopts.out_candidate_overlay_db = attempt_overlay.string();
      aopts.dut_layers = opts.dut_layers;
      aopts.has_mount_rotation_deg = opts.has_mount_rotation_deg;
      aopts.mount_rotation_deg = opts.mount_rotation_deg;
      aopts.trigger_reason = "periodic_qc_drift";
      aopts.min_tracks_for_qualification = opts.min_calib_tracks;
      aopts.source_factory = opts.source_factory;

      arep = RunAlignmentCalibration(aopts);
      if (!arep.ok || !arep.candidate_written ||
          arep.solution.payload.tracks_used < opts.min_calib_tracks) {
        continue;
      }
      did_align = true;
    }

    bool did_tune = false;
    ChamberResponseTuningReport trep{};
    const std::string tune_src_label =
        target_self_tunable ? opts.target_run_dir : cand.dir.string();
    if (rep.need_tuning || did_align) {
      ChamberResponseTuningOptions topts{};
      topts.input_files =
          (target_self_tunable && !target_calib_files.empty()) ? target_calib_files : cfiles;
      topts.config_path = opts.config_path;
      topts.detector_model = opts.detector_model;
      topts.conditions_db_path = opts.conditions_db_path;
      topts.conditions_package_dir = opts.conditions_package_dir;
      topts.conditions_binding = opts.conditions_binding;
      if (fs::exists(attempt_overlay, ec)) {
        topts.candidate_overlays = {attempt_overlay.string()};
      }
      topts.out_candidate_file_or_dir = opts.out_candidate_dir;
      topts.out_candidate_overlay_db = attempt_overlay.string();
      topts.dut_layers = opts.dut_layers;
      topts.has_mount_rotation_deg = opts.has_mount_rotation_deg;
      topts.mount_rotation_deg = opts.mount_rotation_deg;
      topts.min_tracks_for_qualification = opts.min_calib_tracks;
      topts.source_factory = opts.source_factory;

      trep = RunChamberResponseTuning(topts);
      did_tune = trep.ok && trep.candidate_written;
    }

    muon::qc::QcReport cand_qc{};
    std::shared_ptr<const v3::PlanarEffectiveGeometry> g_tmp;
    std::shared_ptr<const v3::PlanarChannelMap> c_tmp;
    std::string tmp_sha, qerr;
    if (!EvaluateQcOnFiles(target_files, opts.target_run_dir, opts, attempt_overlay.string(),
                           profile, cand_qc, g_tmp, c_tmp, tmp_sha, qerr)) {
      continue;
    }

    if (is_better_qc(cand_qc, best_qc)) {
      best_qc = cand_qc;
      if (fs::exists(attempt_overlay, ec)) {
        fs::remove(fs::path(scratch_overlay.string() + "-wal"), ec);
        fs::remove(fs::path(scratch_overlay.string() + "-shm"), ec);
        fs::copy_file(attempt_overlay, scratch_overlay, fs::copy_options::overwrite_existing, ec);
      }
      if (did_tune && trep.alignment_polished && !trep.alignment_blob_sha256.empty()) {
        rep.alignment_published = true;
        rep.selected_alignment_source = tune_src_label;
        rep.alignment_sha256 = trep.alignment_blob_sha256;
        if (did_align) {
          rep.alignment_tracks_used = arep.solution.payload.tracks_used;
        }
      } else if (did_align) {
        rep.alignment_published = true;
        rep.selected_alignment_source = cand.dir.string();
        rep.alignment_sha256 = arep.blob_sha256;
        rep.alignment_tracks_used = arep.solution.payload.tracks_used;
      }
      if (did_tune) {
        rep.tuning_published = true;
        rep.selected_tuning_source = tune_src_label;
        rep.tuning_sha256 = trep.blob_sha256;
        rep.tuning_tracks_used = trep.tracks_evaluated;
      }
      if (best_qc.usability_status == muon::qc::UsabilityStatus::kScienceReady ||
          best_qc.usability_status == muon::qc::UsabilityStatus::kDegradedUsable) {
        break;
      }
    }
  }

  if (UsabilityRank(best_qc.usability_status) > UsabilityRank(rep.initial_qc.usability_status)) {
    rep.rolled_back = true;
    rep.final_qc = rep.initial_qc;
  } else {
    rep.final_qc = best_qc;
    rep.improved = is_better_qc(best_qc, rep.initial_qc);
    rep.promoted =
        (rep.final_qc.usability_status != muon::qc::UsabilityStatus::kRecalibrationNeeded &&
         rep.final_qc.usability_status != muon::qc::UsabilityStatus::kRejectUnusable);
  }
  return rep;
}

std::string AutoRecalibrationReportToJsonString(const AutoRecalibrationReport& report,
                                                bool include_histograms) {
  nlohmann::json j;
  j["ok"] = report.ok;
  j["error"] = report.error;
  j["recalibration_needed"] = report.recalibration_needed;
  j["recalibration_attempted"] = report.recalibration_attempted;
  j["promoted"] = report.promoted;
  j["improved"] = report.improved;
  j["rolled_back"] = report.rolled_back;
  j["initial_usability_status"] =
      muon::qc::UsabilityStatusName(report.initial_qc.usability_status);
  j["final_usability_status"] = muon::qc::UsabilityStatusName(report.final_qc.usability_status);
  j["diagnosis"] = {
      {"need_pedestal", report.need_pedestal},
      {"need_alignment", report.need_alignment},
      {"need_tuning", report.need_tuning},
      {"trigger_checks", report.trigger_checks},
  };
  j["calibration_provenance"] = {
      {"selected_baseline_source", report.selected_baseline_source},
      {"pedestal_published", report.pedestal_published},
      {"pedestal_iov_id", report.pedestal_iov_id},
      {"pedestal_sha256", report.pedestal_sha256},
      {"selected_alignment_source", report.selected_alignment_source},
      {"alignment_published", report.alignment_published},
      {"alignment_iov_id", report.alignment_iov_id},
      {"alignment_sha256", report.alignment_sha256},
      {"alignment_tracks_used", report.alignment_tracks_used},
      {"selected_tuning_source", report.selected_tuning_source},
      {"tuning_published", report.tuning_published},
      {"tuning_iov_id", report.tuning_iov_id},
      {"tuning_sha256", report.tuning_sha256},
      {"tuning_tracks_used", report.tuning_tracks_used},
  };
  try {
    j["initial_qc"] =
        nlohmann::json::parse(muon::qc::QcReportToJsonString(report.initial_qc, false));
    j["final_qc"] =
        nlohmann::json::parse(muon::qc::QcReportToJsonString(report.final_qc, include_histograms));
  } catch (...) {
  }
  return j.dump(2) + "\n";
}

}  // namespace muon::calibration
