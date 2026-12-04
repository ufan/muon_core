#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace muon::monitoring {

// Microphonics / tunnel mechanical vibration regime state (ADR-017).
enum class MicrophonicsRegime : std::uint8_t {
  kQuiet = 0,
  kExcavating = 1,
};

[[nodiscard]] inline const char* ToString(MicrophonicsRegime regime) noexcept {
  switch (regime) {
    case MicrophonicsRegime::kQuiet:
      return "QUIET";
    case MicrophonicsRegime::kExcavating:
      return "EXCAVATING";
  }
  return "QUIET";
}

// Optional external IMU / vibration / TBM PLC telemetry hint (POST /api/v1/dqm/external-telemetry).
struct ExternalTelemetryHint {
  bool tbm_excavating{false};
  double vibration_rms_g{0.0};
  std::string source{"external"};
  std::int64_t received_utc_ns{0};
};

// Candidate stuck/hot strip flagged during QUIET regime (never during EXCAVATING).
struct HotStripCandidate {
  std::uint8_t adm{0};
  std::uint8_t chip{0};
  std::uint8_t ch{0};  // 0..127 matching muon::conditions::ChannelAddress
  std::int8_t layer{-1};
  char axis{'-'};
  std::int16_t strip{-1};
  double occupancy{0.0};
  double hold_seconds{0.0};
};

// Summary of an active or latched DQM alarm for status snapshots.
struct DqmAlertSummary {
  std::string alarm_type{};
  std::string severity{"warning"};  // "info" | "warning" | "critical"
  std::string message{};
  std::int64_t ts_utc_ns{0};
  std::string detail_json{"{}"};
};

// Transport-agnostic CNCF CloudEvents 1.0 DTO for DQM SSE / future gRPC event streams.
struct DqmCloudEvent {
  std::uint64_t seq{0};
  std::string id{};
  std::string source{};
  std::string type{};  // muon.dqm.{regime.changed,hot_strip.detected,rate.anomaly,chip.drift,seu.mismatch}
  std::string subject{};
  std::string time_iso8601{};
  std::int64_t ts_utc_ns{0};
  std::string severity{"info"};  // "info" | "warning" | "critical"
  std::string data_json{"{}"};   // Valid JSON object text
};

// Recorded microphonics regime interval transition for IConditionsStore persistence.
struct RegimeTransition {
  std::string campaign_id{};
  MicrophonicsRegime from_regime{MicrophonicsRegime::kQuiet};
  MicrophonicsRegime to_regime{MicrophonicsRegime::kQuiet};
  std::int64_t start_utc_ns{0};
  std::optional<std::int64_t> end_utc_ns{};
  std::string source{"detector"};
};

// Transport-agnostic DQM overall status snapshot (GET /api/v1/dqm/status).
struct DqmStatusSnapshot {
  std::string instance_id{"muon-dqm-0"};
  std::string mode{"live"};      // "live" | "replay"
  std::string health{"ok"};      // "ok" | "degraded" | "fault"
  std::int64_t observed_utc_ns{0};
  std::uint64_t observed_mono_ns{0};

  MicrophonicsRegime regime{MicrophonicsRegime::kQuiet};
  std::int64_t regime_since_utc_ns{0};
  std::string regime_source{"detector"};

  // Scope::kDaq
  std::uint64_t frames{0};
  std::uint64_t valid_frames{0};
  std::uint64_t invalid_frames{0};
  std::uint64_t bytes{0};
  std::uint64_t crc_errors{0};
  std::uint64_t sync_mismatches{0};
  std::uint64_t index_gaps{0};
  std::uint64_t dropped_chunks{0};

  // Scope::kEvent
  std::uint64_t triggers{0};
  std::uint64_t coincidence_0p{0};
  std::uint64_t coincidence_1p{0};
  std::uint64_t coincidence_2p{0};
  std::uint64_t coincidence_3p{0};
  double trigger_rate_1s_hz{0.0};
  double trigger_rate_10s_hz{0.0};
  double baseline_rate_quiet_hz{0.0};
  double baseline_rate_excavating_hz{0.0};
  std::uint64_t burst_count{0};
  std::uint64_t coherent_burst_count{0};

  // External telemetry state
  bool has_external_telemetry{false};
  ExternalTelemetryHint last_external_telemetry{};

  // Active findings
  std::vector<HotStripCandidate> hot_strips{};
  std::vector<DqmAlertSummary> active_alerts{};
  std::uint64_t total_alerts_emitted{0};
};

// Per-plane (layer, axis) metrics snapshot (GET /api/v1/dqm/planes).
struct PlaneMetricsSnapshot {
  std::int8_t layer{0};
  char axis{'X'};
  std::uint32_t mapped_strips{0};
  std::uint64_t hits{0};
  std::uint64_t triggers_seen{0};
  double occupancy{0.0};
  double strip_multiplicity_mean{0.0};
  double strip_multiplicity_std{0.0};
  double strip_multiplicity_max{0.0};
  std::uint64_t coherent_burst_count{0};
  std::uint32_t hot_strip_count{0};
};

// Per-chip (adm, chip) metrics snapshot (GET /api/v1/dqm/chips).
struct ChipMetricsSnapshot {
  std::uint8_t adm{0};
  std::uint8_t chip{0};
  std::uint64_t frames{0};
  std::uint64_t hits{0};
  std::uint64_t underflow_hits{0};
  std::uint64_t error_frames{0};
  std::uint64_t temp_count{0};
  double temp_mean{0.0};
  double temp_std{0.0};
  std::uint64_t vt_count{0};
  double vt_mean{0.0};
  double vt_std{0.0};
  std::uint8_t last_sr_raw{0};
  std::uint32_t last_cr0_raw{0};
  std::uint32_t last_cr1_raw{0};
  std::uint64_t seu_cr0_mismatches{0};
  std::uint64_t seu_cr1_mismatches{0};
  bool drift_flagged{false};
};

struct DqmServerConfig {
  std::string bind_host{"127.0.0.1"};
  int port{8081};
  int worker_threads{2};
  std::string instance_id{"muon-dqm-0"};
  std::string core_git_sha{"dev0000"};
};

// Pure C++17 callback table decoupling transport implementations (libhv HTTP/SSE today,
// future gRPC server tomorrow) from DqmAnalyzer and TelemetryHarvester (ADR-016, ADR-017).
struct DqmServerCallbacks {
  std::function<DqmStatusSnapshot()> get_status;
  std::function<std::vector<PlaneMetricsSnapshot>()> get_planes;
  std::function<std::vector<ChipMetricsSnapshot>()> get_chips;
  std::function<std::string()> render_openmetrics;
  std::function<void(const ExternalTelemetryHint&)> on_external_telemetry;
};

// Strictly read-only DQM server boundary (ADR-015, ADR-017). Never commands DAQ or other domains.
class IDqmServer {
 public:
  virtual ~IDqmServer() = default;
  [[nodiscard]] virtual bool Start() = 0;
  virtual void Stop() noexcept = 0;
  virtual void PublishEvent(const DqmCloudEvent& event) = 0;
  [[nodiscard]] virtual int bound_port() const noexcept = 0;
};

// Embedded HTTP/SSE/OpenMetrics implementation backed by libhv (all <hv/...> strictly private).
class LibhvDqmServer final : public IDqmServer {
 public:
  LibhvDqmServer(DqmServerConfig config, DqmServerCallbacks callbacks);
  ~LibhvDqmServer() override;

  LibhvDqmServer(const LibhvDqmServer&) = delete;
  LibhvDqmServer& operator=(const LibhvDqmServer&) = delete;

  [[nodiscard]] bool Start() override;
  void Stop() noexcept override;
  void PublishEvent(const DqmCloudEvent& event) override;
  [[nodiscard]] int bound_port() const noexcept override;

 private:
  struct Impl;
  DqmServerConfig config_;
  std::unique_ptr<Impl> impl_;
};

}  // namespace muon::monitoring
