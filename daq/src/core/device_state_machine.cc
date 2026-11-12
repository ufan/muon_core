#include "muon/daq/core/device_state_machine.hh"

namespace muon::daq {

namespace {

TransitionResult MakeRejected(const StateSnapshot& snapshot) {
  return TransitionResult{
      .accepted = false,
      .previous = snapshot.lifecycle,
      .next = snapshot.lifecycle,
      .health = snapshot.health,
      .action_summary = "rejected",
  };
}

enum class HealthUpdate {
  kPreserve,
  kOk,
  kFault,
};

TransitionResult MakeAccepted(StateSnapshot& snapshot,
                              LifecycleState next,
                              const char* action_summary,
                              HealthUpdate health_update = HealthUpdate::kPreserve) {
  const LifecycleState previous = snapshot.lifecycle;
  snapshot.lifecycle = next;
  if (next == LifecycleState::kFaultRecovery && previous != LifecycleState::kFaultRecovery) {
    snapshot.recovery_attempts = 0;
  } else if (next == LifecycleState::kIdle || next == LifecycleState::kDisconnected) {
    snapshot.recovery_attempts = 0;
    snapshot.pending_config_commands = 0;
  }

  switch (health_update) {
    case HealthUpdate::kPreserve:
      break;
    case HealthUpdate::kOk:
      snapshot.health = snapshot.degraded ? Health::kDegraded : Health::kOk;
      break;
    case HealthUpdate::kFault:
      snapshot.health = Health::kFault;
      break;
  }

  return TransitionResult{
      .accepted = true,
      .previous = previous,
      .next = next,
      .health = snapshot.health,
      .action_summary = action_summary,
  };
}

}  // namespace

bool ValidateStatusFrame(const StatusFrame& frame,
                         std::uint8_t expected_op,
                         std::uint8_t selected_boards) noexcept {
  if (!frame.decode_ok) {
    return false;
  }
  if (frame.return_op_type == 0x00 || frame.return_op_type != expected_op) {
    return false;
  }
  if (expected_op == 0x01) {
    return frame.value != 0;
  }
  if (expected_op >= 0x02 && expected_op <= 0x07) {
    if (selected_boards == 0) {
      return false;
    }
    if (selected_boards == 0xFF) {
      return frame.value != 0;
    }
    return (frame.value & selected_boards) == selected_boards;
  }
  if (expected_op == 0x81) {
    return frame.value != 0;
  }
  return false;
}

TransitionResult DeviceStateMachine::Handle(Event event) {
  if (event == Event::kConsumerDegraded) {
    MarkDegraded(true);
    return TransitionResult{
        .accepted = true,
        .previous = snapshot_.lifecycle,
        .next = snapshot_.lifecycle,
        .health = snapshot_.health,
        .action_summary = "mark_degraded",
    };
  }
  if (event == Event::kConsumerRestored) {
    MarkDegraded(false);
    return TransitionResult{
        .accepted = true,
        .previous = snapshot_.lifecycle,
        .next = snapshot_.lifecycle,
        .health = snapshot_.health,
        .action_summary = "clear_degraded",
    };
  }

  switch (snapshot_.lifecycle) {
    case LifecycleState::kDisconnected:
      if (event == Event::kConnectRequested) {
        return MakeAccepted(
            snapshot_, LifecycleState::kConnecting, "open_transport", HealthUpdate::kPreserve);
      }
      break;

    case LifecycleState::kConnecting:
      if (event == Event::kConnectSucceeded) {
        return MakeAccepted(
            snapshot_, LifecycleState::kIdle, "reset_host_volatile_state", HealthUpdate::kOk);
      }
      if (event == Event::kConnectFailed || event == Event::kTransportLost) {
        return MakeAccepted(
            snapshot_, LifecycleState::kDisconnected, "close_transport", HealthUpdate::kFault);
      }
      if (event == Event::kDisconnectRequested) {
        return MakeAccepted(
            snapshot_, LifecycleState::kDisconnected, "close_transport", HealthUpdate::kPreserve);
      }
      break;

    case LifecycleState::kIdle:
      if (event == Event::kCheckRequested) {
        return MakeAccepted(
            snapshot_, LifecycleState::kChecking, "send_check", HealthUpdate::kPreserve);
      }
      if (event == Event::kDisconnectRequested) {
        return MakeAccepted(
            snapshot_, LifecycleState::kDisconnected, "close_transport", HealthUpdate::kPreserve);
      }
      if (event == Event::kTransportLost) {
        return MakeAccepted(
            snapshot_, LifecycleState::kDisconnected, "close_transport", HealthUpdate::kFault);
      }
      break;

    case LifecycleState::kChecking:
      if (event == Event::kStatusOk) {
        return MakeAccepted(
            snapshot_, LifecycleState::kLinkReady, "record_status", HealthUpdate::kOk);
      }
      if (event == Event::kStatusError) {
        return MakeAccepted(
            snapshot_, LifecycleState::kIdle, "record_fault", HealthUpdate::kFault);
      }
      if (event == Event::kStatusTimeout) {
        return MakeAccepted(
            snapshot_, LifecycleState::kFaultRecovery, "send_stop", HealthUpdate::kFault);
      }
      if (event == Event::kDisconnectRequested) {
        return MakeAccepted(
            snapshot_, LifecycleState::kDisconnected, "close_transport", HealthUpdate::kPreserve);
      }
      if (event == Event::kTransportLost) {
        return MakeAccepted(
            snapshot_, LifecycleState::kDisconnected, "close_transport", HealthUpdate::kFault);
      }
      break;

    case LifecycleState::kLinkReady:
      if (event == Event::kConfigRequested) {
        return MakeAccepted(snapshot_,
                            LifecycleState::kConfiguring,
                            "send_next_config_cmd",
                            HealthUpdate::kPreserve);
      }
      if (event == Event::kCheckRequested) {
        return MakeAccepted(
            snapshot_, LifecycleState::kChecking, "send_check", HealthUpdate::kPreserve);
      }
      if (event == Event::kDisconnectRequested) {
        return MakeAccepted(
            snapshot_, LifecycleState::kDisconnected, "close_transport", HealthUpdate::kPreserve);
      }
      if (event == Event::kTransportLost) {
        return MakeAccepted(
            snapshot_, LifecycleState::kDisconnected, "close_transport", HealthUpdate::kFault);
      }
      break;

    case LifecycleState::kConfiguring:
      if (event == Event::kStatusOk) {
        if (snapshot_.pending_config_commands > 1) {
          --snapshot_.pending_config_commands;
          return MakeAccepted(snapshot_,
                              LifecycleState::kConfiguring,
                              "send_next_config_cmd",
                              HealthUpdate::kOk);
        }
        snapshot_.pending_config_commands = 0;
        return MakeAccepted(
            snapshot_, LifecycleState::kReady, "configuration_complete", HealthUpdate::kOk);
      }
      if (event == Event::kStatusError || event == Event::kStatusTimeout) {
        return MakeAccepted(
            snapshot_, LifecycleState::kFaultRecovery, "send_stop", HealthUpdate::kFault);
      }
      if (event == Event::kStopRequested) {
        return MakeAccepted(
            snapshot_, LifecycleState::kStopping, "send_stop", HealthUpdate::kPreserve);
      }
      if (event == Event::kTransportLost) {
        return MakeAccepted(
            snapshot_, LifecycleState::kDisconnected, "close_transport", HealthUpdate::kFault);
      }
      break;

    case LifecycleState::kReady:
      if (event == Event::kStartRequested) {
        return MakeAccepted(
            snapshot_, LifecycleState::kStarting, "send_start", HealthUpdate::kPreserve);
      }
      if (event == Event::kConfigRequested) {
        return MakeAccepted(snapshot_,
                            LifecycleState::kConfiguring,
                            "send_next_config_cmd",
                            HealthUpdate::kPreserve);
      }
      if (event == Event::kStopRequested) {
        return MakeAccepted(
            snapshot_, LifecycleState::kStopping, "send_stop", HealthUpdate::kPreserve);
      }
      if (event == Event::kDisconnectRequested) {
        return MakeAccepted(
            snapshot_, LifecycleState::kDisconnected, "close_transport", HealthUpdate::kPreserve);
      }
      if (event == Event::kTransportLost) {
        return MakeAccepted(
            snapshot_, LifecycleState::kDisconnected, "close_transport", HealthUpdate::kFault);
      }
      break;

    case LifecycleState::kStarting:
      if (event == Event::kStatusOk) {
        return MakeAccepted(
            snapshot_, LifecycleState::kAcquiring, "begin_stream_ingest", HealthUpdate::kOk);
      }
      if (event == Event::kStatusError || event == Event::kStatusTimeout) {
        return MakeAccepted(
            snapshot_, LifecycleState::kFaultRecovery, "send_stop", HealthUpdate::kFault);
      }
      if (event == Event::kStopRequested) {
        return MakeAccepted(
            snapshot_, LifecycleState::kStopping, "send_stop", HealthUpdate::kPreserve);
      }
      if (event == Event::kTransportLost) {
        return MakeAccepted(
            snapshot_, LifecycleState::kDisconnected, "close_transport", HealthUpdate::kFault);
      }
      break;

    case LifecycleState::kAcquiring:
      if (event == Event::kStopRequested) {
        return MakeAccepted(
            snapshot_, LifecycleState::kStopping, "send_stop", HealthUpdate::kPreserve);
      }
      if (event == Event::kStreamFault || event == Event::kStatusTimeout) {
        return MakeAccepted(snapshot_,
                            LifecycleState::kFaultRecovery,
                            "end_stream_ingest",
                            HealthUpdate::kFault);
      }
      if (event == Event::kTransportLost) {
        return MakeAccepted(
            snapshot_, LifecycleState::kDisconnected, "close_transport", HealthUpdate::kFault);
      }
      break;

    case LifecycleState::kStopping:
      if (event == Event::kStatusOk) {
        return MakeAccepted(
            snapshot_, LifecycleState::kIdle, "reset_host_volatile_state", HealthUpdate::kOk);
      }
      if (event == Event::kStatusError || event == Event::kStatusTimeout) {
        return MakeAccepted(
            snapshot_, LifecycleState::kFaultRecovery, "record_fault", HealthUpdate::kFault);
      }
      if (event == Event::kTransportLost) {
        return MakeAccepted(
            snapshot_, LifecycleState::kDisconnected, "close_transport", HealthUpdate::kFault);
      }
      break;

    case LifecycleState::kFaultRecovery:
      if (event == Event::kRecoveryStopSent) {
        return MakeAccepted(snapshot_,
                            LifecycleState::kFaultRecovery,
                            "start_status_timer",
                            HealthUpdate::kFault);
      }
      if (event == Event::kStatusOk) {
        return MakeAccepted(
            snapshot_, LifecycleState::kIdle, "recovery_complete", HealthUpdate::kOk);
      }
      if (event == Event::kStatusError || event == Event::kStatusTimeout) {
        if (snapshot_.recovery_attempts + 1 < snapshot_.max_recovery_attempts) {
          ++snapshot_.recovery_attempts;
          return MakeAccepted(
              snapshot_, LifecycleState::kFaultRecovery, "send_stop", HealthUpdate::kFault);
        }
        snapshot_.recovery_attempts = snapshot_.max_recovery_attempts;
        return MakeAccepted(
            snapshot_, LifecycleState::kDisconnected, "close_transport", HealthUpdate::kFault);
      }
      if (event == Event::kRecoveryRetryExhausted || event == Event::kTransportLost) {
        return MakeAccepted(
            snapshot_, LifecycleState::kDisconnected, "close_transport", HealthUpdate::kFault);
      }
      if (event == Event::kDisconnectRequested) {
        return MakeAccepted(
            snapshot_, LifecycleState::kDisconnected, "close_transport", HealthUpdate::kPreserve);
      }
      break;
  }

  return MakeRejected(snapshot_);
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
  if (snapshot_.health != Health::kFault) {
    snapshot_.health = degraded ? Health::kDegraded : Health::kOk;
  }
}

void DeviceStateMachine::SetPendingConfigCommands(std::size_t count) noexcept {
  snapshot_.pending_config_commands = count;
}

void DeviceStateMachine::SetRecoveryBudget(std::size_t attempts_used,
                                           std::size_t max_attempts) noexcept {
  snapshot_.recovery_attempts = attempts_used;
  snapshot_.max_recovery_attempts = max_attempts;
}

void DeviceStateMachine::ResetToState(LifecycleState state,
                                      Health health,
                                      bool degraded) noexcept {
  snapshot_ = StateSnapshot{};
  snapshot_.lifecycle = state;
  snapshot_.degraded = degraded;
  snapshot_.health = health;
}

std::string_view DeviceStateMachine::ToString(LifecycleState state) noexcept {
  switch (state) {
    case LifecycleState::kDisconnected: return "disconnected";
    case LifecycleState::kConnecting: return "connecting";
    case LifecycleState::kIdle: return "idle";
    case LifecycleState::kChecking: return "checking";
    case LifecycleState::kLinkReady: return "link_ready";
    case LifecycleState::kConfiguring: return "configuring";
    case LifecycleState::kReady: return "ready";
    case LifecycleState::kStarting: return "starting";
    case LifecycleState::kAcquiring: return "acquiring";
    case LifecycleState::kStopping: return "stopping";
    case LifecycleState::kFaultRecovery: return "fault_recovery";
  }
  return "unknown";
}

std::string_view DeviceStateMachine::ToString(Event event) noexcept {
  switch (event) {
    case Event::kConnectRequested: return "connect_req";
    case Event::kConnectSucceeded: return "connect_ok";
    case Event::kConnectFailed: return "connect_fail";
    case Event::kDisconnectRequested: return "disconnect_req";
    case Event::kTransportLost: return "transport_lost";
    case Event::kCheckRequested: return "check_req";
    case Event::kConfigRequested: return "config_req";
    case Event::kStartRequested: return "start_req";
    case Event::kStopRequested: return "stop_req";
    case Event::kStatusOk: return "status_ok";
    case Event::kStatusError: return "status_error";
    case Event::kStatusTimeout: return "status_timeout";
    case Event::kStreamFault: return "stream_fault";
    case Event::kRecoveryStopSent: return "recovery_stop_sent";
    case Event::kRecoveryRetryExhausted: return "recovery_retry_exhausted";
    case Event::kConsumerDegraded: return "consumer_degraded";
    case Event::kConsumerRestored: return "consumer_restored";
  }
  return "unknown";
}

std::optional<LifecycleState> DeviceStateMachine::ParseState(std::string_view id) noexcept {
  if (id == "disconnected") return LifecycleState::kDisconnected;
  if (id == "connecting") return LifecycleState::kConnecting;
  if (id == "idle") return LifecycleState::kIdle;
  if (id == "checking") return LifecycleState::kChecking;
  if (id == "link_ready") return LifecycleState::kLinkReady;
  if (id == "configuring") return LifecycleState::kConfiguring;
  if (id == "ready") return LifecycleState::kReady;
  if (id == "starting") return LifecycleState::kStarting;
  if (id == "acquiring") return LifecycleState::kAcquiring;
  if (id == "stopping") return LifecycleState::kStopping;
  if (id == "fault_recovery") return LifecycleState::kFaultRecovery;
  return std::nullopt;
}

std::optional<Event> DeviceStateMachine::ParseEvent(std::string_view id) noexcept {
  if (id == "connect_req") return Event::kConnectRequested;
  if (id == "connect_ok") return Event::kConnectSucceeded;
  if (id == "connect_fail") return Event::kConnectFailed;
  if (id == "disconnect_req") return Event::kDisconnectRequested;
  if (id == "transport_lost") return Event::kTransportLost;
  if (id == "check_req") return Event::kCheckRequested;
  if (id == "config_req") return Event::kConfigRequested;
  if (id == "start_req") return Event::kStartRequested;
  if (id == "stop_req") return Event::kStopRequested;
  if (id == "status_ok") return Event::kStatusOk;
  if (id == "status_error") return Event::kStatusError;
  if (id == "status_timeout") return Event::kStatusTimeout;
  if (id == "stream_fault") return Event::kStreamFault;
  if (id == "recovery_stop_sent") return Event::kRecoveryStopSent;
  if (id == "recovery_retry_exhausted") return Event::kRecoveryRetryExhausted;
  if (id == "consumer_degraded") return Event::kConsumerDegraded;
  if (id == "consumer_restored") return Event::kConsumerRestored;
  return std::nullopt;
}

}  // namespace muon::daq
