#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "muon/edm/canonical_tracks.hh"
#include "muon/pipeline/data_endpoint.hh"
#include "muon/pipeline/node_metrics.hh"

namespace muon::io {

// Exports human- and machine-inspectable JSON Lines summarizing BatchFrame columns
// using reflective schema traversal keyed by column tag (`columns.<tag>`).
class JsonlSummarySink final : public muon::pipeline::IDataSink {
 public:
  explicit JsonlSummarySink(std::string output_path,
                            bool include_samples = false,
                            std::vector<std::string> columns_filter = {});
  ~JsonlSummarySink() override;

  [[nodiscard]] std::string_view Name() const noexcept override { return "JsonlSummarySink"; }
  [[nodiscard]] bool Open(const muon::edm::BatchSchema& schema,
                          std::string& error_out) override;
  [[nodiscard]] bool Consume(const muon::edm::BatchFrame& frame,
                             std::string& error_out) override;
  void SetProvenanceJson(std::string provenance_json) override;
  [[nodiscard]] bool Close(std::string& error_out) override;

  [[nodiscard]] std::uint64_t frames_written() const noexcept;

 private:
  struct Impl;
  std::string output_path_;
  bool include_samples_;
  std::vector<std::string> columns_filter_;
  std::unique_ptr<Impl> impl_;
};

// Serializes BatchFrame summary to one JSON line (shared by JsonlSummarySink & MCAP/tap outputs).
[[nodiscard]] std::string FormatBatchFrameSummaryJson(
    const muon::edm::BatchFrame& frame,
    const muon::edm::BatchSchema& schema,
    bool include_samples = false,
    const std::vector<std::string>& columns_filter = {});

// Serializes a single written EDM column into JSON object `{tag, type, count, rows}`.
[[nodiscard]] std::string FormatBatchColumnJson(const muon::edm::BatchFrame& frame,
                                                const muon::edm::ColumnSpec& spec,
                                                std::size_t max_rows = 0U);

// Persists lock-free NodeMetrics snapshots to CSV (`--metrics-out`).
class CsvMetricsSink final : public muon::pipeline::ITelemetrySink {
 public:
  explicit CsvMetricsSink(std::string csv_path);
  ~CsvMetricsSink() override;

  void OnStageMetrics(const muon::pipeline::StageMetricsSnapshot& snap) override;
  void OnTapFrame(std::string_view stage_id, const muon::edm::FrameLease& lease) override;
  [[nodiscard]] bool Flush(std::string& error_out);

 private:
  struct Impl;
  std::string csv_path_;
  std::unique_ptr<Impl> impl_;
};

[[nodiscard]] bool WriteMetricsSnapshotsCsv(
    const std::string& csv_path,
    const std::vector<muon::pipeline::StageMetricsSnapshot>& snaps,
    std::string& error_out);

struct ArrowExportTrackRow {
  muon::edm::Track track{};
  std::uint32_t file_index{0};
  std::string source_file{};
  std::uint64_t utc_timestamp_ns{0};
  std::string timestamp_quality{"monotonic_only"};
};

struct ArrowIpcInspectSummary {
  std::string file_path{};
  std::uint64_t byte_size{0};
  std::uint64_t row_count{0};
  std::vector<std::string> column_names{};
  std::string coordinate_frame{};
  std::string pose_source{};
  std::string provenance_json{};
};

[[nodiscard]] bool WriteTracksArrowIpcFile(const std::string& out_path,
                                           const std::vector<ArrowExportTrackRow>& rows,
                                           const std::string& coordinate_frame,
                                           const std::string& pose_source,
                                           const std::array<double, 3>& mount_rotation_deg,
                                           const std::string& provenance_json,
                                           std::string& error_out);

[[nodiscard]] bool InspectArrowIpcFile(const std::string& arrow_path,
                                       ArrowIpcInspectSummary& out,
                                       std::string& error_out);

#ifdef MUON_WITH_ROOT
[[nodiscard]] std::shared_ptr<muon::pipeline::IDataSink> CreateRootTreeSink(
    const std::string& root_path);
#endif

#ifdef MUON_WITH_ARROW
[[nodiscard]] std::shared_ptr<muon::pipeline::IDataSink> CreateArrowParquetSink(
    const std::string& parquet_path);
#endif

}  // namespace muon::io
