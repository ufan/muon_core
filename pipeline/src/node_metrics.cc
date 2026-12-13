#include "muon/pipeline/node_metrics.hh"

#include <boost/histogram.hpp>
#include <tbb/enumerable_thread_specific.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace muon::pipeline {
namespace {

namespace bh = boost::histogram;

// 40 log2 octaves * 64 sub-bins/octave = 2560 log2-uniform bins over [1 ns, 2^40 ns (~1099.5 s)].
// Sub-bin width is 2^(1/64) - 1 = 1.09% (+/-0.54% midpoint error) at 20.5 KB per worker
// (12x smaller than HdrHistogram_c) while mapping 64 sub-bins deterministically onto each
// backward-compatible log2 octave bin [0..39].
constexpr std::size_t kSubBinsPerOctave = 64U;
constexpr std::size_t kLatencyHistBins = kLatencyLog2Bins * kSubBinsPerOctave;
constexpr double kMaxLatencyOctave = static_cast<double>(kLatencyLog2Bins);

struct Log2Transform {
  double forward(double x) const noexcept {
    // Small positive bias guarantees exact integer powers 2^k land in sub-bin 64*k (octave k).
    return (x <= 1.0) ? 0.0 : (std::log2(x) + 1e-12);
  }
  double inverse(double y) const noexcept { return std::exp2(y); }
};

using LatencyAxis = bh::axis::regular<double, Log2Transform>;
using LatencyHist = bh::histogram<std::tuple<LatencyAxis>, bh::storage_adaptor<std::vector<std::uint64_t>>>;

using PhysicsAxis1D = bh::axis::regular<double>;
using PhysicsHist1D =
    bh::histogram<std::tuple<PhysicsAxis1D>, bh::storage_adaptor<std::vector<std::uint64_t>>>;

LatencyHist MakeLatencyHist() {
  const double max_ns = std::exp2(kMaxLatencyOctave);
  return bh::make_histogram_with(std::vector<std::uint64_t>(),
                                 LatencyAxis(static_cast<unsigned>(kLatencyHistBins), 1.0, max_ns));
}

PhysicsHist1D MakePhysicsHist1D(std::size_t n_bins, double min_val, double max_val) {
  const unsigned nb = static_cast<unsigned>(std::max<std::size_t>(1U, n_bins));
  const double hi = (max_val > min_val) ? max_val : (min_val + 1.0);
  return bh::make_histogram_with(std::vector<std::uint64_t>(), PhysicsAxis1D(nb, min_val, hi));
}

double QuantileFromLatencyHistUs(const LatencyHist& h,
                                 double quantile,
                                 std::uint64_t max_ns_observed) noexcept {
  const double q = std::clamp(quantile, 0.0, 1.0);
  std::uint64_t total = h.at(-1) + h.at(static_cast<int>(kLatencyHistBins));
  for (std::size_t i = 0U; i < kLatencyHistBins; ++i) {
    total += h.at(static_cast<int>(i));
  }
  if (total == 0U) {
    return 0.0;
  }
  if (q <= 0.0) {
    for (std::size_t i = 0U; i < kLatencyHistBins; ++i) {
      if (h.at(static_cast<int>(i)) > 0U) {
        const double lo_ns = std::exp2(static_cast<double>(i) / static_cast<double>(kSubBinsPerOctave));
        return lo_ns / 1000.0;
      }
    }
    return static_cast<double>(max_ns_observed) / 1000.0;
  }

  const double target_pos = q * static_cast<double>(total);
  std::uint64_t accum = h.at(-1);
  if (static_cast<double>(accum) >= target_pos) {
    return 0.001;  // <= 1 ns
  }

  for (std::size_t i = 0U; i < kLatencyHistBins; ++i) {
    const std::uint64_t c = h.at(static_cast<int>(i));
    if (c == 0U) {
      continue;
    }
    const std::uint64_t next_accum = accum + c;
    if (static_cast<double>(next_accum) >= target_pos - 1e-12) {
      const double frac =
          std::clamp((target_pos - static_cast<double>(accum)) / static_cast<double>(c), 0.0, 1.0);
      const double log2_val =
          (static_cast<double>(i) + frac) / static_cast<double>(kSubBinsPerOctave);
      double est_ns = std::exp2(log2_val);
      if (max_ns_observed > 0U) {
        est_ns = std::min(est_ns, static_cast<double>(max_ns_observed));
      }
      return est_ns / 1000.0;
    }
    accum = next_accum;
  }
  return static_cast<double>(max_ns_observed) / 1000.0;
}

}  // namespace

double StageMetricsSnapshot::PercentileExecUs(double quantile) const noexcept {
  const double q = std::clamp(quantile, 0.0, 1.0);
  if (std::fabs(q - 0.50) < 1e-6 && p50_exec_us > 0.0) return p50_exec_us;
  if (std::fabs(q - 0.95) < 1e-6 && p95_exec_us > 0.0) return p95_exec_us;
  if (std::fabs(q - 0.99) < 1e-6 && p99_exec_us > 0.0) return p99_exec_us;
  std::uint64_t total = 0U;
  for (std::uint64_t c : latency_log2_ns_bins) {
    total += c;
  }
  if (total == 0U) {
    return static_cast<double>(latency_ns_max) / 1000.0;
  }
  std::uint64_t target = 1U;
  if (q > 0.0) {
    const double raw = std::ceil(q * static_cast<double>(total) - 1e-12);
    target = static_cast<std::uint64_t>(std::max(1.0, raw));
    if (target > total) {
      target = total;
    }
  }
  std::uint64_t accum = 0U;
  for (std::size_t b = 0U; b < latency_log2_ns_bins.size(); ++b) {
    accum += latency_log2_ns_bins[b];
    if (accum >= target) {
      if (b + 1U >= latency_log2_ns_bins.size()) {
        return static_cast<double>(latency_ns_max) / 1000.0;
      }
      const std::uint64_t upper_ns = 1ULL << (b + 1U);
      const std::uint64_t capped_ns =
          (latency_ns_max > 0U) ? std::min(upper_ns, latency_ns_max) : upper_ns;
      return static_cast<double>(capped_ns) / 1000.0;
    }
  }
  return static_cast<double>(latency_ns_max) / 1000.0;
}

void Histogram1D::Fill(double val) noexcept {
  if (bins.empty() || !std::isfinite(val)) {
    return;
  }
  ++entries;
  if (val < min_val) {
    ++underflow;
    return;
  }
  if (val >= max_val) {
    ++overflow;
    return;
  }
  const double span = max_val - min_val;
  if (span <= 0.0) {
    ++bins[0];
    return;
  }
  const double frac = (val - min_val) / span;
  std::size_t idx = static_cast<std::size_t>(frac * static_cast<double>(bins.size()));
  if (idx >= bins.size()) {
    idx = bins.size() - 1U;
  }
  ++bins[idx];
}

struct WorkerPhysicsHistEntry {
  double min_val{0.0};
  double max_val{1.0};
  std::size_t n_bins{1};
  PhysicsHist1D hist;
};

struct WorkerStats {
  std::atomic<std::uint64_t> frames_in{0};
  std::atomic<std::uint64_t> frames_out{0};
  std::atomic<std::uint64_t> rows_in{0};
  std::atomic<std::uint64_t> rows_out{0};
  std::atomic<std::uint64_t> errors{0};
  std::atomic<std::uint64_t> latency_ns_sum{0};
  std::atomic<std::uint64_t> latency_ns_max{0};
  std::atomic<std::uint64_t> flush_calls{0};
  std::atomic<std::uint64_t> flush_latency_ns_sum{0};
  std::atomic<std::uint64_t> flush_latency_ns_max{0};
  std::array<std::atomic<std::uint64_t>, kMaxTrackedOutputCols> output_col_rows{};

  // Per-worker uncontended mutex (contended only during infrequent 1 Hz Snapshot() reads).
  std::mutex hist_mu;
  LatencyHist latency_hist{MakeLatencyHist()};
  std::unordered_map<std::string, WorkerPhysicsHistEntry> hists;

  WorkerStats() {
    for (auto& c : output_col_rows) {
      c.store(0U, std::memory_order_relaxed);
    }
  }
};

struct NodeMetrics::Impl {
  std::string stage_id;
  std::string stage_type;
  std::atomic<MetricsMode> mode{MetricsMode::kBasic};
  mutable std::mutex workers_mu;
  mutable std::vector<std::shared_ptr<WorkerStats>> registered_workers{};
  // Store raw pointers in TLS; WorkerStats is fully constructed before publication
  // into registered_workers so concurrent Snapshot() never observes half-built ETS slots.
  mutable tbb::enumerable_thread_specific<WorkerStats*> worker_tls{
      static_cast<WorkerStats*>(nullptr)};
  std::vector<std::pair<std::string, std::string>> output_col_defs{};
  std::atomic<std::uint64_t> tap_received{0};
  std::atomic<std::uint64_t> tap_delivered{0};
  std::atomic<std::uint64_t> tap_dropped{0};
  mutable std::mutex gauge_mu;
  std::unordered_map<std::string, double> custom_gauges{};

  Impl(std::string id, std::string type, MetricsMode m)
      : stage_id(std::move(id)), stage_type(std::move(type)), mode(m) {}

  WorkerStats& LocalWorker() const {
    WorkerStats*& slot = worker_tls.local();
    if (slot == nullptr) {
      auto ws = std::make_shared<WorkerStats>();
      WorkerStats* raw = ws.get();
      {
        std::lock_guard<std::mutex> lk(workers_mu);
        registered_workers.push_back(std::move(ws));
      }
      slot = raw;
    }
    return *slot;
  }

  std::vector<std::shared_ptr<WorkerStats>> CopyRegisteredWorkers() const {
    std::lock_guard<std::mutex> lk(workers_mu);
    return registered_workers;
  }
};

NodeMetrics::NodeMetrics(std::string stage_id, std::string stage_type, MetricsMode mode)
    : impl_(std::make_unique<Impl>(std::move(stage_id), std::move(stage_type), mode)) {}

NodeMetrics::~NodeMetrics() = default;

MetricsMode NodeMetrics::mode() const noexcept {
  return impl_->mode.load(std::memory_order_relaxed);
}

void NodeMetrics::set_mode(MetricsMode mode) noexcept {
  impl_->mode.store(mode, std::memory_order_relaxed);
}

void NodeMetrics::RecordCall(std::uint64_t rows_in,
                             std::uint64_t rows_out,
                             std::uint64_t latency_ns,
                             bool ok) noexcept {
  if (impl_->mode.load(std::memory_order_relaxed) == MetricsMode::kOff) {
    return;
  }
  auto& ws = impl_->LocalWorker();
  ws.frames_in.fetch_add(1U, std::memory_order_relaxed);
  if (ok) {
    ws.frames_out.fetch_add(1U, std::memory_order_relaxed);
  } else {
    ws.errors.fetch_add(1U, std::memory_order_relaxed);
  }
  ws.rows_in.fetch_add(rows_in, std::memory_order_relaxed);
  ws.rows_out.fetch_add(rows_out, std::memory_order_relaxed);
  ws.latency_ns_sum.fetch_add(latency_ns, std::memory_order_relaxed);

  std::uint64_t prev_max = ws.latency_ns_max.load(std::memory_order_relaxed);
  while (latency_ns > prev_max &&
         !ws.latency_ns_max.compare_exchange_weak(prev_max, latency_ns,
                                                  std::memory_order_relaxed)) {
  }
  const double sample_ns = (latency_ns == 0U) ? 0.5 : static_cast<double>(latency_ns);
  std::lock_guard<std::mutex> lock(ws.hist_mu);
  ws.latency_hist(sample_ns);
}

void NodeMetrics::RecordFlush(std::uint64_t frames_out,
                              std::uint64_t rows_out,
                              std::uint64_t latency_ns,
                              bool ok) noexcept {
  if (impl_->mode.load(std::memory_order_relaxed) == MetricsMode::kOff) {
    return;
  }
  auto& ws = impl_->LocalWorker();
  if (ok) {
    ws.frames_out.fetch_add(frames_out, std::memory_order_relaxed);
  } else {
    ws.errors.fetch_add(1U, std::memory_order_relaxed);
  }
  ws.rows_out.fetch_add(rows_out, std::memory_order_relaxed);
  ws.flush_calls.fetch_add(1U, std::memory_order_relaxed);
  ws.flush_latency_ns_sum.fetch_add(latency_ns, std::memory_order_relaxed);

  std::uint64_t prev_max = ws.flush_latency_ns_max.load(std::memory_order_relaxed);
  while (latency_ns > prev_max &&
         !ws.flush_latency_ns_max.compare_exchange_weak(prev_max, latency_ns,
                                                        std::memory_order_relaxed)) {
  }
}

void NodeMetrics::ObservePhysics(std::string_view hist_name,
                                 double value,
                                 double min_val,
                                 double max_val,
                                 std::size_t n_bins) {
  ObservePhysicsBatch(hist_name, &value, 1U, min_val, max_val, n_bins);
}

namespace {

template <typename SampleT>
void ObservePhysicsBatchImpl(WorkerStats& ws,
                             std::string_view hist_name,
                             const SampleT* values,
                             std::size_t count,
                             double min_val,
                             double max_val,
                             std::size_t n_bins) {
  const std::size_t safe_bins = std::max<std::size_t>(1U, n_bins);
  std::lock_guard<std::mutex> lock(ws.hist_mu);
  const std::string key(hist_name);
  auto it = ws.hists.find(key);
  if (it == ws.hists.end()) {
    WorkerPhysicsHistEntry entry{min_val, max_val, safe_bins,
                                 MakePhysicsHist1D(safe_bins, min_val, max_val)};
    it = ws.hists.emplace(key, std::move(entry)).first;
  }
  auto& h = it->second.hist;
  for (std::size_t i = 0U; i < count; ++i) {
    const double v = static_cast<double>(values[i]);
    if (std::isfinite(v)) {
      h(v);
    }
  }
}

}  // namespace

void NodeMetrics::ObservePhysicsBatch(std::string_view hist_name,
                                      const double* values,
                                      std::size_t count,
                                      double min_val,
                                      double max_val,
                                      std::size_t n_bins) {
  if (values == nullptr || count == 0U ||
      impl_->mode.load(std::memory_order_relaxed) != MetricsMode::kPhysicsHist) {
    return;
  }
  ObservePhysicsBatchImpl(impl_->LocalWorker(), hist_name, values, count, min_val, max_val,
                          n_bins);
}

void NodeMetrics::ObservePhysicsBatch(std::string_view hist_name,
                                      const float* values,
                                      std::size_t count,
                                      double min_val,
                                      double max_val,
                                      std::size_t n_bins) {
  if (values == nullptr || count == 0U ||
      impl_->mode.load(std::memory_order_relaxed) != MetricsMode::kPhysicsHist) {
    return;
  }
  ObservePhysicsBatchImpl(impl_->LocalWorker(), hist_name, values, count, min_val, max_val,
                          n_bins);
}

void NodeMetrics::SetOutputColumns(std::vector<std::pair<std::string, std::string>> cols) {
  impl_->output_col_defs = std::move(cols);
}

void NodeMetrics::RecordOutputColumnRows(std::size_t col_idx, std::uint64_t rows) noexcept {
  if (impl_->mode.load(std::memory_order_relaxed) == MetricsMode::kOff ||
      col_idx >= kMaxTrackedOutputCols) {
    return;
  }
  auto& ws = impl_->LocalWorker();
  ws.output_col_rows[col_idx].fetch_add(rows, std::memory_order_relaxed);
}

void NodeMetrics::UpdateTapCounters(std::uint64_t received,
                                    std::uint64_t delivered,
                                    std::uint64_t dropped) noexcept {
  impl_->tap_received.store(received, std::memory_order_relaxed);
  impl_->tap_delivered.store(delivered, std::memory_order_relaxed);
  impl_->tap_dropped.store(dropped, std::memory_order_relaxed);
}

void NodeMetrics::SetCustomGauge(std::string_view name, double value) {
  std::lock_guard<std::mutex> lock(impl_->gauge_mu);
  impl_->custom_gauges[std::string(name)] = value;
}

void NodeMetrics::AddCustomGauge(std::string_view name, double delta) {
  std::lock_guard<std::mutex> lock(impl_->gauge_mu);
  impl_->custom_gauges[std::string(name)] += delta;
}

StageMetricsSnapshot NodeMetrics::Snapshot() const {
  StageMetricsSnapshot snap;
  snap.stage_id = impl_->stage_id;
  snap.stage_type = impl_->stage_type;
  snap.mode = impl_->mode.load(std::memory_order_relaxed);
  snap.tap_received = impl_->tap_received.load(std::memory_order_relaxed);
  snap.tap_delivered = impl_->tap_delivered.load(std::memory_order_relaxed);
  snap.tap_dropped = impl_->tap_dropped.load(std::memory_order_relaxed);

  const std::size_t tracked_cols =
      std::min(impl_->output_col_defs.size(), kMaxTrackedOutputCols);
  snap.output_columns.reserve(tracked_cols);
  for (std::size_t c = 0; c < tracked_cols; ++c) {
    ColumnRowMetric cm;
    cm.tag = impl_->output_col_defs[c].first;
    cm.type_name = impl_->output_col_defs[c].second;
    snap.output_columns.push_back(std::move(cm));
  }

  LatencyHist merged_lat = MakeLatencyHist();
  std::unordered_map<std::string, WorkerPhysicsHistEntry> merged_hists;

  const auto workers = impl_->CopyRegisteredWorkers();
  for (const auto& ws_ptr : workers) {
    auto& ws = *ws_ptr;
    snap.frames_in += ws.frames_in.load(std::memory_order_relaxed);
    snap.frames_out += ws.frames_out.load(std::memory_order_relaxed);
    snap.rows_in += ws.rows_in.load(std::memory_order_relaxed);
    snap.rows_out += ws.rows_out.load(std::memory_order_relaxed);
    snap.errors += ws.errors.load(std::memory_order_relaxed);
    snap.latency_ns_sum += ws.latency_ns_sum.load(std::memory_order_relaxed);
    snap.latency_ns_max =
        std::max(snap.latency_ns_max, ws.latency_ns_max.load(std::memory_order_relaxed));
    snap.flush_calls += ws.flush_calls.load(std::memory_order_relaxed);
    snap.flush_latency_ns_sum += ws.flush_latency_ns_sum.load(std::memory_order_relaxed);
    snap.flush_latency_ns_max = std::max(
        snap.flush_latency_ns_max, ws.flush_latency_ns_max.load(std::memory_order_relaxed));
    for (std::size_t c = 0U; c < tracked_cols; ++c) {
      snap.output_columns[c].rows += ws.output_col_rows[c].load(std::memory_order_relaxed);
    }

    std::lock_guard<std::mutex> lock(ws.hist_mu);
    merged_lat += ws.latency_hist;
    for (const auto& kv : ws.hists) {
      auto it = merged_hists.find(kv.first);
      if (it == merged_hists.end()) {
        merged_hists.emplace(kv.first, kv.second);
      } else if (it->second.n_bins == kv.second.n_bins &&
                 it->second.min_val == kv.second.min_val &&
                 it->second.max_val == kv.second.max_val) {
        it->second.hist += kv.second.hist;
      }
    }
  }

  // Project unified 2560-bin Boost.Histogram onto 40-bin log2 summary + exact quantiles.
  snap.latency_log2_ns_bins[0] += merged_lat.at(-1);
  for (std::size_t i = 0U; i < kLatencyHistBins; ++i) {
    const std::size_t oct = std::min<std::size_t>(kLatencyLog2Bins - 1U, i / kSubBinsPerOctave);
    snap.latency_log2_ns_bins[oct] += merged_lat.at(static_cast<int>(i));
  }
  snap.latency_log2_ns_bins[kLatencyLog2Bins - 1U] +=
      merged_lat.at(static_cast<int>(kLatencyHistBins));

  snap.p50_exec_us = QuantileFromLatencyHistUs(merged_lat, 0.50, snap.latency_ns_max);
  snap.p95_exec_us = QuantileFromLatencyHistUs(merged_lat, 0.95, snap.latency_ns_max);
  snap.p99_exec_us = QuantileFromLatencyHistUs(merged_lat, 0.99, snap.latency_ns_max);

  {
    std::lock_guard<std::mutex> lock(impl_->gauge_mu);
    snap.custom_gauges.reserve(impl_->custom_gauges.size());
    for (const auto& kv : impl_->custom_gauges) {
      snap.custom_gauges.push_back(CustomGaugeMetric{kv.first, kv.second});
    }
    std::sort(snap.custom_gauges.begin(), snap.custom_gauges.end(),
              [](const CustomGaugeMetric& a, const CustomGaugeMetric& b) {
                return a.name < b.name;
              });
  }

  snap.physics_hists.reserve(merged_hists.size());
  for (const auto& kv : merged_hists) {
    const auto& src = kv.second;
    Histogram1D out;
    out.name = kv.first;
    out.min_val = src.min_val;
    out.max_val = src.max_val;
    out.bins.resize(src.n_bins, 0U);
    out.underflow = src.hist.at(-1);
    out.overflow = src.hist.at(static_cast<int>(src.n_bins));
    std::uint64_t sum_bins = 0U;
    for (std::size_t b = 0U; b < src.n_bins; ++b) {
      const std::uint64_t c = src.hist.at(static_cast<int>(b));
      out.bins[b] = c;
      sum_bins += c;
    }
    out.entries = sum_bins + out.underflow + out.overflow;
    snap.physics_hists.push_back(std::move(out));
  }
  std::sort(snap.physics_hists.begin(), snap.physics_hists.end(),
            [](const Histogram1D& a, const Histogram1D& b) { return a.name < b.name; });
  return snap;
}

double NodeMetrics::PercentileExecUs(double quantile) const {
  LatencyHist merged_lat = MakeLatencyHist();
  std::uint64_t max_ns = 0U;
  const auto workers = impl_->CopyRegisteredWorkers();
  for (const auto& ws_ptr : workers) {
    auto& ws = *ws_ptr;
    max_ns = std::max(max_ns, ws.latency_ns_max.load(std::memory_order_relaxed));
    std::lock_guard<std::mutex> lock(ws.hist_mu);
    merged_lat += ws.latency_hist;
  }
  return QuantileFromLatencyHistUs(merged_lat, quantile, max_ns);
}

}  // namespace muon::pipeline
