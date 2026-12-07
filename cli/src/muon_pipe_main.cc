#include <CLI/CLI.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "muon/calibration/baseline_extractor.hh"
#include "muon/calibration/calibration_stages.hh"
#include "muon/conditions/channel_map.hh"
#include "muon/conditions/cli_config_env.hh"
#include "muon/conditions/detector_geometry.hh"
#include "muon/edm/column_schema.hh"
#include "muon/io/data_sinks.hh"
#include "muon/io/data_sources.hh"
#include "muon/io/edm_io.hh"
#include "muon/io/mcap_io.hh"
#include "muon/monitoring/monitoring_stages.hh"
#include "muon/pipeline/pipeline_compiler.hh"
#include "muon/pipeline/stage_registry.hh"
#include "muon/preprocess/preprocess_stages.hh"
#include "muon/preprocess/raw_chunk_source.hh"
#include "muon/recon/recon_stages.hh"

namespace {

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
  if (!site_config_dir.empty() || !detector_model.empty()) {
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
    st_arr.push_back({
        {"stage_id", ms.stage_id},
        {"stage_type", ms.stage_type},
        {"frames_in", ms.frames_in},
        {"frames_out", ms.frames_out},
        {"rows_in", ms.rows_in},
        {"rows_out", ms.rows_out},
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

int HandleCalibrate(const std::string& input_path,
                    const std::string& output_csv,
                    const std::string& site_config_dir) {
  std::string err;
  muon::conditions::ChannelMap cmap;
  const muon::conditions::ChannelMap* cmap_ptr = nullptr;
  if (!site_config_dir.empty()) {
    muon::conditions::DetectorGeometry geom;
    if (!muon::conditions::DetectorGeometry::LoadFromLegacySiteDir(site_config_dir, geom, err) ||
        !geom.LoadChannelMapFromLegacySiteDir(site_config_dir, cmap, err)) {
      std::cerr << "error loading site config: " << err << "\n";
      return 1;
    }
    cmap_ptr = &cmap;
  }

  std::unique_ptr<muon::preprocess::IRawChunkSource> src;
  const std::string ext = std::filesystem::path(input_path).extension().string();
  if (ext == ".mcap") {
    src = std::make_unique<muon::io::McapChunkSource>(input_path);
  } else {
    src = std::make_unique<muon::preprocess::RawDatChunkSource>(input_path);
  }

  muon::calibration::BaselineExtractorConfig cfg;
  cfg.require_baseline_trigger_mode = false;
  cfg.num_threads = 2;
  const muon::calibration::BaselineExtractor extractor(cfg);
  const auto res = extractor.Extract(*src, cmap_ptr);
  if (!res.ok) {
    std::cerr << "calibrate error: " << res.error << "\n";
    return 1;
  }

  std::string meta_json;
  std::string payload;
  if (!muon::calibration::SerializePedestalCalibration(res.snapshot, false, meta_json, payload,
                                                       err)) {
    std::cerr << "serialize error: " << err << "\n";
    return 1;
  }
  std::ofstream ofs(output_csv, std::ios::binary | std::ios::trunc);
  if (!ofs.is_open()) {
    std::cerr << "error writing '" << output_csv << "'\n";
    return 1;
  }
  ofs.write(payload.data(), static_cast<std::streamsize>(payload.size()));
  std::cout << meta_json << '\n';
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
  cmd_run->add_option("--workers,-j", run_workers, "TBB worker threads (0=auto)")
      ->envname("MUON_PIPE_WORKERS");
  cmd_run->add_option("--tap", run_taps, "Intermediate tap spec `stage[:rate_hz[:out.jsonl]]`");

  // 2. calibrate subcommand
  auto* cmd_cal = app.add_subcommand("calibrate", "Extract pedestal calibration CSV from .dat/.mcap");
  std::string cal_input;
  std::string cal_output;
  std::string cal_site_dir;
  cmd_cal->add_option("--input", cal_input, "Input baseline/cosmic .dat or .mcap")->required();
  cmd_cal->add_option("--output,-o", cal_output, "Output pedestal CSV path")->required();
  cmd_cal->add_option("--site-config", cal_site_dir, "Site geometry/channel map directory");

  // 3. list-stages subcommand
  auto* cmd_list = app.add_subcommand("list-stages", "List registered built-in and plugin stages");
  std::vector<std::string> list_plugins;
  cmd_list->add_option("--plugin", list_plugins, "Load plugin .so before listing");

  // 4. inspect subcommand
  auto* cmd_insp = app.add_subcommand("inspect", "Inspect .dat, .mcap, or .edm file");
  std::string inspect_file;
  cmd_insp->add_option("file", inspect_file, "Input file to inspect")->required();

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

  CLI11_PARSE(app, argc, argv);

  if (*cmd_run) {
    return HandleRun(run_config, run_input, run_input_aux, run_output, run_output_dir, run_until,
                     run_from, run_keep, run_plugins, run_metrics_out, run_metrics_mode,
                     run_site_config, run_detector_model, run_workers, run_taps);
  }
  if (*cmd_cal) {
    return HandleCalibrate(cal_input, cal_output, cal_site_dir);
  }
  if (*cmd_list) {
    return HandleListStages(list_plugins);
  }
  if (*cmd_insp) {
    return HandleInspect(inspect_file);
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
  return 0;
}
