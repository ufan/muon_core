#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "muon/daq/types/common.hh"

namespace muon::daq {

inline constexpr std::chrono::milliseconds kDefaultStatusTimeout{2000};
inline constexpr std::size_t kDefaultRecoveryBudget = 3;

// Board-independent 9-state host DAQ lifecycle (daq_device.yaml schema_version: 2).
enum class LifecycleState {
  kDisconnected,
  kInitializing,
  kStandby,
  kConfiguring,
  kReady,
  kStarting,
  kRunning,
  kStopping,
  kFault,
};

using DaqState = LifecycleState;

enum class Event {
  kConnectRequested,
  kDisconnectRequested,
  kConfigRequested,
  kStartRequested,
  kStopRequested,
  kAbortRequested,
  kResetRequested,
  kWorkflowStep,
  kWorkflowSucceeded,
  kWorkflowFailed,
  kWorkflowTimeout,
  kTransportLost,
  kStreamFault,
  kStorageFull,
  kConsumerDegraded,
  kConsumerRestored,
};

struct StateSnapshot {
  LifecycleState lifecycle{LifecycleState::kDisconnected};
  FaultSubstate fault_substate{FaultSubstate::kNone};
  LinkState link_state{LinkState::kOffline};
  StorageState storage_state{StorageState::kDisabled};
  ContinuityMetrics continuity{};
  bool degraded{false};
  bool sticky_fault{false};
  bool rearm_volatile_only{false};
  Health health{Health::kOk};

  std::string workflow_substate{};
  std::size_t workflow_step_index{0};
  std::size_t workflow_step_total{0};

  bool command_in_flight{false};
  std::optional<CommandContext> current_command{};
  std::size_t recovery_attempts{0};
  std::size_t max_recovery_attempts{kDefaultRecoveryBudget};

  [[nodiscard]] Health CompositeHealth() const noexcept;
};

using DaqStatus = StateSnapshot;

struct TransitionResult {
  bool accepted{false};
  LifecycleState previous{LifecycleState::kDisconnected};
  FaultSubstate previous_fault_substate{FaultSubstate::kNone};
  LifecycleState next{LifecycleState::kDisconnected};
  FaultSubstate next_fault_substate{FaultSubstate::kNone};
  Health health{Health::kOk};
  std::string action_summary{};
};

// Compatibility wrapper delegating to ValidateFx3StatusFrame (fx3_protocol.hh).
[[nodiscard]] bool ValidateStatusFrame(
    const StatusFrame& frame,
    std::uint8_t expected_op,
    std::uint8_t selected_boards = 0xFF) noexcept;

class DeviceStateMachine {
 public:
  DeviceStateMachine();
  ~DeviceStateMachine();
  DeviceStateMachine(const DeviceStateMachine& other);
  DeviceStateMachine& operator=(const DeviceStateMachine& other);
  DeviceStateMachine(DeviceStateMachine&& other) noexcept;
  DeviceStateMachine& operator=(DeviceStateMachine&& other) noexcept;

  [[nodiscard]] const StateSnapshot& snapshot() const noexcept { return snapshot_; }
  [[nodiscard]] TransitionResult Handle(Event event);

  void SetCurrentCommand(CommandContext command);
  void ClearCurrentCommand();

  void MarkDegraded(bool degraded) noexcept;
  void SetLinkState(LinkState state) noexcept;
  void SetStorageState(StorageState state) noexcept;
  void SetContinuityState(ContinuityState state) noexcept;
  void SetRearmVolatileOnly(bool rearm_volatile_only) noexcept;
  void SetWorkflowProgress(std::string substate,
                           std::size_t step_index,
                           std::size_t step_total);
  void SetRecoveryBudget(std::size_t attempts_used,
                         std::size_t max_attempts = kDefaultRecoveryBudget) noexcept;

  void ResetToState(LifecycleState state,
                    FaultSubstate fault_substate,
                    Health health = Health::kOk,
                    bool degraded = false) noexcept;
  void ResetToState(LifecycleState state,
                    Health health = Health::kOk,
                    bool degraded = false) noexcept;

  static std::string_view ToString(LifecycleState state) noexcept;
  static std::string_view ToString(FaultSubstate substate) noexcept;
  static std::string_view ToString(Event event) noexcept;
  static std::optional<LifecycleState> ParseState(std::string_view id) noexcept;
  static std::optional<FaultSubstate> ParseFaultSubstate(std::string_view id) noexcept;
  static std::optional<Event> ParseEvent(std::string_view id) noexcept;

 private:
  struct Impl;
  void RefreshHealth() noexcept;

  StateSnapshot snapshot_{};
  std::unique_ptr<Impl> impl_;
};

}  // namespace muon::daq
