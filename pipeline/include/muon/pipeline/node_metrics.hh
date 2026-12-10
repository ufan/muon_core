#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "muon/edm/batch_frame.hh"

namespace muon::pipeline {

enum class MetricsMode : std::uint8_t {
  kOff = 0,
  kBasic = 1,
  kPhysicsHist = 2,
};

[[nodiscard]] inline bool ParseMetricsMode(std::string_view text, MetricsMode& out) noexcept {
  if (text == "off") {
    out = MetricsMode::kOff;
    return true;
  }
  if (text == "basic") {
    out = MetricsMode::kBasic;
    return true;
  }
  if (text == "physics_hist") {
    out = MetricsMode::kPhysicsHist;
    return true;
  }
  return false;
}

[[nodiscard]] inline const char* MetricsModeName(MetricsMode m) noexcept {
  switch (m) {
    case MetricsMode::kOff:
      return "off";
    case MetricsMode::kBasic:
      return "basic";
    case MetricsMode::kPhysicsHist:
      return "physics_hist";
  }
  return "off";
}

struct Histogram1D {
  std::string name{};
  double min_val{0.0};
  double max_val{1.0};
  std::vector<std::uint64_t> bins{};
  std::uint64_t underflow{0};
  std::uint64_t overflow{0};
  std::uint64_t entries{0};

  void Fill(double val) noexcept;
};

struct HistogramAxisDto {
  std::string name{};
  std::string unit{};
  std::uint32_t n_bins{0};
  double min_val{0.0};
  double max_val{1.0};
  bool circular{false};
  bool log_scale{false};
};

// Hardware-free 1D histogram / Welford profile snapshot matching muon.v1.Histogram1DSnapshot.
struct ExportedHist1D {
  std::string id{};
  HistogramAxisDto axis{};
  std::uint64_t entries{0};
  std::uint64_t underflow{0};
  std::uint64_t overflow{0};
  std::vector<double> counts{};
  std::vector<double> means{};
  std::vector<double> variances{};
};

// Hardware-free 2D histogram / Welford profile snapshot matching muon.v1.Histogram2DSnapshot.
struct ExportedHist2D {
  std::string id{};
  HistogramAxisDto x_axis{};
  HistogramAxisDto y_axis{};
  std::uint64_t entries{0};
  std::vector<double> counts{};
  std::vector<double> means{};
};

inline constexpr std::size_t kLatencyLog2Bins = 40U;
inline constexpr std::size_t kMaxTrackedOutputCols = 16U;

struct ColumnRowMetric {
  std::string tag{};
  std::string type_name{};
  std::uint64_t rows{0};
};

struct CustomGaugeMetric {
  std::string name{};
  double value{0.0};
};

struct StageMetricsSnapshot {
  std::string stage_id{};
  std::string stage_type{};
  MetricsMode mode{MetricsMode::kOff};
  std::uint64_t frames_in{0};
  std::uint64_t frames_out{0};
  std::uint64_t rows_in{0};
  std::uint64_t rows_out{0};
  std::uint64_t errors{0};
  std::uint64_t tap_received{0};
  std::uint64_t tap_delivered{0};
  std::uint64_t tap_dropped{0};
  std::uint64_t latency_ns_sum{0};
  std::uint64_t latency_ns_max{0};
  std::uint64_t flush_calls{0};
  std::uint64_t flush_latency_ns_sum{0};
  std::uint64_t flush_latency_ns_max{0};
  std::array<std::uint64_t, kLatencyLog2Bins> latency_log2_ns_bins{};
  double p50_exec_us{0.0};
  double p95_exec_us{0.0};
  double p99_exec_us{0.0};
  std::vector<ColumnRowMetric> output_columns{};
  std::vector<Histogram1D> physics_hists{};
  std::vector<CustomGaugeMetric> custom_gauges{};

  [[nodiscard]] double PercentileExecUs(double quantile = 0.99) const noexcept;
};

// Lock-free per-worker telemetry accumulator (oneTBB enumerable_thread_specific behind pImpl).
class NodeMetrics {
 public:
  NodeMetrics(std::string stage_id, std::string stage_type, MetricsMode mode);
  ~NodeMetrics();

  NodeMetrics(const NodeMetrics&) = delete;
  NodeMetrics& operator=(const NodeMetrics&) = delete;

  [[nodiscard]] MetricsMode mode() const noexcept;
  void set_mode(MetricsMode mode) noexcept;

  void RecordCall(std::uint64_t rows_in,
                  std::uint64_t rows_out,
                  std::uint64_t latency_ns,
                  bool ok) noexcept;

  // Records Phase 2 EOF flush (FlushWindowed / FinalizeRun) separately from per-batch
  // frames_in / latency_ns_sum so EOF flushes update output rows/frames and flush duration
  // without distorting per-batch avg_exec_us or latency histograms.
  void RecordFlush(std::uint64_t frames_out,
                   std::uint64_t rows_out,
                   std::uint64_t latency_ns,
                   bool ok) noexcept;

  void ObservePhysics(std::string_view hist_name,
                      double value,
                      double min_val,
                      double max_val,
                      std::size_t n_bins);

  void ObservePhysicsBatch(std::string_view hist_name,
                           const double* values,
                           std::size_t count,
                           double min_val,
                           double max_val,
                           std::size_t n_bins);

  void ObservePhysicsBatch(std::string_view hist_name,
                           const float* values,
                           std::size_t count,
                           double min_val,
                           double max_val,
                           std::size_t n_bins);

  void SetOutputColumns(std::vector<std::pair<std::string, std::string>> cols);
  void RecordOutputColumnRows(std::size_t col_idx, std::uint64_t rows) noexcept;

  void UpdateTapCounters(std::uint64_t received,
                         std::uint64_t delivered,
                         std::uint64_t dropped) noexcept;

  void SetCustomGauge(std::string_view name, double value);
  void AddCustomGauge(std::string_view name, double delta);

  [[nodiscard]] StageMetricsSnapshot Snapshot() const;
  [[nodiscard]] double PercentileExecUs(double quantile = 0.99) const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

class ITelemetrySink {
 public:
  virtual ~ITelemetrySink() = default;
  virtual void OnStageMetrics(const StageMetricsSnapshot& snap) = 0;
  virtual void OnTapFrame(std::string_view stage_id, const muon::edm::FrameLease& lease) = 0;
};

}  // namespace muon::pipeline
