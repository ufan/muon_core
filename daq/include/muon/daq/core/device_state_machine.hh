#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "muon/daq/types/common.hh"

namespace muon::daq {

inline constexpr std::chrono::milliseconds kDefaultStatusTimeout{2000};
inline constexpr std::size_t kDefaultRecoveryBudget = 3;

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
  kTransportLost,
  kCheckRequested,
  kConfigRequested,
  kStartRequested,
  kStopRequested,
  kStatusOk,
  kStatusError,
  kStatusTimeout,
  kStreamFault,
  kRecoveryStopSent,
  kRecoveryRetryExhausted,
  kConsumerDegraded,
  kConsumerRestored,
};

struct StateSnapshot {
  LifecycleState lifecycle{LifecycleState::kDisconnected};
  Health health{Health::kOk};
  bool degraded{false};
  bool command_in_flight{false};
  std::optional<CommandContext> current_command;
  std::size_t pending_config_commands{0};
  std::size_t recovery_attempts{0};
  std::size_t max_recovery_attempts{kDefaultRecoveryBudget};
};

struct TransitionResult {
  bool accepted{false};
  LifecycleState previous{LifecycleState::kDisconnected};
  LifecycleState next{LifecycleState::kDisconnected};
  Health health{Health::kOk};
  std::string action_summary;
};

[[nodiscard]] bool ValidateStatusFrame(
    const StatusFrame& frame,
    std::uint8_t expected_op,
    std::uint8_t selected_boards = 0xFF) noexcept;

class DeviceStateMachine {
 public:
  DeviceStateMachine() = default;

  [[nodiscard]] const StateSnapshot& snapshot() const noexcept { return snapshot_; }
  [[nodiscard]] TransitionResult Handle(Event event);
  void SetCurrentCommand(CommandContext command);
  void ClearCurrentCommand();
  void MarkDegraded(bool degraded) noexcept;
  void SetPendingConfigCommands(std::size_t count) noexcept;
  void SetRecoveryBudget(std::size_t attempts_used,
                         std::size_t max_attempts = kDefaultRecoveryBudget) noexcept;
  void ResetToState(LifecycleState state,
                    Health health = Health::kOk,
                    bool degraded = false) noexcept;

  static std::string_view ToString(LifecycleState state) noexcept;
  static std::string_view ToString(Event event) noexcept;
  static std::optional<LifecycleState> ParseState(std::string_view id) noexcept;
  static std::optional<Event> ParseEvent(std::string_view id) noexcept;

 private:
  StateSnapshot snapshot_{};
};

}  // namespace muon::daq
