#pragma once

#include <optional>
#include <string_view>

#include "muon/daq/types/common.hh"

namespace muon::daq {

enum class LifecycleState {
  kDisconnected,
  kConnecting,
  kIdle,
  kChecking,
  kLinkReady,
  kConfiguring,
  kReady,
  kStarting,
  kAcquiring,
  kStopping,
  kFaultRecovery,
};

enum class Event {
  kConnectRequested,
  kConnectSucceeded,
  kConnectFailed,
  kDisconnectRequested,
  kCheckRequested,
  kConfigRequested,
  kStartRequested,
  kStopRequested,
  kStatusOk,
  kStatusError,
  kStatusTimeout,
  kStreamFault,
  kTransportLost,
  kRecoveryRetryExhausted,
};

struct StateSnapshot {
  LifecycleState lifecycle{LifecycleState::kDisconnected};
  Health health{Health::kOk};
  bool degraded{false};
  bool command_in_flight{false};
  std::optional<CommandContext> current_command;
};

struct TransitionResult {
  bool accepted{false};
  LifecycleState previous{LifecycleState::kDisconnected};
  LifecycleState next{LifecycleState::kDisconnected};
  Health health{Health::kOk};
  std::string action_summary;
};

class DeviceStateMachine {
 public:
  DeviceStateMachine() = default;

  [[nodiscard]] const StateSnapshot& snapshot() const noexcept { return snapshot_; }
  [[nodiscard]] TransitionResult Handle(Event event);
  void SetCurrentCommand(CommandContext command);
  void ClearCurrentCommand();
  void MarkDegraded(bool degraded) noexcept;

  static std::string_view ToString(LifecycleState state) noexcept;
  static std::string_view ToString(Event event) noexcept;

 private:
  StateSnapshot snapshot_{};
};

}  // namespace muon::daq
