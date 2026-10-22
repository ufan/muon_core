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

TransitionResult MakeAccepted(StateSnapshot& snapshot, LifecycleState next, const char* action_summary) {
  const LifecycleState previous = snapshot.lifecycle;
  snapshot.lifecycle = next;
  return TransitionResult{
      .accepted = true,
      .previous = previous,
      .next = next,
      .health = snapshot.health,
      .action_summary = action_summary,
  };
}

}  // namespace

TransitionResult DeviceStateMachine::Handle(Event event) {
  switch (snapshot_.lifecycle) {
    case LifecycleState::kDisconnected:
      if (event == Event::kConnectRequested) {
        return MakeAccepted(snapshot_, LifecycleState::kConnecting, "open_transport");
      }
      break;
    case LifecycleState::kConnecting:
      if (event == Event::kConnectSucceeded) {
        return MakeAccepted(snapshot_, LifecycleState::kIdle, "reset_host_volatile_state");
      }
      if (event == Event::kConnectFailed || event == Event::kDisconnectRequested) {
        return MakeAccepted(snapshot_, LifecycleState::kDisconnected, "close_transport");
      }
      break;
    case LifecycleState::kIdle:
      if (event == Event::kCheckRequested) {
        return MakeAccepted(snapshot_, LifecycleState::kChecking, "send_check");
      }
      if (event == Event::kDisconnectRequested) {
        return MakeAccepted(snapshot_, LifecycleState::kDisconnected, "close_transport");
      }
      break;
    case LifecycleState::kChecking:
      if (event == Event::kStatusOk) {
        return MakeAccepted(snapshot_, LifecycleState::kLinkReady, "record_status");
      }
      if (event == Event::kStatusError) {
        snapshot_.health = Health::kFault;
        return MakeAccepted(snapshot_, LifecycleState::kIdle, "record_fault");
      }
      if (event == Event::kStatusTimeout) {
        snapshot_.health = Health::kFault;
        return MakeAccepted(snapshot_, LifecycleState::kFaultRecovery, "send_stop");
      }
      break;
    case LifecycleState::kLinkReady:
      if (event == Event::kConfigRequested) {
        return MakeAccepted(snapshot_, LifecycleState::kConfiguring, "send_next_config_cmd");
      }
      if (event == Event::kCheckRequested) {
        return MakeAccepted(snapshot_, LifecycleState::kChecking, "send_check");
      }
      if (event == Event::kDisconnectRequested) {
        return MakeAccepted(snapshot_, LifecycleState::kDisconnected, "close_transport");
      }
      break;
    case LifecycleState::kConfiguring:
      if (event == Event::kStatusOk) {
        return MakeAccepted(snapshot_, LifecycleState::kReady, "configuration_complete");
      }
      if (event == Event::kStatusError || event == Event::kStatusTimeout) {
        snapshot_.health = Health::kFault;
        return MakeAccepted(snapshot_, LifecycleState::kFaultRecovery, "send_stop");
      }
      if (event == Event::kStopRequested) {
        return MakeAccepted(snapshot_, LifecycleState::kStopping, "send_stop");
      }
      break;
    case LifecycleState::kReady:
      if (event == Event::kStartRequested) {
        return MakeAccepted(snapshot_, LifecycleState::kStarting, "send_start");
      }
      if (event == Event::kConfigRequested) {
        return MakeAccepted(snapshot_, LifecycleState::kConfiguring, "send_next_config_cmd");
      }
      if (event == Event::kStopRequested) {
        return MakeAccepted(snapshot_, LifecycleState::kStopping, "send_stop");
      }
      if (event == Event::kDisconnectRequested) {
        return MakeAccepted(snapshot_, LifecycleState::kDisconnected, "close_transport");
      }
      break;
    case LifecycleState::kStarting:
      if (event == Event::kStatusOk) {
        return MakeAccepted(snapshot_, LifecycleState::kAcquiring, "begin_stream_ingest");
      }
      if (event == Event::kStatusError || event == Event::kStatusTimeout) {
        snapshot_.health = Health::kFault;
        return MakeAccepted(snapshot_, LifecycleState::kFaultRecovery, "send_stop");
      }
      break;
    case LifecycleState::kAcquiring:
      if (event == Event::kStopRequested) {
        return MakeAccepted(snapshot_, LifecycleState::kStopping, "send_stop");
      }
      if (event == Event::kStreamFault || event == Event::kStatusTimeout) {
        snapshot_.health = Health::kFault;
        return MakeAccepted(snapshot_, LifecycleState::kFaultRecovery, "end_stream_ingest");
      }
      if (event == Event::kTransportLost) {
        snapshot_.health = Health::kFault;
        return MakeAccepted(snapshot_, LifecycleState::kDisconnected, "close_transport");
      }
      break;
    case LifecycleState::kStopping:
      if (event == Event::kStatusOk) {
        snapshot_.health = Health::kOk;
        return MakeAccepted(snapshot_, LifecycleState::kIdle, "reset_host_volatile_state");
      }
      if (event == Event::kStatusError || event == Event::kStatusTimeout) {
        snapshot_.health = Health::kFault;
        return MakeAccepted(snapshot_, LifecycleState::kFaultRecovery, "record_fault");
      }
      break;
    case LifecycleState::kFaultRecovery:
      if (event == Event::kStatusOk) {
        snapshot_.health = Health::kOk;
        return MakeAccepted(snapshot_, LifecycleState::kIdle, "recovery_complete");
      }
      if (event == Event::kRecoveryRetryExhausted || event == Event::kDisconnectRequested) {
        return MakeAccepted(snapshot_, LifecycleState::kDisconnected, "close_transport");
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
  snapshot_.health = degraded ? Health::kDegraded : Health::kOk;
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
    case Event::kCheckRequested: return "check_req";
    case Event::kConfigRequested: return "config_req";
    case Event::kStartRequested: return "start_req";
    case Event::kStopRequested: return "stop_req";
    case Event::kStatusOk: return "status_ok";
    case Event::kStatusError: return "status_error";
    case Event::kStatusTimeout: return "status_timeout";
    case Event::kStreamFault: return "stream_fault";
    case Event::kTransportLost: return "transport_lost";
    case Event::kRecoveryRetryExhausted: return "recovery_retry_exhausted";
  }
  return "unknown";
}

}  // namespace muon::daq
