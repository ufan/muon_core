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

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#pragma GCC diagnostic ignored "-Wshadow"
#endif
#include <nlohmann/json.hpp>
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

#include "muon/calibration/alignment_calibrator.hh"
#include "muon/calibration/baseline_extractor.hh"
#include "muon/calibration/layer_parameter_tuner.hh"
#include "muon/conditions/channel_map.hh"
#include "muon/conditions/conditions_store.hh"
#include "muon/conditions/detector_geometry.hh"
#include "muon/preprocess/raw_chunk_source.hh"
#include "muon/qc/qc_engine.hh"

namespace muon::calib {

namespace {

namespace fs = std::filesystem;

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

// Natural filename comparator so run-2.dat sorts before run-10.dat.
bool NaturalPathLess(const std::string& a, const std::string& b) {
  const std::string na = fs::path(a).filename().string();
  const std::string nb = fs::path(b).filename().string();
  std::size_t ia = 0U;
  std::size_t ib = 0U;
  while (ia < na.size() && ib < nb.size()) {
    const bool da = std::isdigit(static_cast<unsigned char>(na[ia])) != 0;
    const bool db = std::isdigit(static_cast<unsigned char>(nb[ib])) != 0;
    if (da && db) {
      std::size_t ja = ia;
      std::size_t jb = ib;
      while (ja < na.size() && std::isdigit(static_cast<unsigned char>(na[ja])) != 0) ++ja;
      while (jb < nb.size() && std::isdigit(static_cast<unsigned char>(nb[jb])) != 0) ++jb;
      std::uint64_t va = 0U;
      std::uint64_t vb = 0U;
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
  if (na.size() != nb.size()) return na.size() < nb.size();
  return a < b;
}

std::vector<std::string> CollectCaptureFiles(const fs::path& p,
                                             std::size_t max_segments,
                                             std::uint64_t max_total_bytes = 0U) {
  std::vector<std::string> out;
  std::error_code ec;
  if (!fs::exists(p, ec)) return out;
  if (fs::is_regular_file(p, ec)) {
    if (IsSupportedCaptureExt(p) && fs::file_size(p, ec) > 0U) {
      out.push_back(p.string());
    }
    return out;
  }
  if (!fs::is_directory(p, ec)) return out;
  for (const auto& entry : fs::directory_iterator(p, ec)) {
    if (!entry.is_regular_file(ec)) continue;
    if (IsSupportedCaptureExt(entry.path()) && entry.file_size(ec) > 0U) {
      out.push_back(entry.path().string());
    }
  }
  std::sort(out.begin(), out.end(), NaturalPathLess);
  if (max_segments > 0U && out.size() > max_segments) {
    // Sample from the steady-state middle of multi-file runs when way larger than max_segments.
    if (out.size() >= max_segments * 3U) {
      const std::size_t start = (out.size() - max_segments) / 2U;
      out = std::vector<std::string>(out.begin() + static_cast<std::ptrdiff_t>(start),
                                     out.begin() + static_cast<std::ptrdiff_t>(start + max_segments));
    } else {
      out.resize(max_segments);
    }
  }
  if (max_total_bytes > 0U && out.size() > 1U) {
    std::vector<std::string> capped;
    std::uint64_t acc_bytes = 0U;
    for (const auto& f : out) {
      const auto fsz = fs::file_size(f, ec);
      if (!capped.empty() && acc_bytes + fsz > max_total_bytes) {
        break;
      }
      capped.push_back(f);
      acc_bytes += fsz;
    }
    out = std::move(capped);
  }
  return out;
}

std::int64_t ExtractTimestampKey(const std::string& text) {
  // Look for 202YMMDD[_-]?HHMM patterns in directory/file path.
  for (std::size_t i = 0U; i + 12U <= text.size(); ++i) {
    if (text[i] != '2' || text[i + 1] != '0' || text[i + 2] != '2') continue;
    bool ok8 = true;
    for (std::size_t k = 0U; k < 8U; ++k) {
      if (!std::isdigit(static_cast<unsigned char>(text[i + k]))) {
        ok8 = false;
        break;
      }
    }
    if (!ok8) continue;
    std::size_t pos = i + 8U;
    if (pos < text.size() && (text[pos] == '_' || text[pos] == '-')) ++pos;
    if (pos + 4U > text.size()) continue;
    bool ok4 = true;
    for (std::size_t k = 0U; k < 4U; ++k) {
      if (!std::isdigit(static_cast<unsigned char>(text[pos + k]))) {
        ok4 = false;
        break;
      }
    }
    if (!ok4) continue;
    try {
      const std::int64_t ymd = std::stoll(text.substr(i, 8U));
      const std::int64_t hm = std::stoll(text.substr(pos, 4U));
      return ymd * 10000LL + hm;
    } catch (...) {
    }
  }
  return 0;
}

bool IsBaselineDirName(const std::string& lower_path) {
  return lower_path.find("baseline") != std::string::npos ||
         lower_path.find("nohv") != std::string::npos ||
         lower_path.find("pedestal") != std::string::npos;
}

bool IsExcludedFromCosmicCalib(const std::string& lower_rel) {
  static const std::array<const char*, 14> kDeny = {
      "baseline", "nohv",     "pedestal",      "thresh",    "output",
      "result",   "dec_out",  "electric_test", "hv_test",   "lv_test",
      "link_test","2lar_trig","shaker",        "noempty"};
  for (const char* kw : kDeny) {
    if (lower_rel.find(kw) != std::string::npos) return true;
  }
  return false;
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
  return 3;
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
                       const muon::qc::QcProfile& profile,
                       muon::qc::QcReport& report_out,
                       std::shared_ptr<const muon::conditions::DetectorGeometry>& geom_out,
                       std::shared_ptr<const muon::conditions::ChannelMap>& cmap_out,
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
  std::uint64_t geom_epoch = 1U;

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
    if (!opts.site_config_dir.empty()) {
      cfg.conditions.site_config_dir = opts.site_config_dir;
    }
    if (!opts.detector_model.empty()) {
      cfg.conditions.detector_model = opts.detector_model;
      if (opts.site_config_dir.empty()) {
        cfg.conditions.site_config_dir.clear();
      }
    }
    if (!opts.conditions_db_dir.empty()) {
      cfg.conditions.conditions_db_path = opts.conditions_db_dir;
    }
    if (!opts.dut_layers.empty()) {
      cfg.conditions.dut_layers = opts.dut_layers;
    }
    if (opts.has_mount_rotation_deg) {
      cfg.conditions.has_mount_rotation_deg = true;
      cfg.conditions.mount_rotation_deg = opts.mount_rotation_deg;
    }

    std::unique_ptr<muon::pipeline::CompiledPipeline> pipe;
    if (!muon::pipeline::PipelineCompiler::Compile(cfg, {}, pipe, error_out)) {
      error_out = "QC compile failed on '" + fpath + "': " + error_out;
      return false;
    }
    if (!configured) {
      geom_out = pipe->resolved_conditions().geometry;
      cmap_out = pipe->resolved_conditions().channel_map;
      if (geom_out) {
        geom_epoch = geom_out->geometry_epoch_id();
      }
      if (!engine->Configure(profile, pipe->resolved_conditions(), pipe->schema(), error_out)) {
        return false;
      }
      configured = true;
    }
    if (opts.source_factory && !pipe->config().sources.empty()) {
      auto src = opts.source_factory(pipe->config().sources[0], error_out);
      if (!src || !pipe->AttachSource(pipe->config().sources[0].id, src, error_out)) {
        return false;
      }
    }
    const std::string out_id =
        pipe->config().outputs.empty() ? std::string("default") : pipe->config().outputs[0].id;
    auto sink = std::make_shared<ForwardingSink>(engine);
    if (!pipe->AttachSink(out_id, sink, error_out) || !pipe->Run(error_out)) {
      return false;
    }
  }

  std::string run_id;
  std::error_code ec;
  const fs::path manifest_p = fs::path(target_label) / "run_manifest.json";
  if (fs::exists(manifest_p, ec)) {
    std::ifstream mfs(manifest_p);
    if (mfs.is_open()) {
      try {
        const auto mj = nlohmann::json::parse(mfs);
        run_id = mj.value("run_id", "");
      } catch (...) {
      }
    }
  }
  engine->SetRunMetadata(run_id, target_label, files.size(), geom_epoch);
  report_out = engine->BuildReport();
  return true;
}

bool CandidateGeometryCompatible(const fs::path& cand_dir,
                                 const muon::conditions::DetectorGeometry* target_geom) {
  if (target_geom == nullptr) return true;
  std::error_code ec;
  // Check local config/system.json or ../config/system.json if present.
  std::array<fs::path, 3> probes = {cand_dir / "config", cand_dir.parent_path() / "config",
                                    cand_dir.parent_path() / "online" / "config"};
  for (const auto& cfg_dir : probes) {
    if (!fs::exists(cfg_dir / "link_mapping.csv", ec)) continue;
    muon::conditions::DetectorGeometry g;
    std::string err;
    if (!muon::conditions::DetectorGeometry::LoadFromLegacySiteDir(cfg_dir.string(), g, err)) {
      continue;
    }
    if (g.TrackerLayerCount() != target_geom->TrackerLayerCount()) {
      return false;
    }
    if (!g.layers().empty() && !target_geom->layers().empty()) {
      const double sx_a = g.layers()[0].size_x_mm;
      const double sx_b = target_geom->layers()[0].size_x_mm;
      if (std::fabs(sx_a - sx_b) > 25.0) {
        return false;
      }
    }
    return true;
  }
  return true;
}

struct RankedDir {
  fs::path dir{};
  double score{0.0};
  std::size_t file_count{0U};
};

void GatherCandidateDirs(const AutoRecalibrationOptions& opts,
                         const muon::conditions::DetectorGeometry* target_geom,
                         std::vector<RankedDir>& baseline_dirs_out,
                         std::vector<RankedDir>& cosmic_dirs_out) {
  baseline_dirs_out.clear();
  cosmic_dirs_out.clear();

  std::error_code ec;
  const fs::path target_p = fs::weakly_canonical(fs::path(opts.target_run_dir), ec);
  const fs::path target_dir =
      fs::is_regular_file(target_p, ec) ? target_p.parent_path() : target_p;
  const std::int64_t target_ts = ExtractTimestampKey(target_p.string());

  std::vector<fs::path> roots;
  for (const auto& s : opts.calib_search_dirs) {
    if (s.empty()) continue;
    const fs::path sp = fs::weakly_canonical(fs::path(s), ec);
    if (fs::exists(sp, ec)) roots.push_back(sp);
  }
  if (!target_dir.empty() && fs::exists(target_dir, ec)) {
    roots.push_back(target_dir);
    if (target_dir.has_parent_path()) {
      roots.push_back(target_dir.parent_path());
      if (target_dir.parent_path().has_parent_path()) {
        // Only climb to grandparent if grandparent is not a top-level filesystem root or whole repo.
        const auto gp = target_dir.parent_path().parent_path();
        const std::string gpn = ToLower(gp.filename().string());
        if (gpn != "golden" && gpn != "testdata" && gpn != "shentie" && gpn != "tmp" &&
            gpn != "v1") {
          roots.push_back(gp);
        }
      }
    }
  }

  std::set<std::string> visited;
  auto consider_dir = [&](const fs::path& d, int depth_from_root) {
    if (d.empty() || !fs::is_directory(d, ec)) return;
    const std::string key = fs::weakly_canonical(d, ec).string();
    if (key.empty() || !visited.insert(key).second) return;

    std::size_t dat_cnt = 0U;
    std::uint64_t total_bytes = 0U;
    for (const auto& e : fs::directory_iterator(d, ec)) {
      if (!e.is_regular_file(ec)) continue;
      if (IsSupportedCaptureExt(e.path())) {
        const auto sz = e.file_size(ec);
        if (sz > 0U) {
          ++dat_cnt;
          total_bytes += sz;
        }
      }
    }
    if (dat_cnt == 0U) return;

    const std::string lower_full = ToLower(key);
    const std::string lower_tail =
        ToLower(d.parent_path().filename().string() + "/" + d.filename().string());
    const std::int64_t cand_ts = ExtractTimestampKey(key);
    double time_penalty = 0.0;
    if (target_ts > 0 && cand_ts > 0) {
      time_penalty = std::min(50.0, static_cast<double>(std::llabs(cand_ts - target_ts)) / 10000.0);
    }

    if (IsBaselineDirName(lower_tail)) {
      double bscore = 100.0 - 5.0 * static_cast<double>(depth_from_root) - time_penalty;
      // Prefer same-parent baseline over distant baseline, and hv-on 0x0F baseline over nohv.
      if (d.parent_path() == target_dir.parent_path()) bscore += 30.0;
      if (lower_tail.find("/hv") != std::string::npos) bscore += 10.0;
      baseline_dirs_out.push_back(RankedDir{d, bscore, dat_cnt});
      return;
    }

    if (IsExcludedFromCosmicCalib(lower_tail)) return;
    if (!CandidateGeometryCompatible(d, target_geom)) return;

    double cscore = 0.0;
    // Prefer high-volume runs (>= 8 files or >= 15 MB) so ShadowCanary min_tracks>=200 is met.
    const double vol_bonus =
        std::min(45.0, 4.0 * std::log2(1.0 + static_cast<double>(dat_cnt)) +
                           3.0 * std::log2(1.0 + static_cast<double>(total_bytes) / (1024.0 * 1024.0)));
    cscore += vol_bonus;
    cscore -= time_penalty;
    if (key == target_dir.string()) {
      // Target directory itself is great if it has many more segments than max_target_segments,
      // otherwise modest priority behind high-stat sibling calibration runs.
      cscore += (opts.max_target_segments > 0U && dat_cnt > opts.max_target_segments * 2U) ? 28.0
                                                                                            : 10.0;
    } else if (d.parent_path() == target_dir.parent_path()) {
      cscore += 25.0;
    } else {
      cscore += 12.0;
    }
    // Nominal commissioning gain (gain0x0f / 3sigma) is cleaner for geometric alignment than
    // attenuated gain-scan points (0x3f/0x4f/0x5f/0x6f) on the same physical bench.
    if (lower_full.find("gain0x0f") != std::string::npos) {
      cscore += 18.0;
    }
    if (lower_tail.find("quiet") != std::string::npos ||
        lower_tail.find("calib") != std::string::npos ||
        lower_tail.find("cosmic") != std::string::npos) {
      cscore += 15.0;
    }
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

void CopyConditionsDbFiles(const fs::path& src, const fs::path& dst) {
  std::error_code ec;
  fs::remove_all(dst, ec);
  fs::create_directories(dst, ec);
  if (!fs::exists(src, ec)) return;
  for (const auto& entry : fs::directory_iterator(src, ec)) {
    if (entry.is_regular_file(ec)) {
      fs::copy_file(entry.path(), dst / entry.path().filename(),
                    fs::copy_options::overwrite_existing, ec);
    }
  }
}

bool TryPublishBaselineFromDir(const fs::path& bdir,
                               const muon::conditions::ChannelMap* cmap,
                               const std::string& conditions_db_dir,
                               std::string& selected_file_out,
                               std::int64_t& iov_id_out,
                               std::string& sha_out) {
  const auto bfiles = CollectCaptureFiles(bdir, 2U);
  for (const auto& bf : bfiles) {
    if (ToLower(fs::path(bf).extension().string()) != ".dat") continue;
    for (bool strict_0x0f : {true, false}) {
      muon::calibration::BaselineExtractorConfig bcfg{};
      bcfg.require_baseline_trigger_mode = strict_0x0f;
      bcfg.hv_state = (ToLower(bf).find("nohv") != std::string::npos)
                          ? muon::calibration::HvState::kOff
                          : muon::calibration::HvState::kOnNominal;
      muon::calibration::BaselineExtractor extractor(bcfg);
      muon::preprocess::RawDatChunkSource src(bf);
      const auto res = extractor.Extract(src, cmap);
      if (!res.ok || res.snapshot.meta.good_count == 0U) continue;

      muon::conditions::SqliteConditionsStore store;
      std::string err;
      if (!store.Open(conditions_db_dir, err)) return false;
      std::string blob_sha;
      if (!muon::calibration::StorePedestalCalibration(res.snapshot, store, nullptr,
                                                       /*compress_zstd=*/false, blob_sha, err)) {
        continue;
      }
      std::int64_t iov_id = 0;
      std::int64_t eff_from = 0;
      if (!muon::calibration::PublishPedestalCalibrationIov(
              res.snapshot, store, blob_sha, /*valid_from_utc_ns=*/1,
              muon::calibration::kPedestalIovDefaultTag, iov_id, eff_from, err)) {
        continue;
      }
      selected_file_out = bf;
      iov_id_out = iov_id;
      sha_out = blob_sha;
      return true;
    }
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
  if (opts.conditions_db_dir.empty()) {
    rep.error = "RunAutoRecalibration requires conditions_db_dir";
    return rep;
  }

  std::error_code ec;
  fs::create_directories(opts.conditions_db_dir, ec);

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

  std::shared_ptr<const muon::conditions::DetectorGeometry> target_geom;
  std::shared_ptr<const muon::conditions::ChannelMap> target_cmap;
  if (!EvaluateQcOnFiles(target_files, opts.target_run_dir, opts, profile, rep.initial_qc,
                         target_geom, target_cmap, rep.error)) {
    return rep;
  }
  rep.final_qc = rep.initial_qc;
  rep.ok = true;

  if (rep.initial_qc.usability_status != muon::qc::UsabilityStatus::kRecalibrationNeeded) {
    rep.recalibration_needed = false;
    return rep;
  }
  rep.recalibration_needed = true;

  // Diagnose specific calibration deficits from initial QC findings.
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
  if (ped_fallback_active) {
    rep.need_pedestal = true;
  }
  if (!rep.need_alignment && !rep.need_tuning) {
    rep.need_alignment = true;
    rep.need_tuning = true;
  }

  std::vector<RankedDir> baseline_cands;
  std::vector<RankedDir> cosmic_cands;
  GatherCandidateDirs(opts, target_geom.get(), baseline_cands, cosmic_cands);
  if (baseline_cands.empty() && cosmic_cands.empty()) {
    return rep;
  }

  rep.recalibration_attempted = true;
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  const fs::path snap_init =
      fs::temp_directory_path() / ("muon_autorecal_init_" + std::to_string(stamp));
  const fs::path snap_best =
      fs::temp_directory_path() / ("muon_autorecal_best_" + std::to_string(stamp));
  struct SnapCleanup {
    fs::path a;
    fs::path b;
    ~SnapCleanup() {
      std::error_code e;
      if (!a.empty()) fs::remove_all(a, e);
      if (!b.empty()) fs::remove_all(b, e);
    }
  } cleanup{snap_init, snap_best};

  CopyConditionsDbFiles(opts.conditions_db_dir, snap_init);

  // Step A: Try publishing a companion 0x0F pedestal baseline IOV if needed and available.
  // Keep it only if it does not degrade target track reconstruction / usability.
  if (rep.need_pedestal && !baseline_cands.empty()) {
    for (std::size_t bi = 0U; bi < std::min<std::size_t>(2U, baseline_cands.size()); ++bi) {
      std::string sel_bf;
      std::int64_t piov = 0;
      std::string psha;
      if (TryPublishBaselineFromDir(baseline_cands[bi].dir, target_cmap.get(),
                                    opts.conditions_db_dir, sel_bf, piov, psha)) {
        muon::qc::QcReport ped_qc{};
        std::shared_ptr<const muon::conditions::DetectorGeometry> g_tmp;
        std::shared_ptr<const muon::conditions::ChannelMap> c_tmp;
        std::string perr;
        if (EvaluateQcOnFiles(target_files, opts.target_run_dir, opts, profile, ped_qc, g_tmp,
                              c_tmp, perr) &&
            UsabilityRank(ped_qc.usability_status) <=
                UsabilityRank(rep.initial_qc.usability_status) &&
            (rep.initial_qc.tracks_total == 0U ||
             ped_qc.tracks_total * 2U >= rep.initial_qc.tracks_total)) {
          rep.pedestal_published = true;
          rep.selected_baseline_source = sel_bf;
          rep.pedestal_iov_id = piov;
          rep.pedestal_sha256 = psha;
          rep.final_qc = ped_qc;
          CopyConditionsDbFiles(opts.conditions_db_dir, snap_init);
          break;
        }
        // Revert mismatched baseline (e.g. different gain epoch) and continue.
        CopyConditionsDbFiles(snap_init, opts.conditions_db_dir);
      }
    }
  }

  if (rep.final_qc.usability_status != muon::qc::UsabilityStatus::kRecalibrationNeeded) {
    rep.promoted = true;
    rep.improved = true;
    return rep;
  }

  // Step B: Search top ranked cosmic calibration candidates (up to 4) for Shadow-Canary-qualified
  // 2-pass geometric alignment + layer tuning.
  CopyConditionsDbFiles(opts.conditions_db_dir, snap_best);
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
    CopyConditionsDbFiles(snap_init, opts.conditions_db_dir);
    const auto& cand = cosmic_cands[ci];
    const auto cfiles = CollectCaptureFiles(cand.dir, opts.max_calib_segments, kMaxCalibBytes);
    if (cfiles.empty()) continue;

    bool did_align = false;
    AlignmentCalibrationReport arep{};
    if (rep.need_alignment) {
      AlignmentCalibrationOptions aopts{};
      aopts.input_files = cfiles;
      aopts.config_path = opts.config_path;
      aopts.site_config_dir = opts.site_config_dir;
      aopts.detector_model = opts.detector_model;
      aopts.conditions_db_dir = opts.conditions_db_dir;
      aopts.contracts_dir = opts.contracts_dir;
      aopts.dut_layers = opts.dut_layers;
      aopts.has_mount_rotation_deg = opts.has_mount_rotation_deg;
      aopts.mount_rotation_deg = opts.mount_rotation_deg;
      aopts.trigger_reason = "periodic_qc_drift";
      aopts.publish_conditions = true;
      aopts.force_publish = false;  // Strictly enforce Shadow-Canary qualification!
      aopts.source_factory = opts.source_factory;

      arep = RunAlignmentCalibration(aopts);
      if (!arep.ok || !arep.published ||
          arep.solution.payload.tracks_used < opts.min_calib_tracks) {
        continue;
      }
      did_align = true;

      // When alignment came from a companion epoch dataset (e.g. nominal gain0x0f reference run)
      // and the target dataset itself has high clean cosmic statistics (>= 300 full tracks),
      // run a seeded fine closest-inlier polish on target_files to absorb sub-150 um intra-epoch
      // thermal/handling drift without risking unaligned Pass-1 crosstalk trapping.
      const fs::path target_canon = fs::weakly_canonical(
          fs::is_regular_file(fs::path(opts.target_run_dir), ec)
              ? fs::path(opts.target_run_dir).parent_path()
              : fs::path(opts.target_run_dir),
          ec);
      if (target_self_tunable && fs::weakly_canonical(cand.dir, ec) != target_canon &&
          !target_calib_files.empty()) {
        AlignmentCalibrationOptions seed_opts = aopts;
        seed_opts.input_files = target_calib_files;
        seed_opts.seed_alignment = arep.solution.payload;
        const auto seeded_rep = RunAlignmentCalibration(seed_opts);
        if (seeded_rep.ok && seeded_rep.published &&
            seeded_rep.solution.payload.tracks_used >= opts.min_calib_tracks) {
          arep = seeded_rep;
        }
      }
    }

    bool did_tune = false;
    LayerTuningReport trep{};
    const std::string tune_src_label =
        target_self_tunable ? opts.target_run_dir : cand.dir.string();
    if (rep.need_tuning || did_align) {
      LayerTuningOptions topts{};
      topts.input_files =
          (target_self_tunable && !target_calib_files.empty()) ? target_calib_files : cfiles;
      topts.config_path = opts.config_path;
      topts.site_config_dir = opts.site_config_dir;
      topts.detector_model = opts.detector_model;
      topts.conditions_db_dir = opts.conditions_db_dir;
      topts.contracts_dir = opts.contracts_dir;
      topts.dut_layers = opts.dut_layers;
      topts.has_mount_rotation_deg = opts.has_mount_rotation_deg;
      topts.mount_rotation_deg = opts.mount_rotation_deg;
      topts.publish_conditions = true;
      topts.force_publish = false;
      topts.source_factory = opts.source_factory;

      trep = RunOfflineLayerParameterTuning(topts);
      did_tune = trep.ok && trep.published;
    }

    muon::qc::QcReport cand_qc{};
    std::shared_ptr<const muon::conditions::DetectorGeometry> g_tmp;
    std::shared_ptr<const muon::conditions::ChannelMap> c_tmp;
    std::string qerr;
    if (!EvaluateQcOnFiles(target_files, opts.target_run_dir, opts, profile, cand_qc, g_tmp, c_tmp,
                           qerr)) {
      continue;
    }

    if (is_better_qc(cand_qc, best_qc)) {
      best_qc = cand_qc;
      CopyConditionsDbFiles(opts.conditions_db_dir, snap_best);
      if (did_align) {
        rep.alignment_published = true;
        rep.selected_alignment_source = cand.dir.string();
        rep.alignment_iov_id = arep.iov_id;
        rep.alignment_sha256 = arep.blob_sha256;
        rep.alignment_tracks_used = arep.solution.payload.tracks_used;
      }
      if (did_tune) {
        rep.tuning_published = true;
        rep.selected_tuning_source = tune_src_label;
        rep.tuning_iov_id = trep.iov_id;
        rep.tuning_sha256 = trep.blob_sha256;
        rep.tuning_tracks_used = trep.payload.tracks_evaluated;
      }
      if (best_qc.usability_status == muon::qc::UsabilityStatus::kScienceReady ||
          best_qc.usability_status == muon::qc::UsabilityStatus::kDegradedUsable) {
        break;  // Promoted to usable science state!
      }
    }
  }

  // Restore best snapshot (or initial snapshot if no candidate improved QC).
  if (UsabilityRank(best_qc.usability_status) > UsabilityRank(rep.initial_qc.usability_status)) {
    CopyConditionsDbFiles(snap_init, opts.conditions_db_dir);
    rep.rolled_back = true;
    rep.final_qc = rep.initial_qc;
  } else {
    CopyConditionsDbFiles(snap_best, opts.conditions_db_dir);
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

}  // namespace muon::calib
