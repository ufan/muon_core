#include <CLI/CLI.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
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
#include <vector>

#include <nanoarrow/nanoarrow.hpp>
#include <nanoarrow/nanoarrow_ipc.hpp>
#include <tdigest.hpp>

#include "muon/calibration/baseline_extractor.hh"
#include "muon/calibration/calibration_stages.hh"
#include "muon/conditions/channel_map.hh"
#include "muon/conditions/cli_config_env.hh"
#include "muon/conditions/conditions_store.hh"
#include "muon/conditions/detector_geometry.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/column_schema.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/io/data_sinks.hh"
#include "muon/io/data_sources.hh"
#include "muon/io/edm_io.hh"
#include "muon/io/mcap_io.hh"
#include "muon/monitoring/monitoring_stages.hh"
#include "muon/pipeline/pipeline_compiler.hh"
#include "muon/pipeline/stage_registry.hh"
#include "muon/preprocess/preprocess_stages.hh"
#include "muon/preprocess/raw_chunk_source.hh"
#include "muon/recon/cosmic_track_aligner.hh"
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
    nlohmann::json cg_obj = nlohmann::json::object();
    for (const auto& cg : ms.custom_gauges) {
      cg_obj[cg.name] = cg.value;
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
                               const std::string& until_stage,
                               std::unique_ptr<muon::pipeline::CompiledPipeline>& pipe_out,
                               std::string& err_out) {
  muon::pipeline::PipelineConfig cfg;
  if (!muon::pipeline::LoadPipelineConfigFromToml(config_path, cfg, err_out)) {
    return false;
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

class MemoryAlignCollector final : public muon::pipeline::IDataSink {
 public:
  explicit MemoryAlignCollector(std::vector<muon::recon::AlignmentHitTriplet>& out) : out_(out) {}
  [[nodiscard]] std::string_view Name() const noexcept override { return "MemoryAlignCollector"; }
  [[nodiscard]] bool Open(const muon::edm::BatchSchema& schema, std::string& err) override {
    sp_slot_ = schema.FindSlot("spacepoints");
    tr_slot_ = schema.FindSlot("tracks");
    if (sp_slot_ == muon::edm::kInvalidSlotId) {
      err = "spacepoints column not present for alignment";
      return false;
    }
    return true;
  }
  [[nodiscard]] bool Consume(const muon::edm::BatchFrame& frame, std::string&) override {
    using namespace muon::edm;
    if (!frame.SlotWritten(sp_slot_)) return true;
    const auto& sp_tbl = frame.ConstColumn<SpacePoint>(sp_slot_);
    const FlatTable<Track>* tracks =
        (tr_slot_ != kInvalidSlotId && frame.SlotWritten(tr_slot_))
            ? &frame.ConstColumn<Track>(tr_slot_)
            : nullptr;

    // Index tracks by event_key for clean 6P candidate selection.
    std::map<std::uint64_t, const Track*> tr_by_ev;
    if (tracks != nullptr) {
      for (const auto& t : tracks->rows()) {
        if (t.n_layers_x >= 3U && t.n_layers_y >= 3U) {
          tr_by_ev[t.event_key] = &t;
        }
      }
    }

    const std::size_t n_ev = sp_tbl.EventCount();
    for (std::size_t ev_i = 0U; ev_i < n_ev; ++ev_i) {
      const auto slice = sp_tbl.event_slice(ev_i);
      if (slice.size < 3U) continue;
      const auto ev_key = slice[0].event_key;
      const Track* tr = nullptr;
      if (tracks != nullptr) {
        auto it = tr_by_ev.find(ev_key);
        if (it == tr_by_ev.end()) continue;
        tr = it->second;
      }

      std::array<const SpacePoint*, 3> best{};
      std::array<double, 3> best_dist{1e9, 1e9, 1e9};
      for (const auto& sp : slice) {
        if (sp.layer < 0 || sp.layer >= 3) continue;
        if ((sp.quality_flags & (kSpacePointSingleAxisX | kSpacePointSingleAxisY)) != 0U ||
            sp.cov_xx >= 1e4f || sp.cov_yy >= 1e4f) {
          continue;
        }
        double dist = 0.0;
        if (tr != nullptr) {
          const double px = tr->x0_mm + tr->kx * (sp.z_mm - tr->ref_z_mm);
          const double py = tr->y0_mm + tr->ky * (sp.z_mm - tr->ref_z_mm);
          dist = std::hypot(sp.x_mm - px, sp.y_mm - py);
        }
        const std::size_t l = static_cast<std::size_t>(sp.layer);
        if (best[l] == nullptr || dist < best_dist[l]) {
          best[l] = &sp;
          best_dist[l] = dist;
        }
      }
      if (best[0] != nullptr && best[1] != nullptr && best[2] != nullptr) {
        muon::recon::AlignmentHitTriplet trip;
        for (std::size_t l = 0; l < 3U; ++l) {
          trip.x_mm[l] = best[l]->x_mm;
          trip.y_mm[l] = best[l]->y_mm;
          trip.z_mm[l] = best[l]->z_mm;
          trip.sigma_x_mm[l] =
              std::sqrt(std::max(1e-3, static_cast<double>(best[l]->cov_xx)));
          trip.sigma_y_mm[l] =
              std::sqrt(std::max(1e-3, static_cast<double>(best[l]->cov_yy)));
        }
        out_.push_back(trip);
      }
    }
    return true;
  }
  [[nodiscard]] bool Close(std::string&) override { return true; }

 private:
  std::vector<muon::recon::AlignmentHitTriplet>& out_;
  muon::edm::SlotId sp_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId tr_slot_{muon::edm::kInvalidSlotId};
};

int HandleAlign(const std::string& input_path,
                const std::string& config_path,
                const std::string& output_json,
                const std::string& site_config_dir,
                const std::string& detector_model,
                std::size_t max_iterations,
                std::size_t max_segments) {
  const std::string cfg_path = ResolveDefaultTopologyConfig(config_path);
  const auto files = CollectInputFiles(input_path, max_segments);
  if (files.empty()) {
    std::cerr << "align error: no .mcap/.dat files found at '" << input_path << "'\n";
    return 1;
  }

  std::vector<muon::recon::AlignmentHitTriplet> triplets;
  std::string err;
  for (const auto& f : files) {
    std::unique_ptr<muon::pipeline::CompiledPipeline> pipe;
    if (!CompileSingleFilePipeline(cfg_path, f, site_config_dir, detector_model, "track_fitter",
                                   pipe, err)) {
      std::cerr << "align compile error (" << f << "): " << err << "\n";
      return 1;
    }
    auto sink = std::make_shared<MemoryAlignCollector>(triplets);
    if (!pipe->AttachSink("default", sink, err) || !pipe->Run(err)) {
      std::cerr << "align run error (" << f << "): " << err << "\n";
      return 1;
    }
  }

  const auto res = muon::recon::SolveThreeLayerCosmicAlignment(triplets, max_iterations);
  nlohmann::json layers = nlohmann::json::array();
  for (std::size_t l = 0; l < 3U; ++l) {
    layers.push_back({
        {"layer", l},
        {"dx_mm", res.dx_mm[l]},
        {"dy_mm", res.dy_mm[l]},
        {"dphi_rad", res.dphi_rad[l]},
        {"dphi_mrad", res.dphi_rad[l] * 1000.0},
    });
  }
  nlohmann::json j{
      {"ok", res.tracks_used > 0U},
      {"files_processed", files.size()},
      {"tracks_used", res.tracks_used},
      {"iterations_run", res.iterations_run},
      {"rms_residual_before_mm", res.rms_residual_before_mm},
      {"rms_residual_after_mm", res.rms_residual_after_mm},
      {"mean_dx1_before_mm", res.mean_dx1_before_after_mm[0]},
      {"mean_dx1_after_mm", res.mean_dx1_before_after_mm[1]},
      {"mean_dy1_before_mm", res.mean_dy1_before_after_mm[0]},
      {"mean_dy1_after_mm", res.mean_dy1_before_after_mm[1]},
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
  std::cout << dumped;
  return res.tracks_used > 0U ? 0 : 1;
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

bool WriteTracksArrowIpcFile(const std::string& out_path,
                             const std::vector<muon::edm::Track>& tracks,
                             std::string& err) {
  nanoarrow::UniqueSchema schema;
  ArrowSchemaInit(schema.get());
  constexpr int64_t kCols = 14;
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
  };
  for (int64_t c = 0; c < kCols; ++c) {
    if (ArrowSchemaSetType(schema->children[c], kDefs[c].type) != NANOARROW_OK ||
        ArrowSchemaSetName(schema->children[c], kDefs[c].name) != NANOARROW_OK) {
      err = std::string("failed initializing Arrow column ") + kDefs[c].name;
      return false;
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
  for (std::size_t start = 0; start < tracks.size(); start += kBatchSize) {
    const std::size_t end = std::min(tracks.size(), start + kBatchSize);
    nanoarrow::UniqueArray array;
    if (ArrowArrayInitFromSchema(array.get(), schema.get(), &aerr) != NANOARROW_OK ||
        ArrowArrayStartAppending(array.get()) != NANOARROW_OK) {
      err = std::string("ArrowArrayInit failed: ") + aerr.message;
      return false;
    }
    for (std::size_t i = start; i < end; ++i) {
      const auto& t = tracks[i];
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
                 const std::string& detector_model) {
  const auto t0 = std::chrono::steady_clock::now();
  const std::string cfg_path = ResolveDefaultTopologyConfig(config_path);
  const auto files = CollectInputFiles(input_path, 0U);
  if (files.empty()) {
    std::cerr << "export error: no input files found at '" << input_path << "'\n";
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

  std::vector<muon::edm::Track> tracks;
  std::string err;
  for (const auto& f : files) {
    std::unique_ptr<muon::pipeline::CompiledPipeline> pipe;
    if (!CompileSingleFilePipeline(cfg_path, f, site_config_dir, detector_model, "", pipe, err)) {
      std::cerr << "export compile error (" << f << "): " << err << "\n";
      return 1;
    }
    auto sink = std::make_shared<MemoryTrackExportCollector>(tracks);
    if (!pipe->AttachSink("default", sink, err) || !pipe->Run(err)) {
      std::cerr << "export run error (" << f << "): " << err << "\n";
      return 1;
    }
  }

  datasketches::tdigest_double td_rmse(200);
  datasketches::tdigest_double td_theta(200);
  std::size_t n_6p = 0U;
  for (const auto& t : tracks) {
    td_rmse.update(std::hypot(t.rmse_x_mm, t.rmse_y_mm));
    td_theta.update(t.theta_deg);
    if (t.n_layers_x >= 3U && t.n_layers_y >= 3U) ++n_6p;
  }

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
           "rmse_mm,chi2,ndf,n_planes\n";
    for (const auto& t : tracks) {
      ofs << t.event_key << ',' << t.trigger_id << ',' << t.t0_ns << ',' << t.ref_z_mm << ','
          << t.x0_mm << ',' << t.y0_mm << ',' << t.kx << ',' << t.ky << ',' << t.theta_deg << ','
          << t.phi_deg << ',' << std::hypot(t.rmse_x_mm, t.rmse_y_mm) << ',' << t.chi2 << ','
          << t.ndf << ',' << (t.n_layers_x + t.n_layers_y) << '\n';
    }
  } else {
    if (!WriteTracksArrowIpcFile(output_path, tracks, err)) {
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
      {"input", input_path},
      {"files_processed", files.size()},
      {"output", output_path},
      {"rows_exported", tracks.size()},
      {"six_plane_tracks", n_6p},
      {"bytes_written", bytes_written},
      {"elapsed_s", elapsed_s},
      {"rmse_p50_mm", tracks.empty() ? 0.0 : td_rmse.get_quantile(0.5)},
      {"rmse_p90_mm", tracks.empty() ? 0.0 : td_rmse.get_quantile(0.9)},
      {"theta_p50_deg", tracks.empty() ? 0.0 : td_theta.get_quantile(0.5)},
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
    datasketches::tdigest_double rmse_td{200};
    datasketches::tdigest_double theta_td{200};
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
             std::size_t max_segments) {
  const std::string cfg_path = ResolveDefaultTopologyConfig(config_path);
  const auto files = CollectInputFiles(run_dir, max_segments);
  if (files.empty()) {
    std::cerr << "qc error: no .mcap/.dat files found in '" << run_dir << "'\n";
    return 1;
  }

  MemoryQcCollector::Stats st;
  std::string err;
  for (const auto& f : files) {
    std::unique_ptr<muon::pipeline::CompiledPipeline> pipe;
    if (!CompileSingleFilePipeline(cfg_path, f, site_config_dir, detector_model, "", pipe, err)) {
      std::cerr << "qc compile error (" << f << "): " << err << "\n";
      return 1;
    }
    auto sink = std::make_shared<MemoryQcCollector>(st);
    if (!pipe->AttachSink("default", sink, err) || !pipe->Run(err)) {
      std::cerr << "qc run error (" << f << "): " << err << "\n";
      return 1;
    }
  }

  std::uint64_t plane_min = std::numeric_limits<std::uint64_t>::max();
  std::uint64_t plane_max = 0ULL;
  nlohmann::json plane_j = nlohmann::json::object();
  for (std::size_t l = 0; l < 3U; ++l) {
    for (std::size_t a = 0; a < 2U; ++a) {
      const auto c = st.plane_clusters[l][a];
      plane_min = std::min(plane_min, c);
      plane_max = std::max(plane_max, c);
      plane_j["L" + std::to_string(l) + (a == 0U ? "X" : "Y")] = c;
    }
  }
  const double plane_balance_ratio =
      (plane_max > 0ULL) ? static_cast<double>(plane_min) / static_cast<double>(plane_max) : 0.0;
  const double frac_6p =
      (st.tracks > 0ULL) ? static_cast<double>(st.tracks_6p) / static_cast<double>(st.tracks) : 0.0;

  std::uint64_t top_strip_hits = 0ULL;
  for (const auto& kv : st.strip_hits) {
    top_strip_hits = std::max(top_strip_hits, kv.second);
  }
  const double top_strip_occ =
      (st.events > 0ULL) ? static_cast<double>(top_strip_hits) / static_cast<double>(st.events) : 0.0;

  // Compute TVD between measured zenith distribution and analytical cos^2(theta)*sin(theta)*A(theta)
  // over [0, 75] deg (using empirical 15-bin reference normalization across active detector acceptance).
  double sum_meas = 0.0;
  double sum_model = 0.0;
  std::array<double, 15> model_w{};
  for (std::size_t i = 0; i < 15U; ++i) {
    const double th_rad = ((static_cast<double>(i) + 0.5) * 5.0) * (3.14159265358979323846 / 180.0);
    const double tan_t = std::tan(th_rad);
    // Exact square-aperture geometric acceptance factor (L/H = 300/409.6 = 0.7324) * cos^2 * sin
    const double alpha = 0.732421875 * tan_t;
    const double geom_acc = (alpha < 1.0) ? (1.0 - 1.2732395 * alpha + alpha * alpha / 3.14159265358979323846) : 0.0;
    model_w[i] = std::pow(std::cos(th_rad), 2.0) * std::sin(th_rad) * std::max(0.0, geom_acc);
    sum_model += model_w[i];
    sum_meas += static_cast<double>(st.theta_bins[i]);
  }
  double tvd_cos2 = 1.0;
  if (sum_meas > 0.0 && sum_model > 0.0) {
    double l1 = 0.0;
    for (std::size_t i = 0; i < 15U; ++i) {
      l1 += std::fabs(static_cast<double>(st.theta_bins[i]) / sum_meas - model_w[i] / sum_model);
    }
    tvd_cos2 = 0.5 * l1;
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

  const bool plane_balance_ok = (st.clusters == 0ULL) ? false : (plane_balance_ratio >= 0.55);
  const bool six_plane_ok = (st.tracks > 0ULL) && (frac_6p >= 0.65);
  const bool hot_strip_ok = (top_strip_occ < 0.15);
  const bool angular_tvd_ok = (tvd_cos2 < 0.18);
  const bool overall_pass = plane_balance_ok && six_plane_ok && hot_strip_ok && angular_tvd_ok;

  nlohmann::json j{
      {"ok", overall_pass},
      {"overall_pass", overall_pass},
      {"run_dir", run_dir},
      {"manifest_run_id", manifest_run_id},
      {"segments_checked", files.size()},
      {"events", st.events},
      {"clusters", st.clusters},
      {"tracks_total", st.tracks},
      {"tracks_6p", st.tracks_6p},
      {"tracks_5p", st.tracks_5p},
      {"six_plane_fraction", frac_6p},
      {"plane_clusters", std::move(plane_j)},
      {"plane_min_max_ratio", plane_balance_ratio},
      {"top_strip_occupancy", top_strip_occ},
      {"rmse_p50_mm", st.tracks > 0ULL ? st.rmse_td.get_quantile(0.5) : 0.0},
      {"rmse_p90_mm", st.tracks > 0ULL ? st.rmse_td.get_quantile(0.9) : 0.0},
      {"rmse_p99_mm", st.tracks > 0ULL ? st.rmse_td.get_quantile(0.99) : 0.0},
      {"theta_p50_deg", st.tracks > 0ULL ? st.theta_td.get_quantile(0.5) : 0.0},
      {"angular_tvd_vs_cos2", tvd_cos2},
      {"checks",
       {{"plane_balance_ok", plane_balance_ok},
        {"six_plane_fraction_ok", six_plane_ok},
        {"hot_strip_ok", hot_strip_ok},
        {"angular_tvd_ok", angular_tvd_ok}}},
  };
  const std::string dumped = j.dump(2) + "\n";
  if (!output_json.empty()) {
    std::ofstream ofs(output_json, std::ios::out | std::ios::trunc);
    if (!ofs.is_open()) {
      std::cerr << "qc error: failed to open '" << output_json << "'\n";
      return 1;
    }
    ofs << dumped;
  }
  std::cout << dumped;
  return overall_pass ? 0 : 1;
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

  // 6. align subcommand (Eigen3 6-plane internal alignment)
  auto* cmd_align = app.add_subcommand("align", "Solve 3-layer (6-plane) internal alignment with Eigen3");
  std::string align_input;
  std::string align_config;
  std::string align_output;
  std::string align_site;
  std::string align_detector;
  std::size_t align_iters = 8U;
  std::size_t align_max_segs = 4U;
  cmd_align->add_option("-i,--input", align_input, "Input .mcap/.dat file or run dir")->required();
  cmd_align->add_option("-c,--config", align_config, "Pipeline TOML recipe (default T1_standard_muon.toml)");
  cmd_align->add_option("-o,--output", align_output, "Output alignment JSON path");
  cmd_align->add_option("--site-config", align_site, "Override detector config directory");
  cmd_align->add_option("--detector", align_detector, "Detector preset (shentie|nankeda)");
  cmd_align->add_option("--max-iterations", align_iters, "Max alignment Gauss-Newton iterations");
  cmd_align->add_option("--max-segments", align_max_segs, "Max segments when input is directory (0=all)");

  // 7. export subcommand (Apache Arrow IPC / CSV columnar track export)
  auto* cmd_export = app.add_subcommand("export", "Export reconstructed tracks to Arrow IPC (.arrow) or CSV");
  std::string export_input;
  std::string export_config;
  std::string export_output;
  std::string export_fmt = "auto";
  std::string export_site;
  std::string export_detector;
  cmd_export->add_option("-i,--input", export_input, "Input .mcap/.dat/.edm or dir")->required();
  cmd_export->add_option("-c,--config", export_config, "Pipeline TOML recipe (default T1_standard_muon.toml)");
  cmd_export->add_option("-o,--output", export_output, "Output .arrow or .csv path")->required();
  cmd_export->add_option("--format", export_fmt, "Output format (auto|arrow|csv)");
  cmd_export->add_option("--site-config", export_site, "Override detector config directory");
  cmd_export->add_option("--detector", export_detector, "Detector preset (shentie|nankeda)");

  // 8. qc subcommand (Automated soak / run QA scorecard)
  auto* cmd_qc = app.add_subcommand("qc", "Generate automated QA scorecard over a run dir or MCAP file");
  std::string qc_run_dir;
  std::string qc_config;
  std::string qc_output;
  std::string qc_site;
  std::string qc_detector;
  std::size_t qc_max_segs = 0U;
  cmd_qc->add_option("-r,--run-dir", qc_run_dir, "Run directory or MCAP/.dat file")->required();
  cmd_qc->add_option("-c,--config", qc_config, "Pipeline TOML recipe (default T1_standard_muon.toml)");
  cmd_qc->add_option("-o,--output", qc_output, "Optional QC JSON report output path");
  cmd_qc->add_option("--site-config", qc_site, "Override detector config directory");
  cmd_qc->add_option("--detector", qc_detector, "Detector preset (shentie|nankeda)");
  cmd_qc->add_option("--max-segments", qc_max_segs, "Max segments to sample (0=all)");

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
    return HandleAlign(align_input, align_config, align_output, align_site, align_detector,
                       align_iters, align_max_segs);
  }
  if (*cmd_export) {
    return HandleExport(export_input, export_config, export_output, export_fmt, export_site,
                        export_detector);
  }
  if (*cmd_qc) {
    return HandleQc(qc_run_dir, qc_config, qc_output, qc_site, qc_detector, qc_max_segs);
  }
  return 0;
}
