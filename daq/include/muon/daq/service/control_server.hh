#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "muon/daq/core/device_state_machine.hh"

#ifndef MUON_CORE_GIT_SHA
#define MUON_CORE_GIT_SHA "dev0000"
#endif

namespace muon::daq {

struct ControlServerConfig {
  std::string bind_host{"127.0.0.1"};
  int port{8080};
  int worker_threads{2};
  std::string instance_id{"muon-daqd-0"};
  std::string target_id{"fx3/gen1"};
  std::string core_git_sha{MUON_CORE_GIT_SHA};
  // Optional Bearer / X-Muon-Auth-Token required on mutating POST control routes (P1-8).
  // Mandatory when bind_host is non-loopback.
  std::string auth_token{};
};

struct ControlMetricsSnapshot {
  std::uint64_t valid_frames{0};
  std::uint64_t dropped_frames{0};
  std::uint64_t crc_errors{0};
  std::uint64_t bytes_recorded{0};
  std::uint64_t slab_active_slots{0};
  std::uint64_t tap_published_chunks{0};
  std::uint64_t tap_dropped_chunks{0};
};

// Lightweight optional control lease state (daq:ADR-011; policy-free monotonic TTL).
struct ControlLeaseStatus {
  bool active{false};
  std::string owner{};
  std::string lease_id{};
  std::uint64_t remaining_seconds{0};
};

// Boundary interface for the embedded HTTP/WS/SSE/OpenMetrics DAQ control plane
// (core/contracts/science/api/{openapi.yaml,asyncapi.yaml}, daq:ADR-010).
// P1: LibhvControlServer (libhv v1.3.4); P2: Boost.Beast + Asio; P3: uWebSockets / CivetWeb v1.16.
class IControlServer {
 public:
  virtual ~IControlServer() = default;
  virtual bool Start() = 0;
  virtual void Stop() noexcept = 0;

  // Broadcasts the latest DaqStatus as a CNCF CloudEvents 1.0 envelope to all connected
  // WebSocket (/ws/v1/daq/status) and SSE (/api/v1/daq/events/status) subscribers.
  virtual void PublishStatusUpdate() = 0;
  virtual void UpdateMetrics(const ControlMetricsSnapshot& metrics) = 0;
  // Sets the active or most recent RunManifest JSON served on GET /api/v1/daq/runs/current
  // (empty string clears it back to RFC 9457 404 NO_ACTIVE_RUN).
  virtual void SetCurrentRunManifest(std::string /*manifest_json*/) {}

  [[nodiscard]] virtual ControlLeaseStatus lease_status() const { return {}; }
  [[nodiscard]] virtual int bound_port() const noexcept = 0;
};

struct CommandHookResult {
  TransitionResult transition{};
  bool invalid_parameters{false};
  std::string error_code{};
  std::string error_detail{};
};

class LibhvControlServer final : public IControlServer {
 public:
  using CommandCallback = std::function<CommandHookResult(
      Event command,
      const std::string& request_id,
      const std::string& parameters_json)>;

  LibhvControlServer(ControlServerConfig config,
                     DeviceStateMachine& fsm,
                     CommandCallback command_hook = {});
  ~LibhvControlServer() override;

  LibhvControlServer(const LibhvControlServer&) = delete;
  LibhvControlServer& operator=(const LibhvControlServer&) = delete;

  bool Start() override;
  void Stop() noexcept override;
  void PublishStatusUpdate() override;
  void UpdateMetrics(const ControlMetricsSnapshot& metrics) override;
  void SetCurrentRunManifest(std::string manifest_json) override;
  [[nodiscard]] ControlLeaseStatus lease_status() const override;
  [[nodiscard]] int bound_port() const noexcept override;

 private:
  struct Impl;
  ControlServerConfig config_;
  std::unique_ptr<Impl> impl_;
};

}  // namespace muon::daq
