#include "muon/monitoring/telemetry_harvester.hh"

#include <algorithm>
#include <chrono>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace muon::monitoring {

namespace {

using json = nlohmann::json;

}  // namespace

SqliteDqmSink::SqliteDqmSink(muon::conditions::IConditionsStore* store,
                             SqliteDqmSinkConfig config)
    : store_(store), config_(std::move(config)) {
  if (config_.snapshot_interval_ticks == 0U) {
    config_.snapshot_interval_ticks = 1U;
  }
  if (config_.metrics_batch_size == 0U) {
    config_.metrics_batch_size = 1U;
  }
}

SqliteDqmSink::~SqliteDqmSink() { Flush(); }

void SqliteDqmSink::OnDqmSnapshot(const DqmStatusSnapshot& status,
                                  const std::vector<PlaneMetricsSnapshot>& planes,
                                  const std::vector<ChipMetricsSnapshot>& chips) {
  if (store_ == nullptr || !store_->IsOpen()) {
    return;
  }

  std::lock_guard<std::mutex> lock(mu_);
  ++snapshot_ticks_;
  if (snapshot_ticks_ < config_.snapshot_interval_ticks &&
      (snapshot_ticks_ % config_.snapshot_interval_ticks) != 0U) {
    return;
  }
  if ((snapshot_ticks_ % config_.snapshot_interval_ticks) != 0U) {
    return;
  }

  double temp_mean_max = 0.0;
  bool has_temp = false;
  double vt_mean_min = 0.0;
  bool has_vt = false;
  for (const auto& c : chips) {
    if (c.temp_count > 0U) {
      if (!has_temp || c.temp_mean > temp_mean_max) {
        temp_mean_max = c.temp_mean;
        has_temp = true;
      }
    }
    if (c.vt_count > 0U) {
      if (!has_vt || c.vt_mean < vt_mean_min) {
        vt_mean_min = c.vt_mean;
        has_vt = true;
      }
    }
  }

  std::int64_t ts_ns = status.observed_utc_ns;
  if (ts_ns <= last_metric_ts_ns_) {
    ts_ns = last_metric_ts_ns_ + 1LL;
  }
  last_metric_ts_ns_ = ts_ns;

  const json summary = {
      {"frames", status.frames},
      {"valid_frames", status.valid_frames},
      {"crc_errors", status.crc_errors},
      {"index_gaps", status.index_gaps},
      {"triggers", status.triggers},
      {"coincidence_2p", status.coincidence_2p},
      {"coincidence_3p", status.coincidence_3p},
      {"coherent_burst_count", status.coherent_burst_count},
      {"plane_count", planes.size()},
      {"chip_count", chips.size()},
      {"hot_strip_count", status.hot_strips.size()},
      {"active_alert_count", status.active_alerts.size()},
      {"health", status.health},
  };

  muon::conditions::DqmMetric10sRecord rec{};
  rec.source_id = config_.source_id.empty() ? status.instance_id : config_.source_id;
  rec.ts_utc_ns = ts_ns;
  rec.trigger_rate_hz =
      (status.trigger_rate_10s_hz > 0.0) ? status.trigger_rate_10s_hz : status.trigger_rate_1s_hz;
  rec.burst_count = static_cast<std::int64_t>(status.burst_count + status.coherent_burst_count);
  rec.temp_mean_max = temp_mean_max;
  rec.vt_mean_min = vt_mean_min;
  rec.regime = ToString(status.regime);
  rec.summary_json = summary.dump();

  pending_metrics_.push_back(std::move(rec));
  if (pending_metrics_.size() >= config_.metrics_batch_size) {
    FlushMetricsLocked();
  }
}

void SqliteDqmSink::OnDqmEvent(const DqmCloudEvent& event) {
  if (store_ == nullptr || !store_->IsOpen()) {
    return;
  }

  muon::conditions::DqmAlertRecord alert{};
  alert.ts_utc_ns = event.ts_utc_ns;
  alert.severity = event.severity.empty() ? "info" : event.severity;
  alert.alarm_type = event.type;
  alert.detail_json = event.data_json.empty() ? "{}" : event.data_json;

  std::int64_t id_out = 0;
  std::string err;
  std::lock_guard<std::mutex> lock(mu_);
  if (store_->InsertDqmAlert(alert, id_out, err)) {
    alerts_written_.fetch_add(1U, std::memory_order_relaxed);
  } else {
    write_errors_.fetch_add(1U, std::memory_order_relaxed);
  }
}

void SqliteDqmSink::OnRegimeTransition(const RegimeTransition& transition) {
  if (store_ == nullptr || !store_->IsOpen()) {
    return;
  }

  muon::conditions::RegimeIntervalRecord rec{};
  rec.campaign_id =
      transition.campaign_id.empty() ? config_.campaign_id : transition.campaign_id;
  rec.regime = ToString(transition.to_regime);
  rec.start_utc_ns = transition.start_utc_ns;
  rec.end_utc_ns = transition.end_utc_ns;
  rec.source = transition.source.empty() ? "detector" : transition.source;

  std::int64_t id_out = 0;
  std::string err;
  std::lock_guard<std::mutex> lock(mu_);
  if (store_->RecordRegimeInterval(rec, id_out, err)) {
    regime_intervals_written_.fetch_add(1U, std::memory_order_relaxed);
  } else {
    write_errors_.fetch_add(1U, std::memory_order_relaxed);
  }
}

void SqliteDqmSink::Flush() {
  std::lock_guard<std::mutex> lock(mu_);
  FlushMetricsLocked();
}

void SqliteDqmSink::FlushMetricsLocked() {
  if (pending_metrics_.empty() || store_ == nullptr || !store_->IsOpen()) {
    return;
  }
  std::string err;
  if (store_->InsertDqmMetricsBatch(pending_metrics_, err)) {
    metrics_written_.fetch_add(pending_metrics_.size(), std::memory_order_relaxed);
    pending_metrics_.clear();
  } else {
    write_errors_.fetch_add(1U, std::memory_order_relaxed);
  }
}

std::uint64_t SqliteDqmSink::metrics_written() const noexcept {
  return metrics_written_.load(std::memory_order_relaxed);
}

std::uint64_t SqliteDqmSink::alerts_written() const noexcept {
  return alerts_written_.load(std::memory_order_relaxed);
}

std::uint64_t SqliteDqmSink::regime_intervals_written() const noexcept {
  return regime_intervals_written_.load(std::memory_order_relaxed);
}

std::uint64_t SqliteDqmSink::write_errors() const noexcept {
  return write_errors_.load(std::memory_order_relaxed);
}

void ServerEventSink::OnDqmEvent(const DqmCloudEvent& event) {
  if (server_ != nullptr) {
    server_->PublishEvent(event);
  }
}

TelemetryHarvester::TelemetryHarvester(DqmAnalyzer& analyzer, TelemetryHarvesterConfig config)
    : analyzer_(analyzer), config_(config) {
  if (config_.poll_interval.count() <= 0) {
    config_.poll_interval = std::chrono::milliseconds(1000);
  }
}

TelemetryHarvester::~TelemetryHarvester() { Stop(); }

void TelemetryHarvester::AddSink(std::shared_ptr<ITelemetrySink> sink) {
  if (!sink) {
    return;
  }
  std::lock_guard<std::mutex> lock(sinks_mu_);
  sinks_.push_back(std::move(sink));
}

bool TelemetryHarvester::Start() {
  if (running_.load(std::memory_order_acquire)) {
    return true;
  }
  stop_requested_.store(false, std::memory_order_release);
  analyzer_.SetWakeCallback([this]() { wake_signal_.Notify(); });
  running_.store(true, std::memory_order_release);
  worker_ = std::thread([this]() { RunLoop(); });
  return true;
}

void TelemetryHarvester::Stop() noexcept {
  if (!running_.exchange(false, std::memory_order_acq_rel)) {
    return;
  }
  stop_requested_.store(true, std::memory_order_release);
  analyzer_.SetWakeCallback({});
  wake_signal_.Notify();
  if (worker_.joinable()) {
    worker_.join();
  }
  // Final drain + flush so zero buffered records are lost on shutdown.
  DispatchPending(/*emit_snapshot=*/false);
  std::vector<std::shared_ptr<ITelemetrySink>> sinks_copy;
  {
    std::lock_guard<std::mutex> lock(sinks_mu_);
    sinks_copy = sinks_;
  }
  for (const auto& sink : sinks_copy) {
    sink->Flush();
  }
}

bool TelemetryHarvester::running() const noexcept {
  return running_.load(std::memory_order_acquire);
}

void TelemetryHarvester::PollOnce(bool emit_snapshot) {
  DispatchPending(emit_snapshot);
  std::vector<std::shared_ptr<ITelemetrySink>> sinks_copy;
  {
    std::lock_guard<std::mutex> lock(sinks_mu_);
    sinks_copy = sinks_;
  }
  for (const auto& sink : sinks_copy) {
    sink->Flush();
  }
}

void TelemetryHarvester::DispatchPending(bool emit_snapshot) {
  std::vector<std::shared_ptr<ITelemetrySink>> sinks_copy;
  {
    std::lock_guard<std::mutex> lock(sinks_mu_);
    sinks_copy = sinks_;
  }
  if (sinks_copy.empty()) {
    (void)analyzer_.DrainPendingEvents();
    (void)analyzer_.DrainPendingRegimeTransitions();
    return;
  }

  const auto transitions = analyzer_.DrainPendingRegimeTransitions();
  for (const auto& tr : transitions) {
    for (const auto& sink : sinks_copy) {
      sink->OnRegimeTransition(tr);
    }
  }

  const auto events = analyzer_.DrainPendingEvents();
  for (const auto& ev : events) {
    for (const auto& sink : sinks_copy) {
      sink->OnDqmEvent(ev);
    }
  }

  if (emit_snapshot) {
    const DqmStatusSnapshot status = analyzer_.BuildStatusSnapshot();
    const auto planes = analyzer_.BuildPlaneSnapshots();
    const auto chips = analyzer_.BuildChipSnapshots();
    for (const auto& sink : sinks_copy) {
      sink->OnDqmSnapshot(status, planes, chips);
    }
  }
}

void TelemetryHarvester::RunLoop() {
  auto next_snapshot = std::chrono::steady_clock::now() + config_.poll_interval;
  while (!stop_requested_.load(std::memory_order_acquire)) {
    const auto now = std::chrono::steady_clock::now();
    const bool due = (now >= next_snapshot);
    DispatchPending(due);
    if (due) {
      next_snapshot = now + config_.poll_interval;
    }

    const auto after = std::chrono::steady_clock::now();
    const auto rem = (next_snapshot > after)
                         ? std::chrono::duration_cast<std::chrono::milliseconds>(next_snapshot - after)
                         : std::chrono::milliseconds(1);
    (void)wake_signal_.WaitFor(rem, [this]() {
      return stop_requested_.load(std::memory_order_acquire);
    });
  }
}

}  // namespace muon::monitoring
