#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "muon/conditions/v3/exposure.hh"
#include "muon/edm/batch_frame.hh"
#include "muon/edm/column_schema.hh"
#include "muon/pipeline/data_endpoint.hh"
#include "muon/pipeline/node_metrics.hh"
#include "muon/pipeline/node_tap.hh"
#include "muon/pipeline/stage.hh"

namespace muon::pipeline {

struct SourceSpec {
  std::string id{"primary"};
  std::string kind{"raw_dat"};  // raw_dat, mcap, edm, aux_csv
  std::string path{};
  std::size_t batch_frames{64};
  bool loop{false};
  std::string column_tag{};   // Optional override (default depends on kind)
  std::string column_type{};  // Optional EDM type name for custom/memory sources
};

struct TapSpec {
  std::string stage_id{};
  double max_hz{30.0};
  std::string output{};  // Optional output path or sink label
};

struct OutputSpec {
  std::string id{"default"};
  std::string kind{"jsonl"};  // jsonl, mcap, edm, csv_metrics
  std::string from{};         // Upstream stage id
  std::string path{};
  std::vector<std::string> columns{};
};

struct PipelineConfig {
  std::string name{"muon-pipeline"};
  std::string base_dir{};  // Directory containing source pipeline.toml (for relative path help)
  std::uint32_t workers{0};  // 0 = TBB hardware default
  std::size_t readout_depot_capacity{16};
  std::size_t event_depot_capacity{16};
  std::size_t max_inflight{8};
  MetricsMode metrics{MetricsMode::kBasic};
  std::vector<std::string> plugins{};

  PipelineTuningConfig tuning{};
  ConditionsBundle conditions{};
  std::vector<SourceSpec> sources{};
  std::vector<StageConfig> stages{};
  std::vector<TapSpec> taps{};
  std::vector<OutputSpec> outputs{};
};

struct CompileOptions {
  std::string until_stage{};
  std::string from_stage{};
  std::vector<std::string> keep_stages{};
  std::vector<std::string> extra_plugins{};
  std::optional<std::uint32_t> override_workers{};
  std::optional<MetricsMode> override_metrics{};
  std::optional<ConditionsBundle> override_conditions{};
  std::optional<PipelineTuningConfig> override_tuning{};
  std::optional<muon::conditions::v3::ConditionsBindingConfig> override_conditions_binding{};
  std::shared_ptr<IDataSource> resume_source{};  // Explicit source used when `from_stage` is set
  std::unordered_map<std::string, std::shared_ptr<IDataSource>> preattached_sources{};
  bool allow_provenance_mismatch{false};
};

struct DepotStatsSnapshot {
  std::size_t readout_capacity{0};
  std::size_t readout_available{0};
  std::size_t readout_active{0};
  std::uint64_t readout_acquired{0};
  std::uint64_t readout_recycled{0};
  std::size_t event_capacity{0};
  std::size_t event_available{0};
  std::size_t event_active{0};
  std::uint64_t event_acquired{0};
  std::uint64_t event_recycled{0};
};

// Loads a pipeline configuration from a TOML recipe (e.g. configs/topologies/T1_standard_muon.toml).
[[nodiscard]] bool LoadPipelineConfigFromToml(const std::string& toml_path,
                                              PipelineConfig& out,
                                              std::string& error_out);

[[nodiscard]] bool LoadPipelineConfigFromTomlString(std::string_view toml_text,
                                                    const std::string& base_dir,
                                                    PipelineConfig& out,
                                                    std::string& error_out);

struct ReprojectedExportEpoch {
  std::uint32_t upstream_epoch_idx{0U};
  std::int64_t min_ts_ns{0};
  std::int64_t max_ts_ns{0};
  std::shared_ptr<const muon::conditions::v3::ConditionsSlice> slice{};
};

void MergeConditionsReceipt(muon::conditions::v3::ConditionsReceipt& dst,
                            const muon::conditions::v3::ConditionsReceipt& src);

// Merges `next_provenance_json` (`muon.provenance.v1`) into `accum_provenance_json` across
// multi-file exports (combining `L0_acquisition.segment_files`, merging `L1_preprocess` /
// `L2_recon` receipts while retaining all non-duplicate `payload_sha256s`, and appending/
// renumbering `exposure_epochs` `0..M-1`). Returns `exposure_epochs.size()` of `next`.
std::size_t MergePipelineProvenanceV1Json(std::string& accum_provenance_json,
                                          std::string_view next_provenance_json);

[[nodiscard]] std::string BuildReprojectedEdmProvenanceV1Json(
    std::string_view upstream_provenance_json,
    const std::string& input_edm_path,
    const std::shared_ptr<const muon::conditions::v3::ConditionsSlice>& first_slice,
    const std::vector<ReprojectedExportEpoch>& export_epochs,
    bool has_pre_iov_clamp,
    bool use_cli_rot_override,
    const std::array<double, 3>& cli_rot_deg,
    bool preserve_upstream_conditions = false);

class CompiledPipeline {
 public:
  CompiledPipeline();
  ~CompiledPipeline();

  CompiledPipeline(const CompiledPipeline&) = delete;
  CompiledPipeline& operator=(const CompiledPipeline&) = delete;

  [[nodiscard]] const PipelineConfig& config() const noexcept;
  [[nodiscard]] const muon::edm::BatchSchema& schema() const noexcept;
  [[nodiscard]] const std::vector<std::string>& execution_order() const noexcept;
  [[nodiscard]] const std::vector<std::string>& active_output_stages() const noexcept;
  [[nodiscard]] const ConditionsBundle& resolved_conditions() const noexcept;
  [[nodiscard]] const muon::conditions::v3::ConditionsProvider* conditions_provider() const noexcept;
  [[nodiscard]] muon::conditions::v3::ConditionsProvider* conditions_provider() noexcept;
  [[nodiscard]] const muon::conditions::v3::ConditionsReceipt& conditions_receipt() const noexcept;
  [[nodiscard]] std::shared_ptr<const muon::conditions::v3::ConditionsSlice>
  initial_conditions_slice() const noexcept;
  [[nodiscard]] const std::string& provenance_json() const noexcept;
  [[nodiscard]] const std::vector<muon::conditions::v3::ExposureEpochSummary>& exposure_epochs()
      const noexcept;

  [[nodiscard]] bool AttachSource(std::string_view source_id,
                                  std::shared_ptr<IDataSource> source,
                                  std::string& error_out);

  [[nodiscard]] bool AttachSink(std::string_view output_id,
                                std::shared_ptr<IDataSink> sink,
                                std::string& error_out);

  // Enables/disables arbitrary intermediate node taps cleanly without stalling upstream.
  [[nodiscard]] bool EnableTap(std::string_view stage_id,
                               double max_hz,
                               TapCallback cb,
                               std::string& error_out);
  [[nodiscard]] bool DisableTap(std::string_view stage_id);

  void SetTelemetrySink(ITelemetrySink* sink);

  // Executes the oneTBB flow::graph inside configured task_arena with deterministic EOF flush.
  [[nodiscard]] bool Run(std::string& error_out);

  [[nodiscard]] std::vector<StageMetricsSnapshot> MetricsSnapshots() const;
  [[nodiscard]] TapStatsSnapshot TapStats(std::string_view stage_id) const;
  [[nodiscard]] DepotStatsSnapshot DepotStats() const;

 private:
  friend class PipelineCompiler;
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

class PipelineCompiler {
 public:
  using SourceSchemaReader = std::function<bool(
      const SourceSpec&, muon::edm::BatchSchema&, std::string&)>;

  static void RegisterSourceSchemaReader(std::string kind, SourceSchemaReader reader);

  // Validates DAG acyclicity, port types, single-writer slot immutability, --until/--from/--keep
  // slicing, loads plugins & conditions, resolves all SlotIds, and allocates depots.
  [[nodiscard]] static bool Compile(const PipelineConfig& cfg,
                                    const CompileOptions& opts,
                                    std::unique_ptr<CompiledPipeline>& out,
                                    std::string& error_out);
};

}  // namespace muon::pipeline
