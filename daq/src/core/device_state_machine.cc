#include "muon/daq/core/device_state_machine.hh"

#include <utility>

#include "muon/daq/hardware/fx3_protocol.hh"

namespace muon::daq {

namespace {

enum class HealthPolicy {
  kPreserve,
  kOk,
  kFault,
};

TransitionResult MakeRejected(const StateSnapshot& snapshot) {
  TransitionResult out{};
  out.accepted = false;
  out.previous = snapshot.lifecycle;
  out.previous_fault_substate = snapshot.fault_substate;
  out.next = snapshot.lifecycle;
  out.next_fault_substate = snapshot.fault_substate;
  out.health = snapshot.health;
  out.action_summary = "rejected";
  return out;
}

TransitionResult MakeAccepted(StateSnapshot& snapshot,
                              LifecycleState next,
                              FaultSubstate next_fault_substate,
                              const char* action_summary,
                              HealthPolicy health_policy) {
  const LifecycleState prev = snapshot.lifecycle;
  const FaultSubstate prev_sub = snapshot.fault_substate;

  snapshot.lifecycle = next;
  snapshot.fault_substate = (next == LifecycleState::kFault) ? next_fault_substate
                                                             : FaultSubstate::kNone;

  switch (health_policy) {
    case HealthPolicy::kPreserve:
      break;
    case HealthPolicy::kOk:
      snapshot.sticky_fault = false;
      break;
    case HealthPolicy::kFault:
      snapshot.sticky_fault = true;
      break;
  }

  snapshot.health = snapshot.CompositeHealth();

  TransitionResult out{};
  out.accepted = true;
  out.previous = prev;
  out.previous_fault_substate = prev_sub;
  out.next = snapshot.lifecycle;
  out.next_fault_substate = snapshot.fault_substate;
  out.health = snapshot.health;
  out.action_summary = action_summary;
  return out;
}

void EnterRecoveringFromActive(StateSnapshot& snapshot) noexcept {
  snapshot.recovery_attempts = 0;
  snapshot.rearm_volatile_only = false;
  snapshot.workflow_step_index = 0;
  snapshot.workflow_step_total = 0;
  snapshot.workflow_substate.clear();
}

void ClearSessionOnDisconnect(StateSnapshot& snapshot, LinkState link_state) noexcept {
  snapshot.link_state = link_state;
  snapshot.rearm_volatile_only = false;
  snapshot.recovery_attempts = 0;
  snapshot.command_in_flight = false;
  snapshot.current_command.reset();
  snapshot.workflow_step_index = 0;
  snapshot.workflow_step_total = 0;
  snapshot.workflow_substate.clear();
}

}  // namespace

Health StateSnapshot::CompositeHealth() const noexcept {
  if (lifecycle == LifecycleState::kFault ||
      sticky_fault ||
      storage_state == StorageState::kFull) {
    return Health::kFault;
  }
  if (degraded ||
      link_state == LinkState::kDegraded ||
      storage_state == StorageState::kLowWatermark ||
      continuity.state == ContinuityState::kGapsDetected) {
    return Health::kDegraded;
  }
  return Health::kOk;
}

bool ValidateStatusFrame(const StatusFrame& frame,
                         std::uint8_t expected_op,
                         std::uint8_t selected_boards) noexcept {
  return ValidateFx3StatusFrame(frame, expected_op, selected_boards);
}

TransitionResult DeviceStateMachine::Handle(Event event) {
  if (event == Event::kConsumerDegraded) {
    MarkDegraded(true);
    TransitionResult out{};
    out.accepted = true;
    out.previous = snapshot_.lifecycle;
    out.previous_fault_substate = snapshot_.fault_substate;
    out.next = snapshot_.lifecycle;
    out.next_fault_substate = snapshot_.fault_substate;
    out.health = snapshot_.health;
    out.action_summary = "mark_degraded";
    return out;
  }
  if (event == Event::kConsumerRestored) {
    MarkDegraded(false);
    TransitionResult out{};
    out.accepted = true;
    out.previous = snapshot_.lifecycle;
    out.previous_fault_substate = snapshot_.fault_substate;
    out.next = snapshot_.lifecycle;
    out.next_fault_substate = snapshot_.fault_substate;
    out.health = snapshot_.health;
    out.action_summary = "clear_degraded";
    return out;
  }

  switch (snapshot_.lifecycle) {
    case LifecycleState::kDisconnected:
      if (event == Event::kConnectRequested) {
        snapshot_.link_state = LinkState::kProbing;
        return MakeAccepted(snapshot_,
                            LifecycleState::kInitializing,
                            FaultSubstate::kNone,
                            "begin_init_workflow",
                            HealthPolicy::kPreserve);
      }
      break;

    case LifecycleState::kInitializing:
      if (event == Event::kWorkflowStep) {
        return MakeAccepted(snapshot_,
                            LifecycleState::kInitializing,
                            FaultSubstate::kNone,
                            "advance_workflow_step",
                            HealthPolicy::kPreserve);
      }
      if (event == Event::kWorkflowSucceeded) {
        snapshot_.link_state = LinkState::kOnline;
        snapshot_.rearm_volatile_only = false;
        snapshot_.recovery_attempts = 0;
        return MakeAccepted(snapshot_,
                            LifecycleState::kStandby,
                            FaultSubstate::kNone,
                            "complete_init_workflow",
                            HealthPolicy::kOk);
      }
      if (event == Event::kWorkflowFailed || event == Event::kWorkflowTimeout) {
        ClearSessionOnDisconnect(snapshot_, LinkState::kOffline);
        return MakeAccepted(snapshot_,
                            LifecycleState::kDisconnected,
                            FaultSubstate::kNone,
                            "close_transport",
                            HealthPolicy::kFault);
      }
      if (event == Event::kDisconnectRequested) {
        ClearSessionOnDisconnect(snapshot_, LinkState::kOffline);
        return MakeAccepted(snapshot_,
                            LifecycleState::kDisconnected,
                            FaultSubstate::kNone,
                            "close_transport",
                            HealthPolicy::kPreserve);
      }
      if (event == Event::kTransportLost) {
        ClearSessionOnDisconnect(snapshot_, LinkState::kLost);
        return MakeAccepted(snapshot_,
                            LifecycleState::kDisconnected,
                            FaultSubstate::kNone,
                            "close_transport",
                            HealthPolicy::kFault);
      }
      break;

    case LifecycleState::kStandby:
      if (event == Event::kConfigRequested) {
        snapshot_.rearm_volatile_only = false;
        return MakeAccepted(snapshot_,
                            LifecycleState::kConfiguring,
                            FaultSubstate::kNone,
                            "begin_full_config_workflow",
                            HealthPolicy::kPreserve);
      }
      if (event == Event::kDisconnectRequested) {
        ClearSessionOnDisconnect(snapshot_, LinkState::kOffline);
        return MakeAccepted(snapshot_,
                            LifecycleState::kDisconnected,
                            FaultSubstate::kNone,
                            "close_transport",
                            HealthPolicy::kPreserve);
      }
      if (event == Event::kTransportLost) {
        ClearSessionOnDisconnect(snapshot_, LinkState::kLost);
        return MakeAccepted(snapshot_,
                            LifecycleState::kDisconnected,
                            FaultSubstate::kNone,
                            "close_transport",
                            HealthPolicy::kFault);
      }
      break;

    case LifecycleState::kConfiguring:
      if (event == Event::kWorkflowStep) {
        return MakeAccepted(snapshot_,
                            LifecycleState::kConfiguring,
                            FaultSubstate::kNone,
                            "advance_workflow_step",
                            HealthPolicy::kOk);
      }
      if (event == Event::kWorkflowSucceeded) {
        snapshot_.rearm_volatile_only = false;
        return MakeAccepted(snapshot_,
                            LifecycleState::kReady,
                            FaultSubstate::kNone,
                            "complete_config_workflow",
                            HealthPolicy::kOk);
      }
      if (event == Event::kWorkflowFailed ||
          event == Event::kWorkflowTimeout ||
          event == Event::kAbortRequested) {
        EnterRecoveringFromActive(snapshot_);
        return MakeAccepted(snapshot_,
                            LifecycleState::kFault,
                            FaultSubstate::kRecovering,
                            "begin_recover_workflow",
                            HealthPolicy::kFault);
      }
      if (event == Event::kTransportLost) {
        ClearSessionOnDisconnect(snapshot_, LinkState::kLost);
        return MakeAccepted(snapshot_,
                            LifecycleState::kDisconnected,
                            FaultSubstate::kNone,
                            "close_transport",
                            HealthPolicy::kFault);
      }
      break;

    case LifecycleState::kReady:
      if (event == Event::kStartRequested) {
        const char* action = snapshot_.rearm_volatile_only ? "begin_rearm_start_workflow"
                                                           : "begin_start_workflow";
        return MakeAccepted(snapshot_,
                            LifecycleState::kStarting,
                            FaultSubstate::kNone,
                            action,
                            HealthPolicy::kPreserve);
      }
      if (event == Event::kConfigRequested) {
        snapshot_.rearm_volatile_only = false;
        return MakeAccepted(snapshot_,
                            LifecycleState::kConfiguring,
                            FaultSubstate::kNone,
                            "begin_full_config_workflow",
                            HealthPolicy::kPreserve);
      }
      if (event == Event::kResetRequested) {
        snapshot_.rearm_volatile_only = false;
        return MakeAccepted(snapshot_,
                            LifecycleState::kStandby,
                            FaultSubstate::kNone,
                            "reset_to_standby",
                            HealthPolicy::kPreserve);
      }
      if (event == Event::kDisconnectRequested) {
        ClearSessionOnDisconnect(snapshot_, LinkState::kOffline);
        return MakeAccepted(snapshot_,
                            LifecycleState::kDisconnected,
                            FaultSubstate::kNone,
                            "close_transport",
                            HealthPolicy::kPreserve);
      }
      if (event == Event::kStorageFull) {
        snapshot_.storage_state = StorageState::kFull;
        snapshot_.rearm_volatile_only = false;
        return MakeAccepted(snapshot_,
                            LifecycleState::kFault,
                            FaultSubstate::kLatched,
                            "latch_storage_fault",
                            HealthPolicy::kFault);
      }
      if (event == Event::kTransportLost) {
        ClearSessionOnDisconnect(snapshot_, LinkState::kLost);
        return MakeAccepted(snapshot_,
                            LifecycleState::kDisconnected,
                            FaultSubstate::kNone,
                            "close_transport",
                            HealthPolicy::kFault);
      }
      break;

    case LifecycleState::kStarting:
      if (event == Event::kWorkflowStep) {
        return MakeAccepted(snapshot_,
                            LifecycleState::kStarting,
                            FaultSubstate::kNone,
                            "advance_workflow_step",
                            HealthPolicy::kOk);
      }
      if (event == Event::kWorkflowSucceeded) {
        snapshot_.rearm_volatile_only = false;
        return MakeAccepted(snapshot_,
                            LifecycleState::kRunning,
                            FaultSubstate::kNone,
                            "begin_stream_ingest",
                            HealthPolicy::kOk);
      }
      if (event == Event::kStopRequested) {
        return MakeAccepted(snapshot_,
                            LifecycleState::kStopping,
                            FaultSubstate::kNone,
                            "begin_stop_workflow",
                            HealthPolicy::kPreserve);
      }
      if (event == Event::kWorkflowFailed ||
          event == Event::kWorkflowTimeout ||
          event == Event::kAbortRequested) {
        EnterRecoveringFromActive(snapshot_);
        return MakeAccepted(snapshot_,
                            LifecycleState::kFault,
                            FaultSubstate::kRecovering,
                            "begin_recover_workflow",
                            HealthPolicy::kFault);
      }
      if (event == Event::kStorageFull) {
        snapshot_.storage_state = StorageState::kFull;
        snapshot_.rearm_volatile_only = false;
        return MakeAccepted(snapshot_,
                            LifecycleState::kFault,
                            FaultSubstate::kLatched,
                            "latch_storage_fault",
                            HealthPolicy::kFault);
      }
      if (event == Event::kTransportLost) {
        ClearSessionOnDisconnect(snapshot_, LinkState::kLost);
        return MakeAccepted(snapshot_,
                            LifecycleState::kDisconnected,
                            FaultSubstate::kNone,
                            "close_transport",
                            HealthPolicy::kFault);
      }
      break;

    case LifecycleState::kRunning:
      if (event == Event::kStopRequested) {
        return MakeAccepted(snapshot_,
                            LifecycleState::kStopping,
                            FaultSubstate::kNone,
                            "begin_stop_workflow",
                            HealthPolicy::kPreserve);
      }
      if (event == Event::kAbortRequested ||
          event == Event::kStreamFault ||
          event == Event::kWorkflowTimeout) {
        EnterRecoveringFromActive(snapshot_);
        return MakeAccepted(snapshot_,
                            LifecycleState::kFault,
                            FaultSubstate::kRecovering,
                            "begin_recover_workflow",
                            HealthPolicy::kFault);
      }
      if (event == Event::kStorageFull) {
        snapshot_.storage_state = StorageState::kFull;
        snapshot_.rearm_volatile_only = false;
        return MakeAccepted(snapshot_,
                            LifecycleState::kFault,
                            FaultSubstate::kLatched,
                            "latch_storage_fault",
                            HealthPolicy::kFault);
      }
      if (event == Event::kTransportLost) {
        ClearSessionOnDisconnect(snapshot_, LinkState::kLost);
        return MakeAccepted(snapshot_,
                            LifecycleState::kDisconnected,
                            FaultSubstate::kNone,
                            "close_transport",
                            HealthPolicy::kFault);
      }
      break;

    case LifecycleState::kStopping:
      if (event == Event::kWorkflowStep) {
        return MakeAccepted(snapshot_,
                            LifecycleState::kStopping,
                            FaultSubstate::kNone,
                            "advance_workflow_step",
                            HealthPolicy::kPreserve);
      }
      if (event == Event::kWorkflowSucceeded) {
        snapshot_.rearm_volatile_only = true;
        return MakeAccepted(snapshot_,
                            LifecycleState::kReady,
                            FaultSubstate::kNone,
                            "complete_stop_to_ready",
                            HealthPolicy::kOk);
      }
      if (event == Event::kWorkflowFailed || event == Event::kWorkflowTimeout) {
        EnterRecoveringFromActive(snapshot_);
        return MakeAccepted(snapshot_,
                            LifecycleState::kFault,
                            FaultSubstate::kRecovering,
                            "begin_recover_workflow",
                            HealthPolicy::kFault);
      }
      if (event == Event::kTransportLost) {
        ClearSessionOnDisconnect(snapshot_, LinkState::kLost);
        return MakeAccepted(snapshot_,
                            LifecycleState::kDisconnected,
                            FaultSubstate::kNone,
                            "close_transport",
                            HealthPolicy::kFault);
      }
      break;

    case LifecycleState::kFault:
      if (snapshot_.fault_substate == FaultSubstate::kRecovering) {
        if (event == Event::kWorkflowStep) {
          return MakeAccepted(snapshot_,
                              LifecycleState::kFault,
                              FaultSubstate::kRecovering,
                              "advance_workflow_step",
                              HealthPolicy::kFault);
        }
        if (event == Event::kWorkflowSucceeded) {
          snapshot_.recovery_attempts = 0;
          snapshot_.rearm_volatile_only = false;
          snapshot_.link_state = LinkState::kOnline;
          return MakeAccepted(snapshot_,
                              LifecycleState::kStandby,
                              FaultSubstate::kNone,
                              "complete_recover_to_standby",
                              HealthPolicy::kOk);
        }
        if (event == Event::kWorkflowFailed || event == Event::kWorkflowTimeout) {
          if (snapshot_.recovery_attempts + 1 < snapshot_.max_recovery_attempts) {
            ++snapshot_.recovery_attempts;
            return MakeAccepted(snapshot_,
                                LifecycleState::kFault,
                                FaultSubstate::kRecovering,
                                "retry_recover_workflow",
                                HealthPolicy::kFault);
          }
          snapshot_.recovery_attempts = snapshot_.max_recovery_attempts;
          return MakeAccepted(snapshot_,
                              LifecycleState::kFault,
                              FaultSubstate::kLatched,
                              "latch_recovery_exhausted",
                              HealthPolicy::kFault);
        }
        if (event == Event::kStorageFull) {
          snapshot_.storage_state = StorageState::kFull;
          snapshot_.rearm_volatile_only = false;
          return MakeAccepted(snapshot_,
                              LifecycleState::kFault,
                              FaultSubstate::kLatched,
                              "latch_storage_fault",
                              HealthPolicy::kFault);
        }
        if (event == Event::kDisconnectRequested) {
          ClearSessionOnDisconnect(snapshot_, LinkState::kOffline);
          return MakeAccepted(snapshot_,
                              LifecycleState::kDisconnected,
                              FaultSubstate::kNone,
                              "close_transport",
                              HealthPolicy::kPreserve);
        }
        if (event == Event::kTransportLost) {
          ClearSessionOnDisconnect(snapshot_, LinkState::kLost);
          return MakeAccepted(snapshot_,
                              LifecycleState::kDisconnected,
                              FaultSubstate::kNone,
                              "close_transport",
                              HealthPolicy::kFault);
        }
      } else if (snapshot_.fault_substate == FaultSubstate::kLatched) {
        if (event == Event::kResetRequested) {
          EnterRecoveringFromActive(snapshot_);
          if (snapshot_.storage_state == StorageState::kFull) {
            snapshot_.storage_state = StorageState::kReady;
          }
          return MakeAccepted(snapshot_,
                              LifecycleState::kFault,
                              FaultSubstate::kRecovering,
                              "begin_recover_workflow",
                              HealthPolicy::kFault);
        }
        if (event == Event::kDisconnectRequested) {
          ClearSessionOnDisconnect(snapshot_, LinkState::kOffline);
          return MakeAccepted(snapshot_,
                              LifecycleState::kDisconnected,
                              FaultSubstate::kNone,
                              "close_transport",
                              HealthPolicy::kPreserve);
        }
        if (event == Event::kTransportLost) {
          ClearSessionOnDisconnect(snapshot_, LinkState::kLost);
          return MakeAccepted(snapshot_,
                              LifecycleState::kDisconnected,
                              FaultSubstate::kNone,
                              "close_transport",
                              HealthPolicy::kFault);
        }
      }
      break;
  }

  return MakeRejected(snapshot_);
}

void DeviceStateMachine::RefreshHealth() noexcept {
  snapshot_.health = snapshot_.CompositeHealth();
}

void DeviceStateMachine::SetCurrentCommand(CommandContext command) {
  snapshot_.command_in_flight = true;
  snapshot_.current_command = std::move(command);
}

void DeviceStateMachine::ClearCurrentCommand() {
  snapshot_.command_in_flight = false;
  snapshot_.current_command.reset();
}

void DeviceStateMachine::MarkDegraded(bool degraded) noexcept {
  snapshot_.degraded = degraded;
  RefreshHealth();
}

void DeviceStateMachine::SetLinkState(LinkState state) noexcept {
  snapshot_.link_state = state;
  RefreshHealth();
}

void DeviceStateMachine::SetStorageState(StorageState state) noexcept {
  snapshot_.storage_state = state;
  RefreshHealth();
}

void DeviceStateMachine::SetContinuityState(ContinuityState state) noexcept {
  snapshot_.continuity.state = state;
  RefreshHealth();
}

void DeviceStateMachine::SetRearmVolatileOnly(bool rearm_volatile_only) noexcept {
  snapshot_.rearm_volatile_only = rearm_volatile_only;
}

void DeviceStateMachine::SetWorkflowProgress(std::string substate,
                                             std::size_t step_index,
                                             std::size_t step_total) {
  snapshot_.workflow_substate = std::move(substate);
  snapshot_.workflow_step_index = step_index;
  snapshot_.workflow_step_total = step_total;
}

void DeviceStateMachine::SetRecoveryBudget(std::size_t attempts_used,
                                           std::size_t max_attempts) noexcept {
  snapshot_.recovery_attempts = attempts_used;
  snapshot_.max_recovery_attempts = max_attempts;
}

void DeviceStateMachine::ResetToState(LifecycleState state,
                                      FaultSubstate fault_substate,
                                      Health health,
                                      bool degraded) noexcept {
  snapshot_ = StateSnapshot{};
  snapshot_.lifecycle = state;
  snapshot_.fault_substate = (state == LifecycleState::kFault) ? fault_substate
                                                               : FaultSubstate::kNone;
  snapshot_.degraded = degraded;
  snapshot_.sticky_fault = (health == Health::kFault);
  snapshot_.link_state = (state == LifecycleState::kDisconnected)
                             ? LinkState::kOffline
                             : (state == LifecycleState::kInitializing ? LinkState::kProbing
                                                                       : LinkState::kOnline);
  RefreshHealth();
}

void DeviceStateMachine::ResetToState(LifecycleState state,
                                      Health health,
                                      bool degraded) noexcept {
  const FaultSubstate default_sub =
      (state == LifecycleState::kFault) ? FaultSubstate::kRecovering : FaultSubstate::kNone;
  ResetToState(state, default_sub, health, degraded);
}

std::string_view DeviceStateMachine::ToString(LifecycleState state) noexcept {
  switch (state) {
    case LifecycleState::kDisconnected: return "disconnected";
    case LifecycleState::kInitializing: return "initializing";
    case LifecycleState::kStandby: return "standby";
    case LifecycleState::kConfiguring: return "configuring";
    case LifecycleState::kReady: return "ready";
    case LifecycleState::kStarting: return "starting";
    case LifecycleState::kRunning: return "running";
    case LifecycleState::kStopping: return "stopping";
    case LifecycleState::kFault: return "fault";
  }
  return "unknown";
}

std::string_view DeviceStateMachine::ToString(FaultSubstate substate) noexcept {
  switch (substate) {
    case FaultSubstate::kNone: return "none";
    case FaultSubstate::kRecovering: return "recovering";
    case FaultSubstate::kLatched: return "latched";
  }
  return "unknown";
}

std::string_view DeviceStateMachine::ToString(Event event) noexcept {
  switch (event) {
    case Event::kConnectRequested: return "connect_req";
    case Event::kDisconnectRequested: return "disconnect_req";
    case Event::kConfigRequested: return "config_req";
    case Event::kStartRequested: return "start_req";
    case Event::kStopRequested: return "stop_req";
    case Event::kAbortRequested: return "abort_req";
    case Event::kResetRequested: return "reset_req";
    case Event::kWorkflowStep: return "workflow_step";
    case Event::kWorkflowSucceeded: return "workflow_ok";
    case Event::kWorkflowFailed: return "workflow_fail";
    case Event::kWorkflowTimeout: return "workflow_timeout";
    case Event::kTransportLost: return "transport_lost";
    case Event::kStreamFault: return "stream_fault";
    case Event::kStorageFull: return "storage_full";
    case Event::kConsumerDegraded: return "consumer_degraded";
    case Event::kConsumerRestored: return "consumer_restored";
  }
  return "unknown";
}

std::optional<LifecycleState> DeviceStateMachine::ParseState(std::string_view id) noexcept {
  if (id == "disconnected") return LifecycleState::kDisconnected;
  if (id == "initializing") return LifecycleState::kInitializing;
  if (id == "standby") return LifecycleState::kStandby;
  if (id == "configuring") return LifecycleState::kConfiguring;
  if (id == "ready") return LifecycleState::kReady;
  if (id == "starting") return LifecycleState::kStarting;
  if (id == "running") return LifecycleState::kRunning;
  if (id == "stopping") return LifecycleState::kStopping;
  if (id == "fault") return LifecycleState::kFault;
  return std::nullopt;
}

std::optional<FaultSubstate> DeviceStateMachine::ParseFaultSubstate(std::string_view id) noexcept {
  if (id == "none") return FaultSubstate::kNone;
  if (id == "recovering") return FaultSubstate::kRecovering;
  if (id == "latched") return FaultSubstate::kLatched;
  return std::nullopt;
}

std::optional<Event> DeviceStateMachine::ParseEvent(std::string_view id) noexcept {
  if (id == "connect_req") return Event::kConnectRequested;
  if (id == "disconnect_req") return Event::kDisconnectRequested;
  if (id == "config_req") return Event::kConfigRequested;
  if (id == "start_req") return Event::kStartRequested;
  if (id == "stop_req") return Event::kStopRequested;
  if (id == "abort_req") return Event::kAbortRequested;
  if (id == "reset_req") return Event::kResetRequested;
  if (id == "workflow_step") return Event::kWorkflowStep;
  if (id == "workflow_ok") return Event::kWorkflowSucceeded;
  if (id == "workflow_fail") return Event::kWorkflowFailed;
  if (id == "workflow_timeout") return Event::kWorkflowTimeout;
  if (id == "transport_lost") return Event::kTransportLost;
  if (id == "stream_fault") return Event::kStreamFault;
  if (id == "storage_full") return Event::kStorageFull;
  if (id == "consumer_degraded") return Event::kConsumerDegraded;
  if (id == "consumer_restored") return Event::kConsumerRestored;
  return std::nullopt;
}

}  // namespace muon::daq
