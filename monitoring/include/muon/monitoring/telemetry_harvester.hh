#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "muon/conditions/conditions_store.hh"
#include "muon/daq/buffer/monotonic_event_signal.hh"
#include "muon/monitoring/dqm_analyzer.hh"
#include "muon/monitoring/dqm_server.hh"

namespace muon::monitoring {

// Pluggable cold telemetry fan-out sink (core:ADR-003).
class ITelemetrySink {
 public:
  virtual ~ITelemetrySink() = default;

  virtual void OnDqmSnapshot(const DqmStatusSnapshot& status,
                             const std::vector<PlaneMetricsSnapshot>& planes,
                             const std::vector<ChipMetricsSnapshot>& chips) = 0;
  virtual void OnDqmEvent(const DqmCloudEvent& event) = 0;
  virtual void OnRegimeTransition(const RegimeTransition& transition) = 0;
  virtual void Flush() {}
};

struct SqliteDqmSinkConfig {
  std::string source_id{"muon-dqm-0"};
  std::string campaign_id{"default"};
  // Record one dqm_metrics_10s row every N snapshot ticks (10 ticks = 10 s at 1 Hz).
  std::uint32_t snapshot_interval_ticks{10};
  // Flush batched dqm_metrics_10s rows to SQLite when buffered rows >= metrics_batch_size.
  std::size_t metrics_batch_size{1};
};

// Persists batched 10 s DQM metrics, DQM alerts, and regime intervals into IConditionsStore.
class SqliteDqmSink final : public ITelemetrySink {
 public:
  SqliteDqmSink(muon::conditions::IConditionsStore* store, SqliteDqmSinkConfig config = {});
  ~SqliteDqmSink() override;

  void OnDqmSnapshot(const DqmStatusSnapshot& status,
                     const std::vector<PlaneMetricsSnapshot>& planes,
                     const std::vector<ChipMetricsSnapshot>& chips) override;
  void OnDqmEvent(const DqmCloudEvent& event) override;
  void OnRegimeTransition(const RegimeTransition& transition) override;
  void Flush() override;

  [[nodiscard]] std::uint64_t metrics_written() const noexcept;
  [[nodiscard]] std::uint64_t alerts_written() const noexcept;
  [[nodiscard]] std::uint64_t regime_intervals_written() const noexcept;
  [[nodiscard]] std::uint64_t write_errors() const noexcept;

 private:
  void FlushMetricsLocked();

  muon::conditions::IConditionsStore* store_{nullptr};
  SqliteDqmSinkConfig config_{};
  mutable std::mutex mu_;
  std::uint64_t snapshot_ticks_{0};
  std::int64_t last_metric_ts_ns_{0};
  std::vector<muon::conditions::DqmMetric10sRecord> pending_metrics_{};
  std::atomic<std::uint64_t> metrics_written_{0};
  std::atomic<std::uint64_t> alerts_written_{0};
  std::atomic<std::uint64_t> regime_intervals_written_{0};
  std::atomic<std::uint64_t> write_errors_{0};
};

// Forwards DQM CloudEvents to any transport-agnostic IDqmServer (e.g. LibhvDqmServer SSE).
class ServerEventSink final : public ITelemetrySink {
 public:
  explicit ServerEventSink(IDqmServer* server) noexcept : server_(server) {}

  void OnDqmSnapshot(const DqmStatusSnapshot&,
                     const std::vector<PlaneMetricsSnapshot>&,
                     const std::vector<ChipMetricsSnapshot>&) override {}
  void OnDqmEvent(const DqmCloudEvent& event) override;
  void OnRegimeTransition(const RegimeTransition&) override {}

 private:
  IDqmServer* server_{nullptr};
};

struct TelemetryHarvesterConfig {
  std::chrono::milliseconds poll_interval{std::chrono::milliseconds(1000)};
};

// Cold 1 Hz TelemetryHarvester thread (monotonic wake, clean shutdown) polling DqmAnalyzer
// and fanning out snapshots, CloudEvents, and regime intervals to registered ITelemetrySinks.
class TelemetryHarvester {
 public:
  TelemetryHarvester(DqmAnalyzer& analyzer, TelemetryHarvesterConfig config = {});
  ~TelemetryHarvester();

  TelemetryHarvester(const TelemetryHarvester&) = delete;
  TelemetryHarvester& operator=(const TelemetryHarvester&) = delete;

  void AddSink(std::shared_ptr<ITelemetrySink> sink);

  [[nodiscard]] bool Start();
  void Stop() noexcept;
  [[nodiscard]] bool running() const noexcept;

  // Executes one synchronous drain + optional snapshot cycle (useful for replay finalization/tests).
  void PollOnce(bool emit_snapshot = true);

 private:
  void RunLoop();
  void DispatchPending(bool emit_snapshot);

  DqmAnalyzer& analyzer_;
  TelemetryHarvesterConfig config_{};
  mutable std::mutex sinks_mu_;
  std::vector<std::shared_ptr<ITelemetrySink>> sinks_{};
  muon::daq::MonotonicEventSignal wake_signal_{};
  std::atomic<bool> running_{false};
  std::atomic<bool> stop_requested_{false};
  std::thread worker_{};
};

}  // namespace muon::monitoring
