#include <CLI/CLI.hpp>

#include <algorithm>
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
#include <nlohmann/json.hpp>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unordered_map>
#include <vector>

#include <boost/histogram.hpp>
#include <nanoarrow/nanoarrow.hpp>
#include <nanoarrow/nanoarrow_ipc.hpp>

#include "calib_commands.hh"
#include "muon/calibration/alignment_calibrator.hh"
#include "muon/calibration/auto_recalibrator.hh"
#include "muon/calibration/baseline_extractor.hh"
#include "muon/calibration/calibration_stages.hh"
#include "muon/calibration/layer_parameter_tuner.hh"
#include "muon/qc/qc_engine.hh"
#include "muon/conditions/channel_map.hh"
#include "muon/conditions/cli_config_env.hh"
#include "muon/conditions/conditions_store.hh"
#include "muon/conditions/detector_alignment.hh"
#include "muon/conditions/detector_geometry.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/column_schema.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/io/data_sinks.hh"
#include "muon/io/data_sources.hh"
#include "muon/io/edm_io.hh"
#include "muon/io/mcap_io.hh"
#include "muon/io/raw_stream_framer.hh"
#include "muon/monitoring/monitoring_stages.hh"
#include "muon/pipeline/pipeline_compiler.hh"
#include "muon/pipeline/stage_registry.hh"
#include "muon/preprocess/preprocess_stages.hh"
#include "muon/preprocess/raw_chunk_source.hh"
#include "muon/recon/cosmic_track_aligner.hh"
#include "muon/recon/recon_stages.hh"

namespace {

namespace bh = boost::histogram;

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
    if (!item.empty()) {
      out.push_back(item);
    }
  }
  return out;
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
  if (index == 0U && !output_path.empty()) {
    return output_path;
  }
  if (!output_dir.empty()) {
    const std::filesystem::path dir(output_dir);
    if (os.path.empty()) {
      return (dir / (os.id + DefaultExtForKind(os.kind))).string();
    }
    const std::filesystem::path rel(os.path);
    if (rel.is_relative()) {
      return (dir / rel).string();
    }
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
  if (kind == "edm") {
    return std::make_shared<muon::io::EdmBinarySink>(out_path, keep_cols);
  }
  if (kind == "mcap") {
    return std::make_shared<muon::io::McapFileSink>(out_path, run_id, keep_cols);
  }
  return std::make_shared<muon::io::JsonlSummarySink>(out_path, false, keep_cols);
}

std::vector<std::int8_t> ParseDutLayersCsv(const std::string& csv) {
  std::vector<std::int8_t> out;
  for (const auto& tok : SplitComma(csv)) {
    try {
      const int v = std::stoi(tok);
      if (v >= 0 && v < 16) {
        out.push_back(static_cast<std::int8_t>(v));
      }
    } catch (...) {
    }
  }
  return out;
}

bool ParseMountRotationCsv(const std::string& csv,
                           bool& has_out,
                           std::array<double, 3>& rot_deg_out,
                           std::string& err_out) {
  has_out = false;
  rot_deg_out = {0.0, 0.0, 0.0};
  if (csv.empty()) {
    return true;
  }
  const auto toks = SplitComma(csv);
  if (toks.size() != 3U) {
    err_out = "--mount-rotation expects 3 comma-separated degrees 'roll,pitch,yaw' (got '" + csv +
              "')";
    return false;
  }
  for (std::size_t i = 0U; i < 3U; ++i) {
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

struct PipelineOverrides {
  std::vector<std::int8_t> dut_layers{};
  std::vector<std::int8_t> disabled_layers{};
  bool has_mount_rot{false};
  std::array<double, 3> mount_rot{{0.0, 0.0, 0.0}};
  std::string hot_mask_spec{};
  double hot_strip_occ_limit{0.0};
  std::string clip_box{};

  [[nodiscard]] bool Any() const noexcept {
    return !dut_layers.empty() || !disabled_layers.empty() || has_mount_rot ||
           !hot_mask_spec.empty() || hot_strip_occ_limit > 0.0 || !clip_box.empty();
  }
};

nlohmann::json ResolveIovProvenanceJson(const muon::pipeline::ConditionsBundle& conds,
                                        std::int64_t query_ts_ns) {
  nlohmann::json out = nlohmann::json::object();
  const std::int64_t qts =
      (query_ts_ns > 0)
          ? query_ts_ns
          : static_cast<std::int64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::system_clock::now().time_since_epoch())
                    .count());
  const std::array<const char*, 4> kSubsystems = {
      "pedestal",
      "detector_alignment",
      "layer_tuning_profile",
      "station_extrinsics",
  };
  for (const char* sub : kSubsystems) {
    if (conds.conditions_store) {
      std::optional<muon::conditions::IovRecord> iov_opt;
      std::string err;
      const char* tag =
          (std::string_view(sub) == muon::conditions::kDetectorAlignmentSubsystem)
              ? muon::conditions::kDetectorAlignmentDefaultTag
              : "default";
      if (conds.conditions_store->ResolveIovAt(sub, tag, qts, iov_opt, err) &&
          iov_opt.has_value() && iov_opt->id > 0) {
        const auto& iov = *iov_opt;
        out[sub] = {
            {"iov_id", iov.id},
            {"tag", iov.tag},
            {"valid_from_ns", iov.valid_from_ns},
            {"blob_sha256", iov.blob_sha256},
            {"source", "conditions_db"},
        };
        continue;
      }
    }
    if (std::string_view(sub) == "pedestal" && !conds.pedestal_csv_path.empty()) {
      out[sub] = {{"source", "file"}, {"path", conds.pedestal_csv_path}};
    } else if (std::string_view(sub) == "layer_tuning_profile" &&
               !conds.layer_tuning_json_path.empty()) {
      out[sub] = {{"source", "file"}, {"path", conds.layer_tuning_json_path}};
    } else if (std::string_view(sub) == "station_extrinsics" && conds.has_mount_rotation_deg) {
      out[sub] = {{"source", "cli_mount_rotation"},
                  {"mount_rotation_deg", conds.mount_rotation_deg}};
    } else {
      out[sub] = {{"source", "none"}};
    }
  }
  return out;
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
              const std::string& site_config_dir,
              const std::string& detector_model,
              const std::string& conditions_db_dir,
              const std::string& dut_layers_csv,
              const std::string& disabled_layers_csv,
              const std::string& mount_rotation_csv,
              const std::string& hot_mask_spec,
              double hot_strip_occ_limit,
              const std::string& clip_box,
              std::uint32_t workers,
              const std::vector<std::string>& cli_taps) {
  std::string err;
  muon::pipeline::PipelineConfig cfg;
  if (!muon::pipeline::LoadPipelineConfigFromToml(config_path, cfg, err)) {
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
  if (workers > 0U) {
    opts.override_workers = workers;
  }
  if (!metrics_mode_str.empty()) {
    muon::pipeline::MetricsMode m;
    if (!muon::pipeline::ParseMetricsMode(metrics_mode_str, m)) {
      std::cerr << "error: invalid --metrics '" << metrics_mode_str << "'\n";
      return 1;
    }
    opts.override_metrics = m;
  }
  const auto parsed_dut = ParseDutLayersCsv(dut_layers_csv);
  const auto parsed_disabled = ParseDutLayersCsv(disabled_layers_csv);
  bool has_mount_rot = false;
  std::array<double, 3> mount_rot{0.0, 0.0, 0.0};
  if (!ParseMountRotationCsv(mount_rotation_csv, has_mount_rot, mount_rot, err)) {
    std::cerr << "error: " << err << "\n";
    return 1;
  }
  if (!site_config_dir.empty() || !detector_model.empty() || !conditions_db_dir.empty() ||
      !parsed_dut.empty() || !parsed_disabled.empty() || has_mount_rot || !hot_mask_spec.empty() ||
      hot_strip_occ_limit > 0.0 || !clip_box.empty()) {
    auto cb = cfg.conditions;
    if (!site_config_dir.empty()) {
      cb.site_config_dir = site_config_dir;
      cb.geometry.reset();
      cb.channel_map.reset();
    }
    if (!detector_model.empty()) {
      cb.detector_model = detector_model;
      if (site_config_dir.empty()) {
        cb.site_config_dir.clear();
        cb.geometry.reset();
        cb.channel_map.reset();
      }
    }
    if (!conditions_db_dir.empty()) {
      cb.conditions_db_path = conditions_db_dir;
      cb.conditions_store.reset();
    }
    if (!parsed_dut.empty()) {
      cb.dut_layers = parsed_dut;
      cb.geometry.reset();
    }
    if (!parsed_disabled.empty()) {
      cb.disabled_layers = parsed_disabled;
      cb.geometry.reset();
    }
    if (has_mount_rot) {
      cb.has_mount_rotation_deg = true;
      cb.mount_rotation_deg = mount_rot;
      cb.geometry.reset();
    }
    if (!hot_mask_spec.empty()) {
      cb.hot_mask_spec = hot_mask_spec;
    }
    if (hot_strip_occ_limit > 0.0) {
      cb.hot_strip_occupancy_limit = hot_strip_occ_limit;
    }
    if (!clip_box.empty()) {
      cb.clip_box = clip_box;
    }
    opts.override_conditions = cb;
  }

  if (!from_stage.empty() && !cfg.sources[0].path.empty()) {
    opts.resume_source = std::make_shared<muon::io::EdmFileSource>(cfg.sources[0].path);
  }

  std::unique_ptr<muon::pipeline::CompiledPipeline> pipe;
  if (!muon::pipeline::PipelineCompiler::Compile(cfg, opts, pipe, err)) {
    std::cerr << "compile error: " << err << "\n";
    return 1;
  }
  if (!conditions_db_dir.empty() || pipe->resolved_conditions().conditions_store) {
    const auto iovs = ResolveIovProvenanceJson(pipe->resolved_conditions(), 0);
    std::cerr << "[muon-pipe run] resolved_iovs: " << iovs.dump() << "\n";
  }

  // Attach primary + auxiliary sources.
  for (const auto& s : pipe->config().sources) {
    if (!from_stage.empty() && s.id == pipe->config().sources[0].id && opts.resume_source) {
      continue;  // already attached in Compile
    }
    auto src = muon::io::CreateDataSourceFromSpec(s, err);
    if (!src) {
      std::cerr << "source error (" << s.id << "): " << err << "\n";
      return 1;
    }
    if (!pipe->AttachSource(s.id, src, err)) {
      std::cerr << "attach source error: " << err << "\n";
      return 1;
    }
  }

  // Collect keep columns if --keep specified.
  std::vector<std::string> keep_cols;
  if (!opts.keep_stages.empty()) {
    for (const auto& sp : pipe->schema().specs()) {
      for (const auto& ks : opts.keep_stages) {
        if (sp.owner_stage == ks) {
          keep_cols.push_back(sp.tag);
        }
      }
    }
  }

  // Attach outputs.
  const std::string run_id = pipe->resolved_conditions().run_id;
  const auto& outputs = pipe->config().outputs;
  if (outputs.empty()) {
    if (!output_path.empty()) {
      auto sink = MakeSinkForPath(output_path, "", run_id, keep_cols);
      if (!pipe->AttachSink("default", sink, err)) {
        std::cerr << "attach sink error: " << err << "\n";
        return 1;
      }
    }
  } else {
    for (std::size_t idx = 0; idx < outputs.size(); ++idx) {
      const auto& os = outputs[idx];
      const std::string resolved = ResolveSinkPath(os, idx, output_path, output_dir);
      if (resolved.empty()) {
        continue;
      }
      const std::string kind_hint = (idx == 0U && !output_path.empty()) ? std::string{} : os.kind;
      const auto& cols = os.columns.empty() ? keep_cols : os.columns;
      auto sink = MakeSinkForPath(resolved, kind_hint, run_id, cols);
      if (!pipe->AttachSink(os.id, sink, err)) {
        std::cerr << "attach sink error (" << os.id << "): " << err << "\n";
        return 1;
      }
    }
  }

  // Attach static TOML [[taps]] and CLI `--tap stage:hz:path`.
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

  const auto dstats = pipe->DepotStats();
  if (dstats.readout_active != 0U || dstats.event_active != 0U) {
    std::cerr << "warning: active depot leases nonzero after Run: readout="
              << dstats.readout_active << " event=" << dstats.event_active << "\n";
  }

  nlohmann::json report{
      {"pipeline", pipe->config().name},
      {"stages_executed", pipe->execution_order()},
      {"depot",
       {{"readout_acquired", dstats.readout_acquired},
        {"readout_recycled", dstats.readout_recycled},
        {"readout_active", dstats.readout_active},
        {"event_acquired", dstats.event_acquired},
        {"event_recycled", dstats.event_recycled},
        {"event_active", dstats.event_active}}},
  };
  nlohmann::json st_arr = nlohmann::json::array();
  for (const auto& ms : pipe->MetricsSnapshots()) {
    nlohmann::json col_arr = nlohmann::json::array();
    for (const auto& oc : ms.output_columns) {
      col_arr.push_back({{"tag", oc.tag}, {"type", oc.type_name}, {"rows", oc.rows}});
    }
    nlohmann::json cg_obj = nlohmann::json::object();
    for (const auto& cg : ms.custom_gauges) {
      cg_obj[cg.name] = cg.value;
    }
    nlohmann::json ph_arr = nlohmann::json::array();
    for (const auto& ph : ms.physics_hists) {
      ph_arr.push_back({
          {"name", ph.name},
          {"min_val", ph.min_val},
          {"max_val", ph.max_val},
          {"entries", ph.entries},
          {"underflow", ph.underflow},
          {"overflow", ph.overflow},
          {"bins", ph.bins},
      });
    }
    st_arr.push_back({
        {"stage_id", ms.stage_id},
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
        {"tap_dropped", ms.tap_dropped},
    });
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
  const auto descs = reg.ListDescriptors();
  for (const auto& d : descs) {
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
      cols.push_back({{"slot", c.slot}, {"tag", c.tag}, {"type", c.type_name},
                      {"owner", c.owner_stage}});
    }
    nlohmann::json j{
        {"format", "edm"},
        {"file", info.file_path},
        {"byte_size", info.byte_size},
        {"version", info.format_version},
        {"frame_count", info.frame_count},
        {"columns", std::move(cols)},
    };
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
        {"raw_bytes_total", info.raw_bytes_total},
        {"fx3_frames", info.fx3_frames},
        {"topics", info.topics},
    };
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
  if (!requested.empty()) {
    return requested;
  }
  const char* candidates[] = {
      "core/configs/topologies/T1_standard_muon.toml",
      "configs/topologies/T1_standard_muon.toml",
      "/usr/share/muon_core/topologies/T1_standard_muon.toml",
#ifdef MUON_DEFAULT_TOPOLOGIES_DIR
      MUON_DEFAULT_TOPOLOGIES_DIR "/T1_standard_muon.toml",
#endif
  };
  std::error_code ec;
  for (const char* c : candidates) {
    if (c != nullptr && std::filesystem::exists(c, ec)) {
      return c;
    }
  }
  return "core/configs/topologies/T1_standard_muon.toml";
}

std::vector<std::string> CollectInputFiles(const std::string& input_path, std::size_t max_segments) {
  std::vector<std::string> files;
  std::error_code ec;
  if (std::filesystem::is_directory(input_path, ec)) {
    std::vector<std::string> mcaps;
    std::vector<std::string> dats;
    for (const auto& entry : std::filesystem::directory_iterator(input_path, ec)) {
      if (!entry.is_regular_file(ec)) continue;
      const std::string ext = entry.path().extension().string();
      if (ext == ".mcap") {
        mcaps.push_back(entry.path().string());
      } else if (ext == ".dat") {
        dats.push_back(entry.path().string());
      }
    }
    std::sort(mcaps.begin(), mcaps.end());
    std::sort(dats.begin(), dats.end());
    files = !mcaps.empty() ? std::move(mcaps) : std::move(dats);
  } else if (!input_path.empty()) {
    files.push_back(input_path);
  }
  if (max_segments > 0U && files.size() > max_segments) {
    files.resize(max_segments);
  }
  return files;
}

bool CompileSingleFilePipeline(const std::string& config_path,
                               const std::string& file_path,
                               const std::string& site_config_dir,
                               const std::string& detector_model,
                               const std::string& conditions_db_dir,
                               const std::string& until_stage,
                               std::unique_ptr<muon::pipeline::CompiledPipeline>& pipe_out,
                               std::string& err_out,
                               bool for_alignment = false,
                               const PipelineOverrides& ov = {}) {
  muon::pipeline::PipelineConfig cfg;
  if (!muon::pipeline::LoadPipelineConfigFromToml(config_path, cfg, err_out)) {
    return false;
  }
  if (for_alignment) {
    cfg.conditions.max_track_rmse_mm = std::max(cfg.conditions.max_track_rmse_mm, 6.0);
    for (auto& st : cfg.stages) {
      if (st.type == "PlanarSpacePointBuilder" || st.type == "LayerSpacePointBuilder") {
        st.params.Set("alignment_mode", "base_survey_only");
      } else if (st.type == "RansacWeightedTrackFitter" ||
                 st.type == "Coupled3dRansacTrackFitter" ||
                 st.type == "LinearTrackFitter" ||
                 st.type == "Decoupled2dLinearTrackFitter" ||
                 st.type == "Decoupled2dRansacTrackFitter") {
        st.params.Set("quality_scorer", "off");
        if (st.params.GetDouble("inlier_threshold_mm", 5.0) < 6.0) {
          st.params.Set("inlier_threshold_mm", "6.0");
        }
        if (st.params.GetDouble("max_rmse_mm", 3.0) < 6.0) {
          st.params.Set("max_rmse_mm", "6.0");
        }
      }
    }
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

  muon::pipeline::CompileOptions opts;
  opts.until_stage = until_stage;
  if (!site_config_dir.empty() || !detector_model.empty() || !conditions_db_dir.empty() ||
      ov.Any()) {
    auto cb = cfg.conditions;
    if (!site_config_dir.empty()) {
      cb.site_config_dir = site_config_dir;
      cb.geometry.reset();
      cb.channel_map.reset();
    }
    if (!detector_model.empty()) {
      cb.detector_model = detector_model;
      if (site_config_dir.empty()) {
        cb.site_config_dir.clear();
        cb.geometry.reset();
        cb.channel_map.reset();
      }
    }
    if (!conditions_db_dir.empty()) {
      cb.conditions_db_path = conditions_db_dir;
      cb.conditions_store.reset();
    }
    if (!ov.dut_layers.empty()) {
      cb.dut_layers = ov.dut_layers;
      cb.geometry.reset();
    }
    if (!ov.disabled_layers.empty()) {
      cb.disabled_layers = ov.disabled_layers;
      cb.geometry.reset();
    }
    if (ov.has_mount_rot) {
      cb.has_mount_rotation_deg = true;
      cb.mount_rotation_deg = ov.mount_rot;
      cb.geometry.reset();
    }
    if (!ov.hot_mask_spec.empty()) {
      cb.hot_mask_spec = ov.hot_mask_spec;
    }
    if (ov.hot_strip_occ_limit > 0.0) {
      cb.hot_strip_occupancy_limit = ov.hot_strip_occ_limit;
    }
    if (!ov.clip_box.empty()) {
      cb.clip_box = ov.clip_box;
    }
    opts.override_conditions = cb;
  }

  if (!muon::pipeline::PipelineCompiler::Compile(cfg, opts, pipe_out, err_out)) {
    return false;
  }
  for (const auto& s : pipe_out->config().sources) {
    auto src = muon::io::CreateDataSourceFromSpec(s, err_out);
    if (!src || !pipe_out->AttachSource(s.id, src, err_out)) {
      return false;
    }
  }
  return true;
}

int HandleAlign(const std::string& input_path,
                const std::string& config_path,
                const std::string& output_json,
                const std::string& report_json,
                const std::string& site_config_dir,
                const std::string& detector_model,
                const std::string& conditions_db_dir,
                const std::string& contracts_dir,
                const std::string& dut_layers_csv,
                const std::string& disabled_layers_csv,
                const std::string& mount_rotation_csv,
                const std::string& hot_mask_spec,
                double hot_strip_occ_limit,
                const std::string& clip_box,
                bool publish_conditions,
                bool force_publish,
                const std::string& trigger_reason,
                std::int64_t valid_from_utc_ns,
                std::size_t max_iterations,
                std::size_t max_segments,
                std::size_t target_tracks) {
  const std::string cfg_path = ResolveDefaultTopologyConfig(config_path);
  const auto all_files = CollectInputFiles(input_path, 0U);
  const std::size_t files_available = all_files.size();
  auto files = all_files;
  if (max_segments > 0U && files.size() > max_segments) {
    files.resize(max_segments);
  }
  if (files.empty()) {
    std::cerr << "align error: no .mcap/.dat files found at '" << input_path << "'\n";
    return 1;
  }
  const auto dut_layers = ParseDutLayersCsv(dut_layers_csv);
  const auto disabled_layers = ParseDutLayersCsv(disabled_layers_csv);
  bool has_mount_rot = false;
  std::array<double, 3> mount_rot{0.0, 0.0, 0.0};
  std::string err;
  if (!ParseMountRotationCsv(mount_rotation_csv, has_mount_rot, mount_rot, err)) {
    std::cerr << "align error: " << err << "\n";
    return 1;
  }

  muon::calib::AlignmentCalibrationOptions opts{};
  opts.input_files = files;
  opts.config_path = cfg_path;
  opts.site_config_dir = site_config_dir;
  opts.detector_model = detector_model;
  opts.conditions_db_dir = conditions_db_dir;
  opts.contracts_dir = contracts_dir;
  opts.dut_layers = dut_layers;
  opts.disabled_layers = disabled_layers;
  opts.hot_mask_spec = hot_mask_spec;
  opts.hot_strip_occupancy_limit = hot_strip_occ_limit;
  opts.clip_box = clip_box;
  opts.has_mount_rotation_deg = has_mount_rot;
  opts.mount_rotation_deg = mount_rot;
  opts.trigger_reason = trigger_reason.empty() ? "manual_calibration" : trigger_reason;
  opts.valid_from_utc_ns = valid_from_utc_ns;
  opts.max_iterations = max_iterations;
  opts.target_tracks = target_tracks;
  opts.publish_conditions = publish_conditions;
  opts.force_publish = force_publish;
  opts.source_factory = [](const muon::pipeline::SourceSpec& s, std::string& e) {
    return muon::io::CreateDataSourceFromSpec(s, e);
  };

  const auto rep = muon::calib::RunAlignmentCalibration(opts);
  if (!rep.error.empty() && (!rep.ok || (publish_conditions && !rep.published))) {
    const nlohmann::json ej{{"ok", false}, {"command", "align"}, {"error", rep.error}};
    if (!report_json.empty()) {
      std::ofstream rfs(report_json, std::ios::out | std::ios::trunc);
      if (rfs.is_open()) rfs << ej.dump(2) << "\n";
    }
    std::cout << ej.dump(2) << "\n";
    std::cerr << "align error: " << rep.error << "\n";
    return 1;
  }
  auto pay = rep.solution.payload;
  if (pay.geometry_epoch_id == 0U) {
    pay.geometry_epoch_id = 1U;
  }
  const bool published = rep.published;
  const std::string& published_sha256 = rep.blob_sha256;
  const std::int64_t published_iov_id = rep.iov_id;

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
  const double dx1_b = (pay.layers.size() > 1U) ? pay.layers[1].mean_res_x_before_mm : 0.0;
  const double dx1_a = (pay.layers.size() > 1U) ? pay.layers[1].mean_res_x_after_mm : 0.0;
  const double dy1_b = (pay.layers.size() > 1U) ? pay.layers[1].mean_res_y_before_mm : 0.0;
  const double dy1_a = (pay.layers.size() > 1U) ? pay.layers[1].mean_res_y_after_mm : 0.0;

  const std::size_t files_processed =
      (rep.files_processed > 0U) ? rep.files_processed : files.size();
  std::string stop_reason = rep.stop_reason;
  if (stop_reason != "target_tracks_reached" && max_segments > 0U &&
      files_available > files.size()) {
    stop_reason = "max_segments_reached";
  }
  nlohmann::json j{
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
      {"max_segments", max_segments},
      {"target_tracks", target_tracks},
      {"stop_reason", stop_reason},
      {"tracks_used", pay.tracks_used},
      {"iterations_run", pay.iterations_run},
      {"converged", pay.converged},
      {"shadow_canary_passed", pay.shadow_canary_passed},
      {"shadow_canary_reason", pay.shadow_canary_reason},
      {"condition_number", pay.condition_number},
      {"twist_weak_mode_mrad_per_m", pay.twist_weak_mode_mrad_per_m},
      {"z_sag_slope_mm", pay.z_sag_slope_mm},
      {"rms_residual_before_mm", pay.rms_residual_before_mm},
      {"rms_residual_after_mm", pay.rms_residual_after_mm},
      {"mean_dx1_before_mm", dx1_b},
      {"mean_dx1_after_mm", dx1_a},
      {"mean_dy1_before_mm", dy1_b},
      {"mean_dy1_after_mm", dy1_a},
      {"published", published},
      {"blob_sha256", published_sha256},
      {"iov_id", published_iov_id},
      {"published_to_conditions_db", published},
      {"published_blob_sha256", published_sha256},
      {"published_iov_id", published_iov_id},
      {"layers", std::move(layers)},
  };
  const std::string dumped = j.dump(2) + "\n";
  if (!output_json.empty()) {
    std::ofstream ofs(output_json, std::ios::out | std::ios::trunc);
    if (!ofs.is_open()) {
      std::cerr << "align error: failed to open '" << output_json << "'\n";
      return 1;
    }
    ofs << dumped;
  }
  if (!report_json.empty()) {
    std::ofstream rfs(report_json, std::ios::out | std::ios::trunc);
    if (rfs.is_open()) rfs << dumped;
  }
  std::cout << dumped;
  return pay.tracks_used > 0U ? 0 : 1;
}

class MemoryTrackExportCollector final : public muon::pipeline::IDataSink {
 public:
  explicit MemoryTrackExportCollector(std::vector<muon::edm::Track>& tracks) : tracks_(tracks) {}
  [[nodiscard]] std::string_view Name() const noexcept override { return "MemoryTrackExportCollector"; }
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
    const auto& tbl = frame.ConstColumn<muon::edm::Track>(tr_slot_);
    for (const auto& t : tbl.rows()) {
      tracks_.push_back(t);
    }
    return true;
  }
  [[nodiscard]] bool Close(std::string&) override { return true; }

 private:
  std::vector<muon::edm::Track>& tracks_;
  muon::edm::SlotId tr_slot_{muon::edm::kInvalidSlotId};
};

struct ExportTrackRow {
  muon::edm::Track track{};
  std::uint32_t file_index{0U};
  std::string source_file{};
  std::uint64_t utc_timestamp_ns{0U};
  std::string timestamp_quality{"file_mtime_utc"};
};

std::string CsvEscape(std::string_view sv) {
  if (sv.find_first_of(",\"\r\n") == std::string_view::npos) {
    return std::string(sv);
  }
  std::string out;
  out.reserve(sv.size() + 2U);
  out.push_back('"');
  for (char c : sv) {
    if (c == '"') out.push_back('"');
    out.push_back(c);
  }
  out.push_back('"');
  return out;
}

std::uint64_t GetFileMtimeUtcNs(const std::string& path) noexcept {
  struct stat st{};
  if (::stat(path.c_str(), &st) != 0) {
    return 0U;
  }
  if (st.st_mtim.tv_sec < 0) return 0U;
  return static_cast<std::uint64_t>(st.st_mtim.tv_sec) * 1000000000ULL +
         static_cast<std::uint64_t>(std::max<long>(0L, st.st_mtim.tv_nsec));
}

bool ParseIso8601UtcNs(std::string_view sv, std::uint64_t& out_ns) noexcept {
  // Supports YYYY-MM-DDTHH:MM:SS[Z] or YYYY-MM-DD HH:MM:SS[Z]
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
    if (s.size() >= 2U && s.front() == '"' && s.back() == '"') {
      s = s.substr(1U, s.size() - 2U);
    }
    return s;
  };
  auto split_csv = [&](const std::string& line) {
    std::vector<std::string> cols;
    std::stringstream ss(line);
    std::string item;
    while (std::getline(ss, item, ',')) {
      cols.push_back(trim(item));
    }
    return cols;
  };

  std::string line;
  int file_col = 0;
  int ts_col = 1;
  bool parsed_header = false;
  while (std::getline(ifs, line)) {
    if (line.empty() || line[0] == '#') continue;
    auto cols = split_csv(line);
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
        // Heuristic: if seconds (~1e9) or ms (~1e12), normalize to ns.
        if (ts_ns > 1000000000ULL && ts_ns < 100000000000ULL) {
          ts_ns *= 1000000000ULL;
        } else if (ts_ns >= 1000000000000ULL && ts_ns < 1000000000000000ULL) {
          ts_ns *= 1000000ULL;
        }
      } catch (...) {
        err = "invalid timestamp '" + val + "' for '" + key + "' in --time-manifest";
        return false;
      }
    }
    out_map[key] = ts_ns;
  }
  return true;
}

bool WriteTracksArrowIpcFile(const std::string& out_path,
                             const std::vector<ExportTrackRow>& rows,
                             const std::string& coordinate_frame,
                             const std::string& pose_source,
                             const std::array<double, 3>& mount_rotation_deg,
                             std::string& err) {
  nanoarrow::UniqueSchema schema;
  ArrowSchemaInit(schema.get());
  constexpr int64_t kCols = 20;
  if (ArrowSchemaSetTypeStruct(schema.get(), kCols) != NANOARROW_OK) {
    err = "ArrowSchemaSetTypeStruct failed";
    return false;
  }
  struct ColDef {
    const char* name;
    ArrowType type;
  };
  static constexpr ColDef kDefs[kCols] = {
      {"event_key", NANOARROW_TYPE_UINT64},
      {"trigger_id", NANOARROW_TYPE_UINT32},
      {"timestamp_ns", NANOARROW_TYPE_UINT64},
      {"ref_z_mm", NANOARROW_TYPE_DOUBLE},
      {"x0_mm", NANOARROW_TYPE_DOUBLE},
      {"y0_mm", NANOARROW_TYPE_DOUBLE},
      {"kx", NANOARROW_TYPE_DOUBLE},
      {"ky", NANOARROW_TYPE_DOUBLE},
      {"theta_deg", NANOARROW_TYPE_DOUBLE},
      {"phi_deg", NANOARROW_TYPE_DOUBLE},
      {"rmse_mm", NANOARROW_TYPE_DOUBLE},
      {"chi2", NANOARROW_TYPE_DOUBLE},
      {"ndf", NANOARROW_TYPE_UINT16},
      {"n_planes", NANOARROW_TYPE_UINT16},
      {"quality_flags", NANOARROW_TYPE_UINT8},
      {"file_index", NANOARROW_TYPE_UINT32},
      {"source_file", NANOARROW_TYPE_STRING},
      {"utc_timestamp_ns", NANOARROW_TYPE_UINT64},
      {"timestamp_quality", NANOARROW_TYPE_STRING},
      {"frame_id", NANOARROW_TYPE_UINT8},
  };
  for (int64_t c = 0; c < kCols; ++c) {
    if (ArrowSchemaSetType(schema->children[c], kDefs[c].type) != NANOARROW_OK ||
        ArrowSchemaSetName(schema->children[c], kDefs[c].name) != NANOARROW_OK) {
      err = std::string("failed initializing Arrow column ") + kDefs[c].name;
      return false;
    }
  }
  {
    nanoarrow::UniqueBuffer meta_buf;
    if (ArrowMetadataBuilderInit(meta_buf.get(), nullptr) == NANOARROW_OK) {
      auto add_kv = [&](const char* k, const std::string& v) {
        (void)ArrowMetadataBuilderAppend(
            meta_buf.get(), ArrowCharView(k),
            ArrowStringView{v.data(), static_cast<int64_t>(v.size())});
      };
      add_kv("muon.coordinate_frame", coordinate_frame);
      add_kv("muon.pose_source", pose_source);
      std::ostringstream mrot_ss;
      mrot_ss << mount_rotation_deg[0] << ',' << mount_rotation_deg[1] << ','
              << mount_rotation_deg[2];
      add_kv("muon.mount_rotation_deg", mrot_ss.str());
      (void)ArrowSchemaSetMetadata(schema.get(),
                                   reinterpret_cast<const char*>(meta_buf->data));
    }
  }

  FILE* fp = std::fopen(out_path.c_str(), "wb");
  if (fp == nullptr) {
    err = "failed to open output Arrow file '" + out_path + "'";
    return false;
  }
  ArrowIpcOutputStream stream{};
  if (ArrowIpcOutputStreamInitFile(&stream, fp, /*close_on_release=*/1) != NANOARROW_OK) {
    std::fclose(fp);
    err = "ArrowIpcOutputStreamInitFile failed";
    return false;
  }
  nanoarrow::ipc::UniqueWriter writer;
  if (ArrowIpcWriterInit(writer.get(), &stream) != NANOARROW_OK) {
    err = "ArrowIpcWriterInit failed";
    return false;
  }
  ArrowError aerr{};
  if (ArrowIpcWriterStartFile(writer.get(), &aerr) != NANOARROW_OK ||
      ArrowIpcWriterWriteSchema(writer.get(), schema.get(), &aerr) != NANOARROW_OK) {
    err = std::string("Arrow IPC start/schema failed: ") + aerr.message;
    return false;
  }

  constexpr std::size_t kBatchSize = 65536U;
  for (std::size_t start = 0; start < rows.size(); start += kBatchSize) {
    const std::size_t end = std::min(rows.size(), start + kBatchSize);
    nanoarrow::UniqueArray array;
    if (ArrowArrayInitFromSchema(array.get(), schema.get(), &aerr) != NANOARROW_OK ||
        ArrowArrayStartAppending(array.get()) != NANOARROW_OK) {
      err = std::string("ArrowArrayInit failed: ") + aerr.message;
      return false;
    }
    for (std::size_t i = start; i < end; ++i) {
      const auto& row = rows[i];
      const auto& t = row.track;
      const double rmse_tot = std::hypot(t.rmse_x_mm, t.rmse_y_mm);
      const std::uint64_t n_planes =
          static_cast<std::uint64_t>(t.n_layers_x) + static_cast<std::uint64_t>(t.n_layers_y);
      int rc = ArrowArrayAppendUInt(array->children[0], t.event_key);
      rc |= ArrowArrayAppendUInt(array->children[1], t.trigger_id);
      rc |= ArrowArrayAppendUInt(array->children[2], t.t0_ns);
      rc |= ArrowArrayAppendDouble(array->children[3], t.ref_z_mm);
      rc |= ArrowArrayAppendDouble(array->children[4], t.x0_mm);
      rc |= ArrowArrayAppendDouble(array->children[5], t.y0_mm);
      rc |= ArrowArrayAppendDouble(array->children[6], t.kx);
      rc |= ArrowArrayAppendDouble(array->children[7], t.ky);
      rc |= ArrowArrayAppendDouble(array->children[8], t.theta_deg);
      rc |= ArrowArrayAppendDouble(array->children[9], t.phi_deg);
      rc |= ArrowArrayAppendDouble(array->children[10], rmse_tot);
      rc |= ArrowArrayAppendDouble(array->children[11], t.chi2);
      rc |= ArrowArrayAppendUInt(array->children[12], t.ndf);
      rc |= ArrowArrayAppendUInt(array->children[13], n_planes);
      rc |= ArrowArrayAppendUInt(array->children[14], t.quality_flags);
      rc |= ArrowArrayAppendUInt(array->children[15], row.file_index);
      rc |= ArrowArrayAppendString(
          array->children[16],
          ArrowStringView{row.source_file.data(), static_cast<int64_t>(row.source_file.size())});
      rc |= ArrowArrayAppendUInt(array->children[17], row.utc_timestamp_ns);
      rc |= ArrowArrayAppendString(
          array->children[18],
          ArrowStringView{row.timestamp_quality.data(),
                          static_cast<int64_t>(row.timestamp_quality.size())});
      rc |= ArrowArrayAppendUInt(array->children[19], t.frame_id);
      rc |= ArrowArrayFinishElement(array.get());
      if (rc != NANOARROW_OK) {
        err = "ArrowArrayAppend failed";
        return false;
      }
    }
    if (ArrowArrayFinishBuildingDefault(array.get(), &aerr) != NANOARROW_OK) {
      err = std::string("ArrowArrayFinishBuilding failed: ") + aerr.message;
      return false;
    }
    ArrowArrayView view{};
    if (ArrowArrayViewInitFromSchema(&view, schema.get(), &aerr) != NANOARROW_OK) {
      err = std::string("ArrowArrayViewInit failed: ") + aerr.message;
      return false;
    }
    if (ArrowArrayViewSetArray(&view, array.get(), &aerr) != NANOARROW_OK ||
        ArrowIpcWriterWriteArrayView(writer.get(), &view, &aerr) != NANOARROW_OK) {
      ArrowArrayViewReset(&view);
      err = std::string("ArrowIpcWriterWriteArrayView failed: ") + aerr.message;
      return false;
    }
    ArrowArrayViewReset(&view);
  }

  if (ArrowIpcWriterWriteArrayView(writer.get(), nullptr, &aerr) != NANOARROW_OK ||
      ArrowIpcWriterFinalizeFile(writer.get(), &aerr) != NANOARROW_OK) {
    err = std::string("ArrowIpcWriterFinalizeFile failed: ") + aerr.message;
    return false;
  }
  return true;
}

int HandleExport(const std::string& input_path,
                 const std::string& config_path,
                 const std::string& output_path,
                 const std::string& format_arg,
                 const std::string& site_config_dir,
                 const std::string& detector_model,
                 const std::string& conditions_db_dir,
                 const std::string& working_point = "all",
                 const std::string& dut_layers_csv = {},
                 const std::string& disabled_layers_csv = {},
                 const std::string& mount_rotation_csv = {},
                 const std::string& hot_mask_spec = {},
                 double hot_strip_occ_limit = 0.0,
                 const std::string& clip_box = {},
                 const std::string& time_manifest_csv = {},
                 double tz_offset_hours = 0.0) {
  const auto t0 = std::chrono::steady_clock::now();
  const std::string cfg_path = ResolveDefaultTopologyConfig(config_path);
  const auto files = CollectInputFiles(input_path, 0U);
  if (files.empty()) {
    std::cerr << "export error: no input files found at '" << input_path << "'\n";
    return 1;
  }
  if (working_point != "all" && working_point != "tight" && working_point != "mva" &&
      working_point != "mva_guarded") {
    std::cerr << "export error: unsupported --working-point '" << working_point
              << "' (expected all|tight|mva|mva_guarded)\n";
    return 1;
  }

  std::string fmt = format_arg;
  if (fmt.empty() || fmt == "auto") {
    const std::string ext = std::filesystem::path(output_path).extension().string();
    fmt = (ext == ".csv") ? "csv" : "arrow";
  }
  if (fmt != "arrow" && fmt != "csv") {
    std::cerr << "export error: unsupported format '" << fmt << "' (expected arrow|csv)\n";
    return 1;
  }

  std::string err;
  PipelineOverrides ov{};
  ov.dut_layers = ParseDutLayersCsv(dut_layers_csv);
  ov.disabled_layers = ParseDutLayersCsv(disabled_layers_csv);
  if (!ParseMountRotationCsv(mount_rotation_csv, ov.has_mount_rot, ov.mount_rot, err)) {
    std::cerr << "export error: " << err << "\n";
    return 1;
  }
  ov.hot_mask_spec = hot_mask_spec;
  ov.hot_strip_occ_limit = hot_strip_occ_limit;
  ov.clip_box = clip_box;

  std::unordered_map<std::string, std::uint64_t> time_manifest;
  if (!LoadTimeManifestCsv(time_manifest_csv, time_manifest, err)) {
    std::cerr << "export error: " << err << "\n";
    return 1;
  }

  std::error_code rel_ec;
  const std::filesystem::path base_in(input_path);
  const bool input_is_dir = std::filesystem::is_directory(base_in, rel_ec);
  const std::int64_t tz_offset_ns =
      static_cast<std::int64_t>(std::llround(tz_offset_hours * 3600.0)) * 1000000000LL;
  constexpr std::uint64_t kUtcEpochFloorNs = 1000000000000000000ULL;  // ~2001-09-09 UTC

  std::vector<ExportTrackRow> all_rows;
  nlohmann::json file_manifest_arr = nlohmann::json::array();
  nlohmann::json resolved_iovs = nlohmann::json::object();
  std::array<double, 3> resolved_mount_rot{{0.0, 0.0, 0.0}};
  std::string pose_source = "identity";
  bool iov_captured = false;
  for (std::size_t fi = 0U; fi < files.size(); ++fi) {
    const auto& f = files[fi];
    std::unique_ptr<muon::pipeline::CompiledPipeline> pipe;
    if (!CompileSingleFilePipeline(cfg_path, f, site_config_dir, detector_model, conditions_db_dir,
                                   "", pipe, err, /*for_alignment=*/false, ov)) {
      std::cerr << "export compile error (" << f << "): " << err << "\n";
      return 1;
    }
    if (!iov_captured) {
      const auto& rc = pipe->resolved_conditions();
      // Resolve IOV provenance at manifest timestamp if available, else 0.
      std::int64_t iov_query_ts = 0;
      const std::filesystem::path fp_q(f);
      const std::string q_base = fp_q.filename().string();
      if (auto it = time_manifest.find(q_base); it != time_manifest.end()) {
        iov_query_ts = static_cast<std::int64_t>(it->second);
      }
      resolved_iovs = ResolveIovProvenanceJson(rc, iov_query_ts);
      if (rc.geometry) {
        resolved_mount_rot = rc.geometry->site_rotation_deg();
      }
      if (ov.has_mount_rot) {
        resolved_mount_rot = ov.mount_rot;
        const bool is_zero = std::fabs(ov.mount_rot[0]) <= 1e-6 &&
                             std::fabs(ov.mount_rot[1]) <= 1e-6 &&
                             std::fabs(ov.mount_rot[2]) <= 1e-6;
        pose_source = is_zero ? "identity" : "cli_mount_rotation";
        resolved_iovs["station_extrinsics"] = {{"source", pose_source},
                                               {"mount_rotation_deg", resolved_mount_rot}};
      } else if (resolved_iovs.contains("station_extrinsics") &&
                 resolved_iovs["station_extrinsics"].value("source", "") == "conditions_db") {
        pose_source = "station_extrinsics_iov";
        if (rc.conditions_store) {
          muon::conditions::BlobRecord blob{};
          std::string berr;
          const std::string sha =
              resolved_iovs["station_extrinsics"].value("blob_sha256", std::string{});
          if (!sha.empty() && rc.conditions_store->GetBlob(sha, blob, berr)) {
            try {
              const auto pj = nlohmann::json::parse(blob.bytes);
              if (pj.contains("site_rotation_deg") && pj["site_rotation_deg"].is_array() &&
                  pj["site_rotation_deg"].size() == 3U) {
                resolved_mount_rot = {pj["site_rotation_deg"][0].get<double>(),
                                      pj["site_rotation_deg"][1].get<double>(),
                                      pj["site_rotation_deg"][2].get<double>()};
              }
            } catch (...) {
            }
          }
        }
      } else if (std::fabs(resolved_mount_rot[0]) > 1e-6 ||
                 std::fabs(resolved_mount_rot[1]) > 1e-6 ||
                 std::fabs(resolved_mount_rot[2]) > 1e-6) {
        pose_source = "system_json";
      } else {
        pose_source = "identity";
      }
      iov_captured = true;
    }
    std::vector<muon::edm::Track> file_tracks;
    auto sink = std::make_shared<MemoryTrackExportCollector>(file_tracks);
    if (!pipe->AttachSink("default", sink, err) || !pipe->Run(err)) {
      std::cerr << "export run error (" << f << "): " << err << "\n";
      return 1;
    }

    const std::filesystem::path fp(f);
    std::string rel_name = fp.filename().string();
    if (input_is_dir) {
      const auto r = std::filesystem::relative(fp, base_in, rel_ec);
      if (!rel_ec && !r.empty()) {
        rel_name = r.generic_string();
      }
    }
    const std::string ext = fp.extension().string();
    const bool is_native_container = (ext == ".mcap" || ext == ".edm");

    // Determine per-file UTC anchor & quality precedence:
    //   native_utc > manifest_utc > path_utc > file_mtime_utc
    std::uint64_t manifest_base_ns = 0U;
    bool has_manifest = false;
    if (!time_manifest.empty()) {
      if (auto it = time_manifest.find(rel_name); it != time_manifest.end()) {
        manifest_base_ns = it->second;
        has_manifest = true;
      } else if (auto it2 = time_manifest.find(fp.filename().string()); it2 != time_manifest.end()) {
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
      ExportTrackRow row{};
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
    file_manifest_arr.push_back({
        {"file_index", fi},
        {"source_file", rel_name},
        {"tracks_total", file_tracks.size()},
        {"timestamp_quality", file_quality},
        {"base_utc_ns", file_base_utc_ns},
    });
  }

  std::size_t n_tier1_tight = 0U;
  std::size_t n_tier2_mva = 0U;
  std::size_t n_tier2_guarded = 0U;
  std::vector<ExportTrackRow> rows;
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

  FineQuantileHist1D td_rmse(4000U, 0.0, 40.0);
  FineQuantileHist1D td_theta(1800U, 0.0, 90.0);
  std::size_t n_6p = 0U;
  std::size_t n_frame_det = 0U;
  std::size_t n_frame_world = 0U;
  for (const auto& r : rows) {
    const auto& t = r.track;
    td_rmse.update(std::hypot(t.rmse_x_mm, t.rmse_y_mm));
    td_theta.update(t.theta_deg);
    if (muon::edm::IsTrackFullPlane(t.quality_flags)) ++n_6p;
    if (t.frame_id == muon::edm::kTrackFrameWorld) {
      ++n_frame_world;
    } else {
      ++n_frame_det;
    }
  }
  const std::string coordinate_frame =
      (n_frame_world > 0U && n_frame_det == 0U)
          ? "site_world"
          : ((n_frame_world > 0U && n_frame_det > 0U)
                 ? "mixed"
                 : ((pose_source != "identity") ? "site_world" : "detector"));

  const auto parent = std::filesystem::path(output_path).parent_path();
  if (!parent.empty()) {
    std::error_code ec;
    std::filesystem::create_directories(parent, ec);
  }

  if (fmt == "csv") {
    std::ofstream ofs(output_path, std::ios::out | std::ios::trunc);
    if (!ofs.is_open()) {
      std::cerr << "export error: failed to open '" << output_path << "'\n";
      return 1;
    }
    ofs << "event_key,trigger_id,timestamp_ns,ref_z_mm,x0_mm,y0_mm,kx,ky,theta_deg,phi_deg,"
           "rmse_mm,chi2,ndf,n_planes,quality_flags,file_index,source_file,utc_timestamp_ns,"
           "timestamp_quality,frame_id\n";
    for (const auto& r : rows) {
      const auto& t = r.track;
      ofs << t.event_key << ',' << t.trigger_id << ',' << t.t0_ns << ',' << t.ref_z_mm << ','
          << t.x0_mm << ',' << t.y0_mm << ',' << t.kx << ',' << t.ky << ',' << t.theta_deg << ','
          << t.phi_deg << ',' << std::hypot(t.rmse_x_mm, t.rmse_y_mm) << ',' << t.chi2 << ','
          << t.ndf << ',' << (t.n_layers_x + t.n_layers_y) << ','
          << static_cast<unsigned>(t.quality_flags) << ',' << r.file_index << ','
          << CsvEscape(r.source_file) << ',' << r.utc_timestamp_ns << ','
          << r.timestamp_quality << ',' << static_cast<unsigned>(t.frame_id) << '\n';
    }
  } else {
    if (!WriteTracksArrowIpcFile(output_path, rows, coordinate_frame, pose_source,
                                 resolved_mount_rot, err)) {
      std::cerr << "export error: " << err << "\n";
      return 1;
    }
  }

  std::error_code ec;
  const std::uint64_t bytes_written = std::filesystem::file_size(output_path, ec);
  const double elapsed_s =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  nlohmann::json j{
      {"ok", true},
      {"format", fmt},
      {"working_point", working_point},
      {"coordinate_frame", coordinate_frame},
      {"pose_source", pose_source},
      {"mount_rotation_deg", resolved_mount_rot},
      {"resolved_iovs", std::move(resolved_iovs)},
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

class MemoryQcCollector final : public muon::pipeline::IDataSink {
 public:
  struct Stats {
    std::uint64_t events{0};
    std::uint64_t clusters{0};
    std::uint64_t tracks{0};
    std::uint64_t tracks_6p{0};
    std::uint64_t tracks_5p{0};
    std::array<std::array<std::uint64_t, 2>, 3> plane_clusters{};
    std::array<std::uint64_t, 15> theta_bins{};  // 0..75 deg in 5 deg bins
    std::map<std::uint32_t, std::uint64_t> strip_hits{};
    FineQuantileHist1D rmse_td{4000U, 0.0, 40.0};
    FineQuantileHist1D theta_td{1800U, 0.0, 90.0};
  };
  explicit MemoryQcCollector(Stats& st) : st_(st) {}
  [[nodiscard]] std::string_view Name() const noexcept override { return "MemoryQcCollector"; }
  [[nodiscard]] bool Open(const muon::edm::BatchSchema& schema, std::string&) override {
    ev_slot_ = schema.FindSlot("events");
    ev_cl_slot_ = schema.FindSlot("event.clusters");
    cl_slot_ = schema.FindSlot("clusters");
    hit_slot_ = schema.FindSlot("hits.strip");
    if (hit_slot_ == muon::edm::kInvalidSlotId) hit_slot_ = schema.FindSlot("strip_hits");
    tr_slot_ = schema.FindSlot("tracks.world");
    if (tr_slot_ == muon::edm::kInvalidSlotId) tr_slot_ = schema.FindSlot("tracks");
    return true;
  }
  [[nodiscard]] bool Consume(const muon::edm::BatchFrame& frame, std::string&) override {
    using namespace muon::edm;
    if (ev_slot_ != kInvalidSlotId && frame.SlotWritten(ev_slot_)) {
      st_.events += frame.ConstColumn<EventHeader>(ev_slot_).size();
    }
    const bool has_strip_hits = (hit_slot_ != kInvalidSlotId && frame.SlotWritten(hit_slot_));
    const SlotId active_cl_slot =
        (ev_cl_slot_ != kInvalidSlotId && frame.SlotWritten(ev_cl_slot_))
            ? ev_cl_slot_
            : ((cl_slot_ != kInvalidSlotId && frame.SlotWritten(cl_slot_)) ? cl_slot_
                                                                           : kInvalidSlotId);
    if (active_cl_slot != kInvalidSlotId) {
      const auto& cls = frame.ConstColumn<Cluster1D>(active_cl_slot);
      st_.clusters += cls.size();
      for (const auto& c : cls.rows()) {
        if (c.layer >= 0 && c.layer < 3 && (c.axis == 'X' || c.axis == 'Y')) {
          ++st_.plane_clusters[static_cast<std::size_t>(c.layer)][c.axis == 'Y' ? 1U : 0U];
          if (!has_strip_hits && c.seed_strip >= 0) {
            ++st_.strip_hits[MakeDetId32(c.layer, c.axis, c.seed_strip)];
          }
        }
      }
    }
    if (has_strip_hits) {
      for (const auto& h : frame.ConstColumn<StripHit>(hit_slot_).rows()) {
        if (h.layer >= 0 && h.strip >= 0) {
          ++st_.strip_hits[MakeDetId32(h.layer, h.axis, h.strip)];
        }
      }
    }
    if (tr_slot_ != kInvalidSlotId && frame.SlotWritten(tr_slot_)) {
      for (const auto& t : frame.ConstColumn<Track>(tr_slot_).rows()) {
        ++st_.tracks;
        if (t.n_layers_x >= 3U && t.n_layers_y >= 3U) {
          ++st_.tracks_6p;
        } else {
          ++st_.tracks_5p;
        }
        st_.rmse_td.update(std::hypot(t.rmse_x_mm, t.rmse_y_mm));
        st_.theta_td.update(t.theta_deg);
        if (t.theta_deg >= 0.0 && t.theta_deg < 75.0) {
          const std::size_t bi = std::min<std::size_t>(14U, static_cast<std::size_t>(t.theta_deg / 5.0));
          ++st_.theta_bins[bi];
        }
      }
    }
    return true;
  }
  [[nodiscard]] bool Close(std::string&) override { return true; }

 private:
  Stats& st_;
  muon::edm::SlotId ev_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId ev_cl_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId cl_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId hit_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId tr_slot_{muon::edm::kInvalidSlotId};
};

int HandleQc(const std::string& run_dir,
             const std::string& config_path,
             const std::string& output_json,
             const std::string& site_config_dir,
             const std::string& detector_model,
             const std::string& conditions_db_dir,
             const std::string& dut_layers_csv,
             const std::string& disabled_layers_csv,
             const std::string& mount_rotation_csv,
             const std::string& hot_mask_spec,
             double hot_strip_occ_limit,
             const std::string& clip_box,
             const std::string& emit_hot_mask_csv,
             const std::string& qc_profile_name,
             bool include_histograms,
             bool list_components,
             std::size_t max_segments,
             bool auto_recalibrate = false,
             const std::vector<std::string>& calib_search_dirs = {},
             std::size_t max_calib_segments = 24U,
             std::size_t min_calib_tracks = 200U,
             bool fail_on_reject = false,
             bool fail_on_warn = false) {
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

  if (auto_recalibrate) {
    std::string err;
    const auto dut_layers = ParseDutLayersCsv(dut_layers_csv);
    bool has_mount_rot = false;
    std::array<double, 3> mount_rot{0.0, 0.0, 0.0};
    if (!ParseMountRotationCsv(mount_rotation_csv, has_mount_rot, mount_rot, err)) {
      std::cerr << "qc error: " << err << "\n";
      return 1;
    }

    std::filesystem::path ephem_db;
    struct EphemGuard {
      std::filesystem::path p;
      ~EphemGuard() {
        if (!p.empty()) {
          std::error_code e;
          std::filesystem::remove_all(p, e);
        }
      }
    } guard{};

    std::string eff_cond_db = conditions_db_dir;
    if (eff_cond_db.empty()) {
      const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
      ephem_db =
          std::filesystem::temp_directory_path() / ("muon_qc_autorecal_db_" + std::to_string(stamp));
      guard.p = ephem_db;
      eff_cond_db = ephem_db.string();
    }

    muon::calib::AutoRecalibrationOptions ropts{};
    ropts.target_run_dir = run_dir;
    ropts.max_target_segments = max_segments;
    ropts.config_path = ResolveDefaultTopologyConfig(config_path);
    ropts.qc_profile_name = qc_profile_name;
    ropts.qc_configs_dir = MUON_DEFAULT_QC_CONFIGS_DIR;
    ropts.site_config_dir = site_config_dir;
    ropts.detector_model = detector_model;
    ropts.conditions_db_dir = eff_cond_db;
    ropts.dut_layers = dut_layers;
    ropts.has_mount_rotation_deg = has_mount_rot;
    ropts.mount_rotation_deg = mount_rot;
    ropts.calib_search_dirs = calib_search_dirs;
    ropts.max_calib_segments = max_calib_segments;
    ropts.min_calib_tracks = min_calib_tracks;
    ropts.include_histograms = include_histograms;
    ropts.source_factory = [](const muon::pipeline::SourceSpec& s, std::string& e) {
      return muon::io::CreateDataSourceFromSpec(s, e);
    };

    const auto ar = muon::calib::RunAutoRecalibration(ropts);
    if (!ar.ok) {
      std::cerr << "qc auto-recalibration error: " << ar.error << "\n";
      return 1;
    }

    nlohmann::json qj =
        nlohmann::json::parse(muon::qc::QcReportToJsonString(ar.final_qc, include_histograms));
    qj["auto_recalibration"] = {
        {"recalibration_needed", ar.recalibration_needed},
        {"recalibration_attempted", ar.recalibration_attempted},
        {"promoted", ar.promoted},
        {"improved", ar.improved},
        {"rolled_back", ar.rolled_back},
        {"initial_usability_status",
         muon::qc::UsabilityStatusName(ar.initial_qc.usability_status)},
        {"final_usability_status", muon::qc::UsabilityStatusName(ar.final_qc.usability_status)},
        {"trigger_checks", ar.trigger_checks},
        {"selected_baseline_source", ar.selected_baseline_source},
        {"pedestal_published", ar.pedestal_published},
        {"selected_alignment_source", ar.selected_alignment_source},
        {"alignment_published", ar.alignment_published},
        {"alignment_tracks_used", ar.alignment_tracks_used},
        {"selected_tuning_source", ar.selected_tuning_source},
        {"tuning_published", ar.tuning_published},
        {"tuning_tracks_used", ar.tuning_tracks_used},
    };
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
    return ar.final_qc.overall_pass ? 0 : 1;
  }

  muon::qc::QcProfile profile{};
  std::string err;
  if (!muon::qc::LoadQcProfile(qc_profile_name, profile, err, MUON_DEFAULT_QC_CONFIGS_DIR)) {
    std::cerr << "qc profile error: " << err << "\n";
    return 1;
  }

  const std::string cfg_path = ResolveDefaultTopologyConfig(config_path);
  const auto files = CollectInputFiles(run_dir, max_segments);
  if (files.empty()) {
    std::cerr << "qc error: no .mcap/.dat files found in '" << run_dir << "'\n";
    return 1;
  }

  PipelineOverrides ov{};
  ov.dut_layers = ParseDutLayersCsv(dut_layers_csv);
  ov.disabled_layers = ParseDutLayersCsv(disabled_layers_csv);
  if (!ParseMountRotationCsv(mount_rotation_csv, ov.has_mount_rot, ov.mount_rot, err)) {
    std::cerr << "qc error: " << err << "\n";
    return 1;
  }
  ov.hot_mask_spec = hot_mask_spec;
  ov.hot_strip_occ_limit = hot_strip_occ_limit;
  ov.clip_box = clip_box;
  auto engine = std::make_shared<muon::qc::QcEngine>();
  bool engine_configured = false;
  nlohmann::json resolved_iovs = nlohmann::json::object();
  for (const auto& f : files) {
    std::unique_ptr<muon::pipeline::CompiledPipeline> pipe;
    if (!CompileSingleFilePipeline(cfg_path, f, site_config_dir, detector_model, conditions_db_dir,
                                   "", pipe, err, /*for_alignment=*/false, ov)) {
      std::cerr << "qc compile error (" << f << "): " << err << "\n";
      return 1;
    }
    if (!engine_configured) {
      resolved_iovs = ResolveIovProvenanceJson(pipe->resolved_conditions(), 0);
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
  }

  std::string manifest_run_id;
  std::error_code ec;
  const std::filesystem::path run_p(run_dir);
  const auto manifest_p = run_p / "run_manifest.json";
  if (std::filesystem::exists(manifest_p, ec)) {
    std::ifstream mfs(manifest_p);
    if (mfs.is_open()) {
      try {
        const auto mj = nlohmann::json::parse(mfs);
        manifest_run_id = mj.value("run_id", "");
      } catch (...) {
      }
    }
  }

  engine->SetRunMetadata(manifest_run_id, run_dir, files.size(), 1U);
  const auto report = engine->BuildReport();
  if (!emit_hot_mask_csv.empty()) {
    const auto p_dir = std::filesystem::path(emit_hot_mask_csv).parent_path();
    if (!p_dir.empty()) {
      std::error_code mk_ec;
      std::filesystem::create_directories(p_dir, mk_ec);
    }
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
  qj["resolved_iovs"] = std::move(resolved_iovs);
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
  if (fail_on_warn && !report.overall_pass) {
    return 2;
  }
  if (fail_on_reject &&
      report.usability_status == muon::qc::UsabilityStatus::kRejectUnusable) {
    return 2;
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  RegisterAllBuiltinStages();

  CLI::App app{"muon-pipe — Standalone Hardware-Free MuonCore Offline Science CLI"};
  app.require_subcommand(1);
  app.fallthrough();
  muon::conditions::ConfigureCliConfigFile(
      app, "--cli-config", "MUON_PIPE_CLI_CONFIG", "Read CLI11 options from TOML/INI file", argc,
      argv);

  // 1. run subcommand
  auto* cmd_run = app.add_subcommand("run", "Execute a declarative TOML pipeline DAG");
  std::string run_config;
  std::string run_input;
  std::string run_input_aux;
  std::string run_output;
  std::string run_output_dir;
  std::string run_until;
  std::string run_from;
  std::string run_keep;
  std::vector<std::string> run_plugins;
  std::string run_metrics_out;
  std::string run_metrics_mode;
  std::string run_site_config;
  std::string run_detector_model;
  std::string run_cond_db;
  std::string run_dut_layers;
  std::string run_disabled_layers;
  std::string run_mount_rot;
  std::string run_hot_mask;
  double run_hot_occ_limit = 0.0;
  std::string run_clip_box;
  std::uint32_t run_workers = 0U;
  std::vector<std::string> run_taps;
  cmd_run->add_option("--config", run_config, "Pipeline TOML recipe")
      ->required()
      ->envname("MUON_PIPE_CONFIG");
  cmd_run->add_option("--input", run_input, "Primary input (.dat, .mcap, .edm)")
      ->envname("MUON_PIPE_INPUT");
  cmd_run->add_option("--input-aux", run_input_aux, "Auxiliary sensor CSV input")
      ->envname("MUON_PIPE_INPUT_AUX");
  cmd_run->add_option("--output,-o", run_output, "Output file (.jsonl, .edm, .mcap)")
      ->envname("MUON_PIPE_OUTPUT");
  cmd_run->add_option("--output-dir", run_output_dir,
                      "Directory for all [[outputs]] declared in the TOML pipeline")
      ->envname("MUON_PIPE_OUTPUT_DIR");
  cmd_run->add_option("--until", run_until, "Truncate DAG execution at stage ID");
  cmd_run->add_option("--from", run_from, "Resume DAG execution from stage ID");
  cmd_run->add_option("--keep", run_keep, "Comma-separated stage outputs to keep in .edm");
  cmd_run->add_option("--plugin", run_plugins, "Dynamic plugin shared library (.so)");
  cmd_run->add_option("--metrics-out", run_metrics_out, "Write per-stage NodeMetrics CSV");
  cmd_run->add_option("--metrics", run_metrics_mode, "Metrics mode (off|basic|physics_hist)")
      ->check(CLI::IsMember({"off", "basic", "physics_hist"}));
  cmd_run->add_option("--site-config", run_site_config, "Override detector config directory")
      ->envname("MUON_PIPE_SITE_CONFIG");
  cmd_run->add_option("--detector", run_detector_model, "Detector preset (shentie|nankeda)")
      ->envname("MUON_PIPE_DETECTOR");
  cmd_run->add_option("--conditions-db", run_cond_db, "Conditions SQLite store directory")
      ->envname("MUON_PIPE_CONDITIONS_DB");
  cmd_run->add_option("--dut-layers", run_dut_layers,
                      "Comma-separated DUT layer indices excluded from reference tracking (e.g. 3)");
  cmd_run->add_option("--disable-layers", run_disabled_layers,
                      "Comma-separated disabled/HV-off layer indices excluded from tracking and QC (e.g. 0)");
  cmd_run->add_option("--mount-rotation", run_mount_rot,
                      "Physical mount Euler rotation 'roll,pitch,yaw' in deg (overrides system.json; station_extrinsics IOV takes precedence)");
  cmd_run->add_option("--hot-mask", run_hot_mask,
                      "Explicit hot-strip mask CSV path or inline spec (layer:X|Y:strip[-strip] or adm:chip:ch)");
  cmd_run->add_option("--hot-strip-occ-limit", run_hot_occ_limit,
                      "Enable dynamic ZeroSuppressor hot-strip quarantine above occupancy limit (0=off, e.g. 0.05)");
  cmd_run->add_option("--clip-box", run_clip_box,
                      "Spatial clipping box in PlanarSpacePointBuilder (readout|fiducial|calib_core)")
      ->check(CLI::IsMember({"readout", "fiducial", "calib_core"}));
  cmd_run->add_option("--workers,-j", run_workers, "TBB worker threads (0=auto)")
      ->envname("MUON_PIPE_WORKERS");
  cmd_run->add_option("--tap", run_taps, "Intermediate tap spec `stage[:rate_hz[:out.jsonl]]`");

  // 2. calibrate / extract subcommand (unified pedestal extraction + optional conditions.db IOV publish)
  auto* cmd_cal = app.add_subcommand(
      "calibrate", "Extract pedestal baselines from .dat/.mcap and optionally publish pedestal IOV");
  cmd_cal->alias("extract");
  muon::cli::ExtractCliOptions cal_opt{};
  cmd_cal->add_option("-i,--input", cal_opt.input_path, "Baseline run dir, .mcap, or .dat")
      ->required()
      ->envname("MUON_CALIB_EXTRACT_INPUT");
  cmd_cal->add_option("-o,--output,--out-csv", cal_opt.out_csv, "Output pedestal CSV path")
      ->required()
      ->envname("MUON_CALIB_EXTRACT_OUT_CSV");
  cmd_cal->add_option("--out-meta", cal_opt.out_meta, "Output pedestal metadata JSON");
  cmd_cal->add_option("--site-config,--channel-map", cal_opt.channel_map_path,
                      "Site geometry/channel map legacy dir or CSV")
      ->envname("MUON_CALIB_CHANNEL_MAP");
  cmd_cal->add_option("--conditions-db", cal_opt.conditions_db_dir, "Conditions SQLite dir")
      ->envname("MUON_CALIB_CONDITIONS_DB");
  cmd_cal->add_option("--contracts-dir", cal_opt.contracts_dir, "Contracts JSON schema dir")
      ->envname("MUON_CALIB_CONTRACTS_DIR");
  cmd_cal->add_option("--regime", cal_opt.regime_str, "Operating regime (QUIET|EXCAVATING)")
      ->envname("MUON_CALIB_REGIME");
  cmd_cal->add_option("--hv", cal_opt.hv_str, "HV state (on_nominal|on_reduced|off|unknown)")
      ->envname("MUON_CALIB_HV");
  cmd_cal->add_option("--device-id", cal_opt.cfg.device_id, "Detector/device ID")
      ->envname("MUON_CALIB_DEVICE_ID");
  cmd_cal->add_option("--campaign-id", cal_opt.cfg.campaign_id, "Campaign ID")
      ->envname("MUON_CALIB_CAMPAIGN_ID");
  cmd_cal->add_option("--run-id", cal_opt.cfg.source_baseline_run_id_override,
                      "Source baseline run ID");
  cmd_cal->add_option("--snapshot-id", cal_opt.cfg.snapshot_id, "Snapshot ID")
      ->envname("MUON_CALIB_SNAPSHOT_ID");
  cmd_cal->add_option("--threads,-j", cal_opt.threads, "Worker thread count [1..64]")
      ->check(CLI::Range(1ULL, 64ULL))
      ->envname("MUON_CALIB_THREADS");
  cmd_cal->add_option("--valid-from-utc-ns", cal_opt.valid_from_utc_ns,
                      "Pedestal IOV start UTC ns (omitted=now/snapshot; explicit 0 honored literally)")
      ->check(CLI::NonNegativeNumber);
  cmd_cal->add_option("--iov-tag", cal_opt.iov_tag, "Pedestal IOV tag");

  // 2b. build-thresholds subcommand
  auto* cmd_build_th = app.add_subcommand(
      "build-thresholds", "Generate DAQ trigger thresholds from pedestals & campaign config");
  muon::cli::BuildThresholdsCliOptions build_th_opt{};
  cmd_build_th->add_option("--pedestal-csv", build_th_opt.pedestal_csv_path, "Input pedestal CSV")
      ->required()
      ->envname("MUON_CALIB_THRESHOLD_PEDESTAL_CSV");
  cmd_build_th->add_option("--pedestal-meta", build_th_opt.pedestal_meta_path,
                           "Input pedestal metadata JSON");
  cmd_build_th->add_option("--campaign-config", build_th_opt.campaign_config_path,
                           "Campaign config TOML/JSON")
      ->required()
      ->envname("MUON_CALIB_THRESHOLD_CAMPAIGN_CONFIG");
  cmd_build_th->add_option("-o,--output,--out-csv", build_th_opt.out_csv,
                           "Output threshold config CSV")
      ->required()
      ->envname("MUON_CALIB_THRESHOLD_OUT_CSV");
  cmd_build_th->add_option("--out-meta", build_th_opt.out_meta, "Output threshold metadata JSON");
  cmd_build_th->add_option("--daq-th-csv", build_th_opt.daq_th_csv,
                           "Output DAQ wire threshold CSV");
  cmd_build_th->add_option("--site-config,--channel-map", build_th_opt.channel_map_path,
                           "Channel map legacy dir or CSV")
      ->envname("MUON_CALIB_CHANNEL_MAP");
  cmd_build_th->add_option("--conditions-db", build_th_opt.conditions_db_dir,
                           "Conditions SQLite dir")
      ->envname("MUON_CALIB_CONDITIONS_DB");
  cmd_build_th->add_option("--contracts-dir", build_th_opt.contracts_dir,
                           "Contracts JSON schema dir")
      ->envname("MUON_CALIB_CONTRACTS_DIR");
  cmd_build_th->add_option("--hot-mask", build_th_opt.hot_mask_arg,
                           "Comma-separated adm:chip:ch hot strip mask");
  cmd_build_th->add_option("--device-id", build_th_opt.opts.device_id, "Detector/device ID")
      ->envname("MUON_CALIB_DEVICE_ID");
  cmd_build_th->add_option("--snapshot-id", build_th_opt.opts.snapshot_id, "Snapshot ID")
      ->envname("MUON_CALIB_SNAPSHOT_ID");
  cmd_build_th->add_option("--field-relative-mode", build_th_opt.field_relative_mode_str,
                           "Threshold mode (legacy_two_sided|negative_going_exact)");

  // 2c. publish-pose subcommand
  auto* cmd_pose = app.add_subcommand(
      "publish-pose",
      "Publish station_extrinsics 6-DOF pose IOV (roll,pitch,yaw deg + origin m) to conditions.db");
  muon::cli::PublishPoseCliOptions pose_opt{};
  cmd_pose->add_option("--conditions-db", pose_opt.conditions_db_dir, "Conditions SQLite dir")
      ->required();
  cmd_pose->add_option("--mount-rotation", pose_opt.mount_rotation_csv,
                       "Physical mount Euler rotation 'roll,pitch,yaw' in deg")
      ->required();
  cmd_pose->add_option("--origin-m", pose_opt.origin_m_csv,
                       "Station origin 'x,y,z' in meters (default 0,0,0)");
  cmd_pose->add_option("--tag,--iov-tag", pose_opt.iov_tag, "IOV tag (default 'default')");
  cmd_pose->add_option("--source", pose_opt.source,
                       "Pose provenance source (imu_survey|manual_survey|reconciled)");
  cmd_pose->add_option("--valid-from-utc-ns", pose_opt.valid_from_utc_ns,
                       "IOV valid_from UTC ns (omitted=now; explicit 0 honored literally)")
      ->check(CLI::NonNegativeNumber);
  cmd_pose->add_option("--valid-to-utc-ns", pose_opt.valid_to_utc_ns,
                       "Optional IOV valid_to UTC ns (0=open-ended)")
      ->check(CLI::NonNegativeNumber);

  // 2d. inspect-calib subcommand
  auto* cmd_inspect_calib = app.add_subcommand(
      "inspect-calib", "Inspect and validate calibration CSV or metadata JSON artifact");
  muon::cli::InspectCalibCliOptions inspect_calib_opt{};
  cmd_inspect_calib->add_option("-i,--input", inspect_calib_opt.input_path,
                                "Input calibration CSV or meta JSON path")
      ->required();
  cmd_inspect_calib->add_option("--contracts-dir", inspect_calib_opt.contracts_dir,
                                "Contracts JSON schema dir");

  // 3. list-stages subcommand
  auto* cmd_list = app.add_subcommand("list-stages", "List registered built-in and plugin stages");
  std::vector<std::string> list_plugins;
  cmd_list->add_option("--plugin", list_plugins, "Load plugin .so before listing");

  // 4. inspect subcommand
  auto* cmd_insp = app.add_subcommand("inspect", "Inspect .dat, .mcap, or .edm file");
  std::string inspect_file_pos;
  std::string inspect_file_opt;
  cmd_insp->add_option("file", inspect_file_pos, "Input file to inspect");
  cmd_insp->add_option("-i,--input", inspect_file_opt, "Input file to inspect");

  // 5. convert subcommand
  auto* cmd_conv = app.add_subcommand("convert", "Convert raw .dat capture to Zstd MCAP");
  std::string conv_in;
  std::string conv_out;
  std::string conv_run_id;
  std::size_t conv_batch = 32U;
  cmd_conv->add_option("--input", conv_in, "Input raw .dat file")->required();
  cmd_conv->add_option("--output,-o", conv_out, "Output .mcap file")->required();
  cmd_conv->add_option("--run-id", conv_run_id, "Run provenance ID");
  cmd_conv->add_option("--frames-per-msg", conv_batch, "FX3 frames per MCAP message");

  // 6. align subcommand (Eigen3 N-layer internal alignment + Shadow-Canary Gate)
  auto* cmd_align = app.add_subcommand(
      "align", "Solve N-layer internal detector alignment with Eigen3 & Shadow-Canary Gate");
  std::string align_input;
  std::string align_config;
  std::string align_output;
  std::string align_report_json;
  std::string align_site;
  std::string align_detector;
  std::string align_cond_db;
  std::string align_contracts_dir;
  std::string align_dut_layers;
  std::string align_disabled_layers;
  std::string align_mount_rot;
  std::string align_hot_mask;
  double align_hot_occ_limit = 0.0;
  std::string align_clip_box;
  std::string align_trigger_reason = "manual_calibration";
  std::int64_t align_valid_from = -1;
  bool align_publish = false;
  bool align_force_publish = false;
  std::size_t align_iters = 10U;
  std::size_t align_max_segs = 4U;
  std::size_t align_target_tracks = 0U;
  cmd_align->add_option("-i,--input", align_input, "Input .mcap/.dat file or run dir")->required();
  cmd_align->add_option("-c,--config", align_config, "Pipeline TOML recipe (default T1_standard_muon.toml)");
  cmd_align->add_option("-o,--output", align_output, "Output alignment JSON path");
  cmd_align->add_option("--report-json", align_report_json, "Optional alignment report JSON path");
  cmd_align->add_option("--site-config", align_site, "Override detector config directory");
  cmd_align->add_option("--detector", align_detector, "Detector preset (shentie|nankeda)");
  cmd_align->add_option("--conditions-db", align_cond_db, "Conditions store directory for IOV publication");
  cmd_align->add_option("--contracts-dir", align_contracts_dir, "Contracts JSON schema directory");
  cmd_align->add_option("--valid-from-utc-ns", align_valid_from,
                        "IOV valid_from UTC ns (omitted=now; explicit 0 honored literally)")
      ->check(CLI::NonNegativeNumber);
  cmd_align->add_option("--dut-layers", align_dut_layers,
                        "Comma-separated DUT layer indices (pins all tracker layers to solve DUT pose)");
  cmd_align->add_option("--disable-layers", align_disabled_layers,
                        "Comma-separated disabled/HV-off layer indices excluded from alignment");
  cmd_align->add_option("--mount-rotation", align_mount_rot,
                        "Physical mount Euler rotation 'roll,pitch,yaw' in deg");
  cmd_align->add_option("--hot-mask", align_hot_mask,
                        "Explicit hot-strip mask CSV path or inline spec");
  cmd_align->add_option("--hot-strip-occ-limit", align_hot_occ_limit,
                        "Dynamic hot-strip quarantine occupancy limit (0=off)");
  cmd_align->add_option("--clip-box", align_clip_box,
                        "Spatial clipping box (readout|fiducial|calib_core)")
      ->check(CLI::IsMember({"readout", "fiducial", "calib_core"}));
  cmd_align->add_flag("--publish-conditions", align_publish,
                      "Publish Shadow-Canary-qualified detector_alignment IOV to --conditions-db");
  cmd_align->add_flag("--force-publish", align_force_publish,
                      "Allow publishing alignment IOV even if Shadow-Canary Gate warns");
  cmd_align->add_option("--trigger-reason", align_trigger_reason,
                        "Trigger reason (initial_commission|pose_shift_settled|post_shock_settled|periodic_qc_drift|manual_calibration)");
  cmd_align->add_option("--max-iterations", align_iters, "Max alignment Gauss-Newton iterations");
  cmd_align->add_option("--max-segments", align_max_segs, "Max segments when input is directory (0=all, default 4)");
  cmd_align->add_option("--target-tracks", align_target_tracks,
                        "Optional early-stop track cap across input files (0=no cap)");

  // 7. export subcommand (Apache Arrow IPC / CSV columnar track export)
  auto* cmd_export = app.add_subcommand("export", "Export reconstructed tracks to Arrow IPC (.arrow) or CSV");
  std::string export_input;
  std::string export_config;
  std::string export_output;
  std::string export_fmt = "auto";
  std::string export_site;
  std::string export_detector;
  std::string export_cond_db;
  std::string export_working_point = "all";
  std::string export_dut_layers;
  std::string export_disabled_layers;
  std::string export_mount_rot;
  std::string export_hot_mask;
  double export_hot_occ_limit = 0.0;
  std::string export_clip_box;
  std::string export_time_manifest;
  double export_tz_offset_hours = 0.0;
  cmd_export->add_option("-i,--input", export_input, "Input .mcap/.dat/.edm or dir")->required();
  cmd_export->add_option("-c,--config", export_config, "Pipeline TOML recipe (default T1_standard_muon.toml)");
  cmd_export->add_option("-o,--output", export_output, "Output .arrow or .csv path")->required();
  cmd_export->add_option("--format", export_fmt, "Output format (auto|arrow|csv)");
  cmd_export->add_option("--site-config", export_site, "Override detector config directory");
  cmd_export->add_option("--detector", export_detector, "Detector preset (shentie|nankeda)");
  cmd_export->add_option("--conditions-db", export_cond_db, "Conditions store directory");
  cmd_export->add_option("--working-point", export_working_point,
                         "Working-point filter (all|tight|mva|mva_guarded)")
      ->check(CLI::IsMember({"all", "tight", "mva", "mva_guarded"}));
  cmd_export->add_option("--dut-layers", export_dut_layers,
                         "Comma-separated DUT layer indices excluded from tracker fit");
  cmd_export->add_option("--disable-layers", export_disabled_layers,
                         "Comma-separated disabled/HV-off layer indices (enables degraded N-1 tracking)");
  cmd_export->add_option("--mount-rotation", export_mount_rot,
                         "Physical mount Euler rotation 'roll,pitch,yaw' in deg");
  cmd_export->add_option("--hot-mask", export_hot_mask,
                         "Explicit hot-strip mask CSV path or inline spec");
  cmd_export->add_option("--hot-strip-occ-limit", export_hot_occ_limit,
                         "Dynamic hot-strip quarantine occupancy limit (0=off)");
  cmd_export->add_option("--clip-box", export_clip_box,
                         "Spatial clipping box (readout|fiducial|calib_core)")
      ->check(CLI::IsMember({"readout", "fiducial", "calib_core"}));
  cmd_export->add_option("--time-manifest", export_time_manifest,
                         "Optional CSV mapping source_file -> start_utc_ns/ISO-8601 UTC for legacy .dat archives");
  cmd_export->add_option("--tz-offset-hours", export_tz_offset_hours,
                         "Timezone offset in hours for path YYYYMMDD_HHMM fallback (e.g. 8 for UTC+8)");

  // 8. qc subcommand (Modular Muon::Qc automated soak / run QA scorecard)
  auto* cmd_qc = app.add_subcommand("qc", "Generate modular Muon::Qc QA scorecard over a run dir or MCAP file");
  std::string qc_run_dir;
  std::string qc_config;
  std::string qc_output;
  std::string qc_site;
  std::string qc_detector;
  std::string qc_cond_db;
  std::string qc_dut_layers;
  std::string qc_disabled_layers;
  std::string qc_mount_rot;
  std::string qc_hot_mask;
  double qc_hot_occ_limit = 0.0;
  std::string qc_clip_box;
  std::string qc_emit_hot_mask;
  std::string qc_profile = "open_sky_bench";
  bool qc_include_hist = false;
  bool qc_list_components = false;
  bool qc_fail_on_reject = false;
  bool qc_fail_on_warn = false;
  bool qc_auto_recalibrate = false;
  std::vector<std::string> qc_calib_search_dirs;
  std::size_t qc_max_segs = 0U;
  std::size_t qc_max_calib_segs = 24U;
  std::size_t qc_min_calib_tracks = 200U;
  cmd_qc->add_option("-r,--run-dir", qc_run_dir, "Run directory or MCAP/.dat file");
  cmd_qc->add_option("-c,--config", qc_config, "Pipeline TOML recipe (default T1_standard_muon.toml)");
  cmd_qc->add_option("-o,--output", qc_output, "Optional QC JSON report output path");
  cmd_qc->add_option("--site-config", qc_site, "Override detector config directory");
  cmd_qc->add_option("--detector", qc_detector, "Detector preset (shentie|nankeda)");
  cmd_qc->add_option("--conditions-db", qc_cond_db, "Conditions store directory");
  cmd_qc->add_option("--dut-layers", qc_dut_layers,
                     "Comma-separated DUT layer indices for DutCalibrationQc (e.g. 3)");
  cmd_qc->add_option("--disable-layers", qc_disabled_layers,
                     "Comma-separated disabled/HV-off layer indices excluded from tracking and QC");
  cmd_qc->add_option("--mount-rotation", qc_mount_rot,
                     "Physical mount Euler rotation 'roll,pitch,yaw' in deg (overrides system.json; station_extrinsics IOV takes precedence)");
  cmd_qc->add_option("--hot-mask", qc_hot_mask,
                     "Explicit hot-strip mask CSV path or inline spec");
  cmd_qc->add_option("--hot-strip-occ-limit", qc_hot_occ_limit,
                     "Dynamic hot-strip quarantine occupancy limit (0=off)");
  cmd_qc->add_option("--clip-box", qc_clip_box,
                     "Spatial clipping box (readout|fiducial|calib_core)")
      ->check(CLI::IsMember({"readout", "fiducial", "calib_core"}));
  cmd_qc->add_option("--emit-hot-mask", qc_emit_hot_mask,
                     "Write detected hot strips above profile threshold to CSV for --hot-mask reuse");
  cmd_qc->add_option("--profile", qc_profile,
                     "QC profile preset or TOML path (field_target|open_sky_bench|tunnel_quiet|tunnel_excavating|canary_fast|mixed_testbench|dut_calibration_bench)");
  cmd_qc->add_flag("--include-histograms", qc_include_hist,
                   "Include exported 1D/2D Boost.Histogram arrays in JSON output");
  cmd_qc->add_flag("--list-qc-components", qc_list_components,
                   "List registered Muon::Qc components and exit");
  cmd_qc->add_flag("--fail-on-reject", qc_fail_on_reject,
                   "Exit with code 2 when QC verdict is REJECT_UNUSABLE / FAIL (default: exit 0 on clean report)");
  cmd_qc->add_flag("--fail-on-warn", qc_fail_on_warn,
                   "Exit with code 2 whenever overall_pass is false (WARN/DEGRADED/INCONCLUSIVE/REJECT)");
  cmd_qc->add_option("--max-segments", qc_max_segs, "Max segments to sample (0=all)");
  cmd_qc->add_flag("--auto-recalibrate", qc_auto_recalibrate,
                   "Automatically search companion archive baseline/cosmic datasets and recalibrate when RECALIBRATION_NEEDED");
  cmd_qc->add_option("--calib-search-dir", qc_calib_search_dirs,
                     "Archive directory to search for companion baseline/cosmic calibration runs (repeatable)");
  cmd_qc->add_option("--max-calib-segments", qc_max_calib_segs,
                     "Max segments to sample from discovered cosmic calibration dataset (default 24)");
  cmd_qc->add_option("--min-calib-tracks", qc_min_calib_tracks,
                     "Minimum Shadow-Canary tracks required to accept a cosmic calibration candidate (default 200)");

  // 10. recalibrate subcommand (Closed-loop RECALIBRATION_NEEDED archive discovery & recovery)
  auto* cmd_recal = app.add_subcommand(
      "recalibrate",
      "Closed-loop RECALIBRATION_NEEDED diagnosis, archive calibration discovery, and Canary-gated IOV recovery");
  std::string rec_run_dir;
  std::string rec_config;
  std::string rec_output;
  std::string rec_site;
  std::string rec_detector;
  std::string rec_cond_db;
  std::string rec_dut_layers;
  std::string rec_mount_rot;
  std::string rec_profile = "open_sky_bench";
  std::vector<std::string> rec_calib_search_dirs;
  std::size_t rec_max_segs = 0U;
  std::size_t rec_max_calib_segs = 24U;
  std::size_t rec_min_calib_tracks = 200U;
  bool rec_include_hist = false;
  cmd_recal->add_option("-r,--run-dir,-i,--input", rec_run_dir, "Target run directory or capture file")
      ->required();
  cmd_recal->add_option("-c,--config", rec_config, "Pipeline TOML recipe (default T1_standard_muon.toml)");
  cmd_recal->add_option("-o,--output", rec_output, "Output AutoRecalibrationReport JSON path");
  cmd_recal->add_option("--site-config", rec_site, "Override detector config directory");
  cmd_recal->add_option("--detector", rec_detector, "Detector preset (shentie|nankeda)");
  cmd_recal->add_option("--conditions-db", rec_cond_db, "Conditions store directory")->required();
  cmd_recal->add_option("--dut-layers", rec_dut_layers, "Comma-separated DUT layer indices");
  cmd_recal->add_option("--mount-rotation", rec_mount_rot, "Mount Euler rotation 'roll,pitch,yaw' in deg");
  cmd_recal->add_option("--profile", rec_profile, "QC profile preset or TOML path");
  cmd_recal->add_option("--calib-search-dir", rec_calib_search_dirs,
                        "Archive directory to search for companion baseline/cosmic calibration runs (repeatable)");
  cmd_recal->add_option("--max-segments", rec_max_segs, "Max target segments to evaluate (0=all)");
  cmd_recal->add_option("--max-calib-segments", rec_max_calib_segs,
                        "Max segments to sample from discovered cosmic calibration dataset (default 24)");
  cmd_recal->add_option("--min-calib-tracks", rec_min_calib_tracks,
                        "Minimum Shadow-Canary tracks required (default 200)");
  cmd_recal->add_flag("--include-histograms", rec_include_hist,
                      "Include exported 1D/2D Boost.Histogram arrays in final_qc JSON");

  // 9. tune subcommand (Offline/testbench 5-stage parameter tuning T1..T5)
  auto* cmd_tune = app.add_subcommand(
      "tune", "Offline/testbench 5-stage parameter tuning (T1..T5) -> layer_tuning_profile IOV");
  std::string tune_input;
  std::string tune_neg_input;
  std::string tune_output;
  std::string tune_dut_layers;
  std::string tune_disabled_layers;
  std::string tune_mount_rot;
  std::size_t tune_max_segs = 0U;
  muon::calib::LayerTuningOptions tune_opts{};
  cmd_tune->add_option("-i,--input", tune_input, "Cosmic commissioning file or dir")->required();
  cmd_tune->add_option("--negative-control-input", tune_neg_input,
                       "Optional HV-off / baseline negative-control file or dir");
  cmd_tune->add_option("-c,--config", tune_opts.config_path, "Pipeline TOML recipe");
  cmd_tune->add_option("-o,--output", tune_output, "Output layer_tuning_profile JSON path");
  cmd_tune->add_option("--site-config", tune_opts.site_config_dir, "Site config directory");
  cmd_tune->add_option("--detector", tune_opts.detector_model, "Detector preset");
  cmd_tune->add_option("--conditions-db", tune_opts.conditions_db_dir, "Conditions store directory");
  cmd_tune->add_option("--contracts-dir", tune_opts.contracts_dir, "Contracts JSON schema directory");
  cmd_tune->add_option("--valid-from-utc-ns", tune_opts.valid_from_utc_ns,
                       "IOV valid_from UTC ns (omitted=now; explicit 0 honored literally)")
      ->check(CLI::NonNegativeNumber);
  cmd_tune->add_option("--dut-layers", tune_dut_layers,
                       "Comma-separated DUT layer indices (protects DUT from T1 aperture trimming)");
  cmd_tune->add_option("--disable-layers", tune_disabled_layers,
                       "Comma-separated disabled/HV-off layer indices excluded from tuning");
  cmd_tune->add_option("--mount-rotation", tune_mount_rot,
                       "Physical mount Euler rotation 'roll,pitch,yaw' in deg");
  cmd_tune->add_option("--hot-mask", tune_opts.hot_mask_spec,
                       "Explicit hot-strip mask CSV path or inline spec");
  cmd_tune->add_option("--hot-strip-occ-limit", tune_opts.hot_strip_occupancy_limit,
                       "Dynamic hot-strip quarantine occupancy limit (0=off)");
  cmd_tune->add_option("--clip-box", tune_opts.clip_box,
                       "Spatial clipping box (readout|fiducial|calib_core)")
      ->check(CLI::IsMember({"readout", "fiducial", "calib_core"}));
  cmd_tune->add_option("--max-top-strip-occ", tune_opts.max_top_strip_occupancy,
                       "T5 gate max top-strip occupancy (default 0.15; <=0 disables)");
  cmd_tune->add_option("--min-tag-probe-eff", tune_opts.min_tag_probe_eff,
                       "T5 gate min tracker-layer Tag-and-Probe efficiency (default 0.50; <=0 disables)");
  cmd_tune->add_option("--max-vertical-spike-frac", tune_opts.max_vertical_spike_fraction,
                       "T5 gate max vertical-spike fraction theta<2deg (default 0.15; <=0 disables)");
  cmd_tune->add_option("--profile-id", tune_opts.profile_id, "Profile identifier");
  cmd_tune->add_option("--scorer-mode", tune_opts.scorer_mode,
                       "Recommended scorer/policy (analytic_baseline|gbdt_phys|gbdt_phys_guarded|dual_working_points|mlp_phys|svd_qda)");
  cmd_tune->add_option("--max-segments", tune_max_segs, "Max segments (0=all)");
  cmd_tune->add_flag("--publish-conditions", tune_opts.publish_conditions,
                     "Publish qualified layer_tuning_profile IOV to --conditions-db");
  cmd_tune->add_flag("--force-publish", tune_opts.force_publish,
                     "Publish even if qualification fails");

  CLI11_PARSE(app, argc, argv);

  if (*cmd_run) {
    return HandleRun(run_config, run_input, run_input_aux, run_output, run_output_dir, run_until,
                     run_from, run_keep, run_plugins, run_metrics_out, run_metrics_mode,
                     run_site_config, run_detector_model, run_cond_db, run_dut_layers,
                     run_disabled_layers, run_mount_rot, run_hot_mask, run_hot_occ_limit,
                     run_clip_box, run_workers, run_taps);
  }
  if (*cmd_cal) {
    return muon::cli::RunCalibExtract(cal_opt);
  }
  if (*cmd_build_th) {
    return muon::cli::RunCalibBuildThresholds(build_th_opt);
  }
  if (*cmd_pose) {
    return muon::cli::RunCalibPublishPose(pose_opt);
  }
  if (*cmd_inspect_calib) {
    return muon::cli::RunCalibInspect(inspect_calib_opt);
  }
  if (*cmd_list) {
    return HandleListStages(list_plugins);
  }
  if (*cmd_insp) {
    const std::string resolved = !inspect_file_opt.empty() ? inspect_file_opt : inspect_file_pos;
    if (resolved.empty()) {
      std::cerr << "inspect error: input file path required (positional <file> or --input)\n";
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
    return HandleAlign(align_input, align_config, align_output, align_report_json, align_site,
                       align_detector, align_cond_db, align_contracts_dir, align_dut_layers,
                       align_disabled_layers, align_mount_rot, align_hot_mask, align_hot_occ_limit,
                       align_clip_box, align_publish, align_force_publish, align_trigger_reason,
                       align_valid_from, align_iters, align_max_segs, align_target_tracks);
  }
  if (*cmd_export) {
    return HandleExport(export_input, export_config, export_output, export_fmt, export_site,
                        export_detector, export_cond_db, export_working_point, export_dut_layers,
                        export_disabled_layers, export_mount_rot, export_hot_mask,
                        export_hot_occ_limit, export_clip_box, export_time_manifest,
                        export_tz_offset_hours);
  }
  if (*cmd_qc) {
    return HandleQc(qc_run_dir, qc_config, qc_output, qc_site, qc_detector, qc_cond_db,
                    qc_dut_layers, qc_disabled_layers, qc_mount_rot, qc_hot_mask,
                    qc_hot_occ_limit, qc_clip_box, qc_emit_hot_mask, qc_profile, qc_include_hist,
                    qc_list_components, qc_max_segs, qc_auto_recalibrate, qc_calib_search_dirs,
                    qc_max_calib_segs, qc_min_calib_tracks, qc_fail_on_reject, qc_fail_on_warn);
  }
  if (*cmd_recal) {
    muon::qc::RegisterBuiltinQcComponents();
    std::string m_err;
    bool has_mount_rot = false;
    std::array<double, 3> mount_rot{0.0, 0.0, 0.0};
    if (!ParseMountRotationCsv(rec_mount_rot, has_mount_rot, mount_rot, m_err)) {
      std::cerr << "recalibrate error: " << m_err << "\n";
      return 1;
    }
    muon::calib::AutoRecalibrationOptions ropts{};
    ropts.target_run_dir = rec_run_dir;
    ropts.max_target_segments = rec_max_segs;
    ropts.config_path = ResolveDefaultTopologyConfig(rec_config);
    ropts.qc_profile_name = rec_profile;
    ropts.qc_configs_dir = MUON_DEFAULT_QC_CONFIGS_DIR;
    ropts.site_config_dir = rec_site;
    ropts.detector_model = rec_detector;
    ropts.conditions_db_dir = rec_cond_db;
    ropts.dut_layers = ParseDutLayersCsv(rec_dut_layers);
    ropts.has_mount_rotation_deg = has_mount_rot;
    ropts.mount_rotation_deg = mount_rot;
    ropts.calib_search_dirs = rec_calib_search_dirs;
    ropts.max_calib_segments = rec_max_calib_segs;
    ropts.min_calib_tracks = rec_min_calib_tracks;
    ropts.include_histograms = rec_include_hist;
    ropts.source_factory = [](const muon::pipeline::SourceSpec& s, std::string& e) {
      return muon::io::CreateDataSourceFromSpec(s, e);
    };
    const auto rep = muon::calib::RunAutoRecalibration(ropts);
    if (!rep.ok) {
      std::cerr << "recalibrate error: " << rep.error << "\n";
      return 1;
    }
    const std::string dumped =
        muon::calib::AutoRecalibrationReportToJsonString(rep, rec_include_hist);
    if (!rec_output.empty()) {
      std::ofstream ofs(rec_output, std::ios::out | std::ios::trunc);
      if (ofs.is_open()) ofs << dumped;
    }
    std::cout << dumped;
    return rep.final_qc.overall_pass ? 0 : 1;
  }
  if (*cmd_tune) {
    tune_opts.config_path = ResolveDefaultTopologyConfig(tune_opts.config_path);
    tune_opts.input_files = CollectInputFiles(tune_input, tune_max_segs);
    tune_opts.dut_layers = ParseDutLayersCsv(tune_dut_layers);
    tune_opts.disabled_layers = ParseDutLayersCsv(tune_disabled_layers);
    std::string m_err;
    if (!ParseMountRotationCsv(tune_mount_rot, tune_opts.has_mount_rotation_deg,
                               tune_opts.mount_rotation_deg, m_err)) {
      std::cerr << "tune error: " << m_err << "\n";
      return 1;
    }
    if (!tune_neg_input.empty()) {
      tune_opts.negative_control_files = CollectInputFiles(tune_neg_input, tune_max_segs);
    }
    tune_opts.source_factory = [](const muon::pipeline::SourceSpec& s, std::string& e) {
      return muon::io::CreateDataSourceFromSpec(s, e);
    };
    const auto rep = muon::calib::RunOfflineLayerParameterTuning(tune_opts);
    if (!rep.ok) {
      std::cerr << "tune error: " << rep.error << "\n";
      return 1;
    }
    if (!tune_output.empty()) {
      std::ofstream ofs(tune_output, std::ios::out | std::ios::trunc);
      if (ofs.is_open()) ofs << rep.payload_json;
    }
    std::cout << rep.payload_json << "\n";
    return rep.qualified ? 0 : 1;
  }
  return 0;
}
