#include "muon/pipeline/node_metrics.hh"

#include <hdr/hdr_histogram.h>
#include <tbb/enumerable_thread_specific.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>
#include <unordered_map>

namespace muon::pipeline {
namespace {

std::size_t Log2Bin(std::uint64_t val) noexcept {
  if (val == 0U) {
    return 0U;
  }
  std::size_t b = 0U;
  while (val > 1U && b + 1U < kLatencyLog2Bins) {
    val >>= 1U;
    ++b;
  }
  return b;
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
  const double clamped_q = std::clamp(quantile, 0.0, 1.0);
  std::uint64_t target = 1U;
  if (clamped_q > 0.0) {
    const double raw = std::ceil(clamped_q * static_cast<double>(total) - 1e-12);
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
  if (bins.empty()) {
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
  std::array<std::atomic<std::uint64_t>, kLatencyLog2Bins> latency_bins{};
  std::array<std::atomic<std::uint64_t>, kMaxTrackedOutputCols> output_col_rows{};
  hdr_histogram* hdr{nullptr};
  std::mutex hist_mu;
  std::unordered_map<std::string, Histogram1D> hists;

  WorkerStats() {
    for (auto& b : latency_bins) {
      b.store(0U, std::memory_order_relaxed);
    }
    for (auto& c : output_col_rows) {
      c.store(0U, std::memory_order_relaxed);
    }
    if (::hdr_init(1LL, 1000000000000LL, 3, &hdr) != 0) {
      hdr = nullptr;
    }
  }

  ~WorkerStats() {
    if (hdr != nullptr) {
      ::hdr_close(hdr);
      hdr = nullptr;
    }
  }
};

struct NodeMetrics::Impl {
  std::string stage_id;
  std::string stage_type;
  std::atomic<MetricsMode> mode{MetricsMode::kBasic};
  mutable tbb::enumerable_thread_specific<WorkerStats> workers;
  std::vector<std::pair<std::string, std::string>> output_col_defs{};
  std::atomic<std::uint64_t> tap_received{0};
  std::atomic<std::uint64_t> tap_delivered{0};
  std::atomic<std::uint64_t> tap_dropped{0};
  mutable std::mutex gauge_mu;
  std::unordered_map<std::string, double> custom_gauges{};

  Impl(std::string id, std::string type, MetricsMode m)
      : stage_id(std::move(id)), stage_type(std::move(type)), mode(m) {}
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
  auto& ws = impl_->workers.local();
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
  ws.latency_bins[Log2Bin(latency_ns)].fetch_add(1U, std::memory_order_relaxed);
  if (ws.hdr != nullptr) {
    const std::int64_t clamped_ns = std::clamp<std::int64_t>(
        static_cast<std::int64_t>(latency_ns), 1LL, 1000000000000LL);
    ::hdr_record_value_atomic(ws.hdr, clamped_ns);
  }
}

void NodeMetrics::RecordFlush(std::uint64_t frames_out,
                              std::uint64_t rows_out,
                              std::uint64_t latency_ns,
                              bool ok) noexcept {
  if (impl_->mode.load(std::memory_order_relaxed) == MetricsMode::kOff) {
    return;
  }
  auto& ws = impl_->workers.local();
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
  if (impl_->mode.load(std::memory_order_relaxed) != MetricsMode::kPhysicsHist) {
    return;
  }
  auto& ws = impl_->workers.local();
  std::lock_guard<std::mutex> lock(ws.hist_mu);
  const std::string key(hist_name);
  auto it = ws.hists.find(key);
  if (it == ws.hists.end()) {
    Histogram1D h;
    h.name = key;
    h.min_val = min_val;
    h.max_val = max_val;
    h.bins.assign((n_bins == 0U) ? 1U : n_bins, 0U);
    it = ws.hists.emplace(key, std::move(h)).first;
  }
  it->second.Fill(value);
}

void NodeMetrics::SetOutputColumns(std::vector<std::pair<std::string, std::string>> cols) {
  impl_->output_col_defs = std::move(cols);
}

void NodeMetrics::RecordOutputColumnRows(std::size_t col_idx, std::uint64_t rows) noexcept {
  if (impl_->mode.load(std::memory_order_relaxed) == MetricsMode::kOff ||
      col_idx >= kMaxTrackedOutputCols) {
    return;
  }
  auto& ws = impl_->workers.local();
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

  hdr_histogram* merged_hdr = nullptr;
  if (::hdr_init(1LL, 1000000000000LL, 3, &merged_hdr) != 0) {
    merged_hdr = nullptr;
  }

  std::unordered_map<std::string, Histogram1D> merged_hists;
  for (auto& ws : impl_->workers) {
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
    for (std::size_t i = 0U; i < kLatencyLog2Bins; ++i) {
      snap.latency_log2_ns_bins[i] += ws.latency_bins[i].load(std::memory_order_relaxed);
    }
    if (merged_hdr != nullptr && ws.hdr != nullptr) {
      (void)::hdr_add(merged_hdr, ws.hdr);
    }
    for (std::size_t c = 0U; c < tracked_cols; ++c) {
      snap.output_columns[c].rows += ws.output_col_rows[c].load(std::memory_order_relaxed);
    }

    std::lock_guard<std::mutex> lock(ws.hist_mu);
    for (const auto& kv : ws.hists) {
      auto& dst = merged_hists[kv.first];
      if (dst.bins.empty()) {
        dst = kv.second;
      } else if (dst.bins.size() == kv.second.bins.size()) {
        dst.underflow += kv.second.underflow;
        dst.overflow += kv.second.overflow;
        dst.entries += kv.second.entries;
        for (std::size_t i = 0; i < dst.bins.size(); ++i) {
          dst.bins[i] += kv.second.bins[i];
        }
      }
    }
  }

  if (merged_hdr != nullptr) {
    if (merged_hdr->total_count > 0) {
      snap.p50_exec_us =
          static_cast<double>(::hdr_value_at_percentile(merged_hdr, 50.0)) / 1000.0;
      snap.p95_exec_us =
          static_cast<double>(::hdr_value_at_percentile(merged_hdr, 95.0)) / 1000.0;
      snap.p99_exec_us =
          static_cast<double>(::hdr_value_at_percentile(merged_hdr, 99.0)) / 1000.0;
    }
    ::hdr_close(merged_hdr);
  }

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
  for (auto& kv : merged_hists) {
    snap.physics_hists.push_back(std::move(kv.second));
  }
  std::sort(snap.physics_hists.begin(), snap.physics_hists.end(),
            [](const Histogram1D& a, const Histogram1D& b) { return a.name < b.name; });
  return snap;
}

double NodeMetrics::PercentileExecUs(double quantile) const {
  return Snapshot().PercentileExecUs(quantile);
}

}  // namespace muon::pipeline
