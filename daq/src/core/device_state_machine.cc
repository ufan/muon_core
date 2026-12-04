#include "muon/daq/core/device_state_machine.hh"

#include <utility>

// Mandatory Stage-2 HFSM2 guardrails (daq:ADR-011):
// 1. Keep HFSM2_ENABLE_TRANSITION_HISTORY ON and HFSM2_ENABLE_STRUCTURE_REPORT OFF.
// 2. Declare hfsm2::Config::ContextT<FsmContext&> (explicit reference).
// 3. Route every transition through ChangeTo<S>() with static_assert(stateId<S>() != INVALID_STATE_ID).
#define HFSM2_ENABLE_TRANSITION_HISTORY
#ifdef HFSM2_ENABLE_STRUCTURE_REPORT
#undef HFSM2_ENABLE_STRUCTURE_REPORT
#endif
#include <hfsm2/machine.hpp>

#include "muon/daq/hardware/fx3_protocol.hh"

namespace muon::daq {

namespace {

enum class HealthPolicy {
  kPreserve,
  kOk,
  kFault,
};

struct DaqEvent {
  Event event;
};

struct FsmContext {
  StateSnapshot* snapshot{nullptr};
  bool accepted{false};
  const char* action_summary{"rejected"};
  HealthPolicy health_policy{HealthPolicy::kPreserve};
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

using HfsmConfig = hfsm2::Config::ContextT<FsmContext&>;
using M = hfsm2::MachineT<HfsmConfig>;

struct Root;
struct Disconnected;
struct Initializing;
struct Standby;
struct Configuring;
struct Ready;
struct Starting;
struct Running;
struct Stopping;
struct Fault;
struct FaultRecovering;
struct FaultLatched;

// Unified 9-state host DAQ lifecycle + composite Fault<FaultRecovering, FaultLatched> statechart.
using FSM = M::Root<
    Root,
    Disconnected,
    Initializing,
    Standby,
    Configuring,
    Ready,
    Starting,
    Running,
    Stopping,
    M::Composite<Fault, FaultRecovering, FaultLatched>>;

template <typename S, typename TControl>
void ChangeTo(TControl& control) noexcept {
  static_assert(FSM::stateId<S>() != hfsm2::INVALID_STATE_ID, "unregistered state");
  control.template changeTo<S>();
}

void RecordAccepted(FsmContext& ctx, const char* action_summary, HealthPolicy policy) noexcept {
  ctx.accepted = true;
  ctx.action_summary = action_summary;
  ctx.health_policy = policy;
}

struct Root : FSM::State {
  void react(const DaqEvent& ev, EventControl& control) noexcept {
    FsmContext& ctx = control.context();
    StateSnapshot& snapshot = *ctx.snapshot;
    if (ev.event == Event::kConsumerDegraded) {
      snapshot.degraded = true;
      RecordAccepted(ctx, "mark_degraded", HealthPolicy::kPreserve);
      control.consumeEvent();
    } else if (ev.event == Event::kConsumerRestored) {
      snapshot.degraded = false;
      RecordAccepted(ctx, "clear_degraded", HealthPolicy::kPreserve);
      control.consumeEvent();
    }
  }
};

struct Disconnected : FSM::State {
  void enter(PlanControl& control) noexcept {
    StateSnapshot& snapshot = *control.context().snapshot;
    snapshot.lifecycle = LifecycleState::kDisconnected;
    snapshot.fault_substate = FaultSubstate::kNone;
  }

  void react(const DaqEvent& ev, EventControl& control) noexcept {
    if (ev.event == Event::kConnectRequested) {
      FsmContext& ctx = control.context();
      ctx.snapshot->link_state = LinkState::kProbing;
      RecordAccepted(ctx, "begin_init_workflow", HealthPolicy::kPreserve);
      ChangeTo<Initializing>(control);
    }
  }
};

struct Initializing : FSM::State {
  void enter(PlanControl& control) noexcept {
    StateSnapshot& snapshot = *control.context().snapshot;
    snapshot.lifecycle = LifecycleState::kInitializing;
    snapshot.fault_substate = FaultSubstate::kNone;
  }

  void react(const DaqEvent& ev, EventControl& control) noexcept {
    FsmContext& ctx = control.context();
    StateSnapshot& snapshot = *ctx.snapshot;
    if (ev.event == Event::kWorkflowStep) {
      RecordAccepted(ctx, "advance_workflow_step", HealthPolicy::kPreserve);
      ChangeTo<Initializing>(control);
    } else if (ev.event == Event::kWorkflowSucceeded) {
      snapshot.link_state = LinkState::kOnline;
      snapshot.rearm_volatile_only = false;
      snapshot.recovery_attempts = 0;
      RecordAccepted(ctx, "complete_init_workflow", HealthPolicy::kOk);
      ChangeTo<Standby>(control);
    } else if (ev.event == Event::kWorkflowFailed || ev.event == Event::kWorkflowTimeout) {
      ClearSessionOnDisconnect(snapshot, LinkState::kOffline);
      RecordAccepted(ctx, "close_transport", HealthPolicy::kFault);
      ChangeTo<Disconnected>(control);
    } else if (ev.event == Event::kDisconnectRequested) {
      ClearSessionOnDisconnect(snapshot, LinkState::kOffline);
      RecordAccepted(ctx, "close_transport", HealthPolicy::kPreserve);
      ChangeTo<Disconnected>(control);
    } else if (ev.event == Event::kTransportLost) {
      ClearSessionOnDisconnect(snapshot, LinkState::kLost);
      RecordAccepted(ctx, "close_transport", HealthPolicy::kFault);
      ChangeTo<Disconnected>(control);
    }
  }
};

struct Standby : FSM::State {
  void enter(PlanControl& control) noexcept {
    StateSnapshot& snapshot = *control.context().snapshot;
    snapshot.lifecycle = LifecycleState::kStandby;
    snapshot.fault_substate = FaultSubstate::kNone;
  }

  void react(const DaqEvent& ev, EventControl& control) noexcept {
    FsmContext& ctx = control.context();
    StateSnapshot& snapshot = *ctx.snapshot;
    if (ev.event == Event::kConfigRequested) {
      snapshot.rearm_volatile_only = false;
      RecordAccepted(ctx, "begin_full_config_workflow", HealthPolicy::kPreserve);
      ChangeTo<Configuring>(control);
    } else if (ev.event == Event::kDisconnectRequested) {
      ClearSessionOnDisconnect(snapshot, LinkState::kOffline);
      RecordAccepted(ctx, "close_transport", HealthPolicy::kPreserve);
      ChangeTo<Disconnected>(control);
    } else if (ev.event == Event::kTransportLost) {
      ClearSessionOnDisconnect(snapshot, LinkState::kLost);
      RecordAccepted(ctx, "close_transport", HealthPolicy::kFault);
      ChangeTo<Disconnected>(control);
    }
  }
};

struct Configuring : FSM::State {
  void enter(PlanControl& control) noexcept {
    StateSnapshot& snapshot = *control.context().snapshot;
    snapshot.lifecycle = LifecycleState::kConfiguring;
    snapshot.fault_substate = FaultSubstate::kNone;
  }

  void react(const DaqEvent& ev, EventControl& control) noexcept {
    FsmContext& ctx = control.context();
    StateSnapshot& snapshot = *ctx.snapshot;
    if (ev.event == Event::kWorkflowStep) {
      RecordAccepted(ctx, "advance_workflow_step", HealthPolicy::kOk);
      ChangeTo<Configuring>(control);
    } else if (ev.event == Event::kWorkflowSucceeded) {
      snapshot.rearm_volatile_only = false;
      RecordAccepted(ctx, "complete_config_workflow", HealthPolicy::kOk);
      ChangeTo<Ready>(control);
    } else if (ev.event == Event::kWorkflowFailed ||
               ev.event == Event::kWorkflowTimeout ||
               ev.event == Event::kAbortRequested) {
      EnterRecoveringFromActive(snapshot);
      RecordAccepted(ctx, "begin_recover_workflow", HealthPolicy::kFault);
      ChangeTo<FaultRecovering>(control);
    } else if (ev.event == Event::kTransportLost) {
      ClearSessionOnDisconnect(snapshot, LinkState::kLost);
      RecordAccepted(ctx, "close_transport", HealthPolicy::kFault);
      ChangeTo<Disconnected>(control);
    }
  }
};

struct Ready : FSM::State {
  void enter(PlanControl& control) noexcept {
    StateSnapshot& snapshot = *control.context().snapshot;
    snapshot.lifecycle = LifecycleState::kReady;
    snapshot.fault_substate = FaultSubstate::kNone;
  }

  void react(const DaqEvent& ev, EventControl& control) noexcept {
    FsmContext& ctx = control.context();
    StateSnapshot& snapshot = *ctx.snapshot;
    if (ev.event == Event::kStartRequested) {
      const char* action = snapshot.rearm_volatile_only ? "begin_rearm_start_workflow"
                                                        : "begin_start_workflow";
      RecordAccepted(ctx, action, HealthPolicy::kPreserve);
      ChangeTo<Starting>(control);
    } else if (ev.event == Event::kConfigRequested) {
      snapshot.rearm_volatile_only = false;
      RecordAccepted(ctx, "begin_full_config_workflow", HealthPolicy::kPreserve);
      ChangeTo<Configuring>(control);
    } else if (ev.event == Event::kResetRequested) {
      snapshot.rearm_volatile_only = false;
      RecordAccepted(ctx, "reset_to_standby", HealthPolicy::kPreserve);
      ChangeTo<Standby>(control);
    } else if (ev.event == Event::kDisconnectRequested) {
      ClearSessionOnDisconnect(snapshot, LinkState::kOffline);
      RecordAccepted(ctx, "close_transport", HealthPolicy::kPreserve);
      ChangeTo<Disconnected>(control);
    } else if (ev.event == Event::kStorageFull) {
      snapshot.storage_state = StorageState::kFull;
      snapshot.rearm_volatile_only = false;
      RecordAccepted(ctx, "latch_storage_fault", HealthPolicy::kFault);
      ChangeTo<FaultLatched>(control);
    } else if (ev.event == Event::kTransportLost) {
      ClearSessionOnDisconnect(snapshot, LinkState::kLost);
      RecordAccepted(ctx, "close_transport", HealthPolicy::kFault);
      ChangeTo<Disconnected>(control);
    }
  }
};

struct Starting : FSM::State {
  void enter(PlanControl& control) noexcept {
    StateSnapshot& snapshot = *control.context().snapshot;
    snapshot.lifecycle = LifecycleState::kStarting;
    snapshot.fault_substate = FaultSubstate::kNone;
  }

  void react(const DaqEvent& ev, EventControl& control) noexcept {
    FsmContext& ctx = control.context();
    StateSnapshot& snapshot = *ctx.snapshot;
    if (ev.event == Event::kWorkflowStep) {
      RecordAccepted(ctx, "advance_workflow_step", HealthPolicy::kOk);
      ChangeTo<Starting>(control);
    } else if (ev.event == Event::kWorkflowSucceeded) {
      snapshot.rearm_volatile_only = false;
      RecordAccepted(ctx, "begin_stream_ingest", HealthPolicy::kOk);
      ChangeTo<Running>(control);
    } else if (ev.event == Event::kStopRequested) {
      RecordAccepted(ctx, "begin_stop_workflow", HealthPolicy::kPreserve);
      ChangeTo<Stopping>(control);
    } else if (ev.event == Event::kWorkflowFailed ||
               ev.event == Event::kWorkflowTimeout ||
               ev.event == Event::kAbortRequested) {
      EnterRecoveringFromActive(snapshot);
      RecordAccepted(ctx, "begin_recover_workflow", HealthPolicy::kFault);
      ChangeTo<FaultRecovering>(control);
    } else if (ev.event == Event::kStorageFull) {
      snapshot.storage_state = StorageState::kFull;
      snapshot.rearm_volatile_only = false;
      RecordAccepted(ctx, "latch_storage_fault", HealthPolicy::kFault);
      ChangeTo<FaultLatched>(control);
    } else if (ev.event == Event::kTransportLost) {
      ClearSessionOnDisconnect(snapshot, LinkState::kLost);
      RecordAccepted(ctx, "close_transport", HealthPolicy::kFault);
      ChangeTo<Disconnected>(control);
    }
  }
};

struct Running : FSM::State {
  void enter(PlanControl& control) noexcept {
    StateSnapshot& snapshot = *control.context().snapshot;
    snapshot.lifecycle = LifecycleState::kRunning;
    snapshot.fault_substate = FaultSubstate::kNone;
  }

  void react(const DaqEvent& ev, EventControl& control) noexcept {
    FsmContext& ctx = control.context();
    StateSnapshot& snapshot = *ctx.snapshot;
    if (ev.event == Event::kStopRequested) {
      RecordAccepted(ctx, "begin_stop_workflow", HealthPolicy::kPreserve);
      ChangeTo<Stopping>(control);
    } else if (ev.event == Event::kAbortRequested ||
               ev.event == Event::kStreamFault ||
               ev.event == Event::kWorkflowTimeout) {
      EnterRecoveringFromActive(snapshot);
      RecordAccepted(ctx, "begin_recover_workflow", HealthPolicy::kFault);
      ChangeTo<FaultRecovering>(control);
    } else if (ev.event == Event::kStorageFull) {
      snapshot.storage_state = StorageState::kFull;
      snapshot.rearm_volatile_only = false;
      RecordAccepted(ctx, "latch_storage_fault", HealthPolicy::kFault);
      ChangeTo<FaultLatched>(control);
    } else if (ev.event == Event::kTransportLost) {
      ClearSessionOnDisconnect(snapshot, LinkState::kLost);
      RecordAccepted(ctx, "close_transport", HealthPolicy::kFault);
      ChangeTo<Disconnected>(control);
    }
  }
};

struct Stopping : FSM::State {
  void enter(PlanControl& control) noexcept {
    StateSnapshot& snapshot = *control.context().snapshot;
    snapshot.lifecycle = LifecycleState::kStopping;
    snapshot.fault_substate = FaultSubstate::kNone;
  }

  void react(const DaqEvent& ev, EventControl& control) noexcept {
    FsmContext& ctx = control.context();
    StateSnapshot& snapshot = *ctx.snapshot;
    if (ev.event == Event::kWorkflowStep) {
      RecordAccepted(ctx, "advance_workflow_step", HealthPolicy::kPreserve);
      ChangeTo<Stopping>(control);
    } else if (ev.event == Event::kWorkflowSucceeded) {
      snapshot.rearm_volatile_only = true;
      RecordAccepted(ctx, "complete_stop_to_ready", HealthPolicy::kOk);
      ChangeTo<Ready>(control);
    } else if (ev.event == Event::kWorkflowFailed || ev.event == Event::kWorkflowTimeout) {
      EnterRecoveringFromActive(snapshot);
      RecordAccepted(ctx, "begin_recover_workflow", HealthPolicy::kFault);
      ChangeTo<FaultRecovering>(control);
    } else if (ev.event == Event::kTransportLost) {
      ClearSessionOnDisconnect(snapshot, LinkState::kLost);
      RecordAccepted(ctx, "close_transport", HealthPolicy::kFault);
      ChangeTo<Disconnected>(control);
    }
  }
};

struct Fault : FSM::State {
  void react(const DaqEvent& ev, EventControl& control) noexcept {
    FsmContext& ctx = control.context();
    StateSnapshot& snapshot = *ctx.snapshot;
    if (snapshot.fault_substate == FaultSubstate::kNone) {
      control.consumeEvent();
      return;
    }
    if (ev.event == Event::kDisconnectRequested) {
      ClearSessionOnDisconnect(snapshot, LinkState::kOffline);
      RecordAccepted(ctx, "close_transport", HealthPolicy::kPreserve);
      ChangeTo<Disconnected>(control);
      control.consumeEvent();
    } else if (ev.event == Event::kTransportLost) {
      ClearSessionOnDisconnect(snapshot, LinkState::kLost);
      RecordAccepted(ctx, "close_transport", HealthPolicy::kFault);
      ChangeTo<Disconnected>(control);
      control.consumeEvent();
    }
  }
};

struct FaultRecovering : FSM::State {
  void enter(PlanControl& control) noexcept {
    StateSnapshot& snapshot = *control.context().snapshot;
    snapshot.lifecycle = LifecycleState::kFault;
    snapshot.fault_substate = FaultSubstate::kRecovering;
  }

  void react(const DaqEvent& ev, EventControl& control) noexcept {
    FsmContext& ctx = control.context();
    StateSnapshot& snapshot = *ctx.snapshot;
    if (ev.event == Event::kWorkflowStep) {
      RecordAccepted(ctx, "advance_workflow_step", HealthPolicy::kFault);
      ChangeTo<FaultRecovering>(control);
    } else if (ev.event == Event::kWorkflowSucceeded) {
      snapshot.recovery_attempts = 0;
      snapshot.rearm_volatile_only = false;
      snapshot.link_state = LinkState::kOnline;
      RecordAccepted(ctx, "complete_recover_to_standby", HealthPolicy::kOk);
      ChangeTo<Standby>(control);
    } else if (ev.event == Event::kWorkflowFailed || ev.event == Event::kWorkflowTimeout) {
      if (snapshot.recovery_attempts + 1 < snapshot.max_recovery_attempts) {
        ++snapshot.recovery_attempts;
        RecordAccepted(ctx, "retry_recover_workflow", HealthPolicy::kFault);
        ChangeTo<FaultRecovering>(control);
      } else {
        snapshot.recovery_attempts = snapshot.max_recovery_attempts;
        RecordAccepted(ctx, "latch_recovery_exhausted", HealthPolicy::kFault);
        ChangeTo<FaultLatched>(control);
      }
    } else if (ev.event == Event::kStorageFull) {
      snapshot.storage_state = StorageState::kFull;
      snapshot.rearm_volatile_only = false;
      RecordAccepted(ctx, "latch_storage_fault", HealthPolicy::kFault);
      ChangeTo<FaultLatched>(control);
    }
  }
};

struct FaultLatched : FSM::State {
  void enter(PlanControl& control) noexcept {
    StateSnapshot& snapshot = *control.context().snapshot;
    snapshot.lifecycle = LifecycleState::kFault;
    snapshot.fault_substate = FaultSubstate::kLatched;
  }

  void react(const DaqEvent& ev, EventControl& control) noexcept {
    FsmContext& ctx = control.context();
    StateSnapshot& snapshot = *ctx.snapshot;
    if (ev.event == Event::kResetRequested) {
      EnterRecoveringFromActive(snapshot);
      if (snapshot.storage_state == StorageState::kFull) {
        snapshot.storage_state = StorageState::kReady;
      }
      RecordAccepted(ctx, "begin_recover_workflow", HealthPolicy::kFault);
      ChangeTo<FaultRecovering>(control);
    }
  }
};

template <typename S>
void ImmediateChangeTo(FSM::Instance& machine) noexcept {
  static_assert(FSM::stateId<S>() != hfsm2::INVALID_STATE_ID, "unregistered state");
  machine.template immediateChangeTo<S>();
}

void SyncMachineToState(FSM::Instance& machine,
                        LifecycleState state,
                        FaultSubstate fault_substate) noexcept {
  switch (state) {
    case LifecycleState::kDisconnected:
      ImmediateChangeTo<Disconnected>(machine);
      break;
    case LifecycleState::kInitializing:
      ImmediateChangeTo<Initializing>(machine);
      break;
    case LifecycleState::kStandby:
      ImmediateChangeTo<Standby>(machine);
      break;
    case LifecycleState::kConfiguring:
      ImmediateChangeTo<Configuring>(machine);
      break;
    case LifecycleState::kReady:
      ImmediateChangeTo<Ready>(machine);
      break;
    case LifecycleState::kStarting:
      ImmediateChangeTo<Starting>(machine);
      break;
    case LifecycleState::kRunning:
      ImmediateChangeTo<Running>(machine);
      break;
    case LifecycleState::kStopping:
      ImmediateChangeTo<Stopping>(machine);
      break;
    case LifecycleState::kFault:
      if (fault_substate == FaultSubstate::kLatched) {
        ImmediateChangeTo<FaultLatched>(machine);
      } else {
        ImmediateChangeTo<FaultRecovering>(machine);
      }
      break;
  }
}

}  // namespace

struct DeviceStateMachine::Impl {
  FsmContext ctx;
  FSM::Instance machine;

  explicit Impl(StateSnapshot* snapshot_ptr) noexcept : ctx{snapshot_ptr}, machine{ctx} {}
};

DeviceStateMachine::DeviceStateMachine() : impl_(std::make_unique<Impl>(&snapshot_)) {}

DeviceStateMachine::~DeviceStateMachine() = default;

DeviceStateMachine::DeviceStateMachine(const DeviceStateMachine& other)
    : snapshot_(other.snapshot_), impl_(std::make_unique<Impl>(&snapshot_)) {
  const FaultSubstate saved_sub = snapshot_.fault_substate;
  SyncMachineToState(impl_->machine, snapshot_.lifecycle, saved_sub);
  snapshot_.fault_substate =
      (snapshot_.lifecycle == LifecycleState::kFault) ? saved_sub : FaultSubstate::kNone;
}

DeviceStateMachine& DeviceStateMachine::operator=(const DeviceStateMachine& other) {
  if (this == &other) {
    return *this;
  }
  snapshot_ = other.snapshot_;
  if (!impl_) {
    impl_ = std::make_unique<Impl>(&snapshot_);
  }
  const FaultSubstate saved_sub = snapshot_.fault_substate;
  SyncMachineToState(impl_->machine, snapshot_.lifecycle, saved_sub);
  snapshot_.fault_substate =
      (snapshot_.lifecycle == LifecycleState::kFault) ? saved_sub : FaultSubstate::kNone;
  return *this;
}

DeviceStateMachine::DeviceStateMachine(DeviceStateMachine&& other) noexcept
    : snapshot_(std::move(other.snapshot_)), impl_(std::move(other.impl_)) {
  if (impl_) {
    impl_->ctx.snapshot = &snapshot_;
  }
}

DeviceStateMachine& DeviceStateMachine::operator=(DeviceStateMachine&& other) noexcept {
  if (this == &other) {
    return *this;
  }
  snapshot_ = std::move(other.snapshot_);
  impl_ = std::move(other.impl_);
  if (impl_) {
    impl_->ctx.snapshot = &snapshot_;
  }
  return *this;
}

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
  if (!impl_) {
    impl_ = std::make_unique<Impl>(&snapshot_);
    const FaultSubstate saved_sub = snapshot_.fault_substate;
    SyncMachineToState(impl_->machine, snapshot_.lifecycle, saved_sub);
    snapshot_.fault_substate =
        (snapshot_.lifecycle == LifecycleState::kFault) ? saved_sub : FaultSubstate::kNone;
  }

  const LifecycleState prev = snapshot_.lifecycle;
  const FaultSubstate prev_sub = snapshot_.fault_substate;

  impl_->ctx.snapshot = &snapshot_;
  impl_->ctx.accepted = false;
  impl_->ctx.action_summary = "rejected";
  impl_->ctx.health_policy = HealthPolicy::kPreserve;

  impl_->machine.react(DaqEvent{event});

  if (!impl_->ctx.accepted) {
    return MakeRejected(snapshot_);
  }

  switch (impl_->ctx.health_policy) {
    case HealthPolicy::kPreserve:
      break;
    case HealthPolicy::kOk:
      snapshot_.sticky_fault = false;
      break;
    case HealthPolicy::kFault:
      snapshot_.sticky_fault = true;
      break;
  }

  snapshot_.health = snapshot_.CompositeHealth();

  TransitionResult out{};
  out.accepted = true;
  out.previous = prev;
  out.previous_fault_substate = prev_sub;
  out.next = snapshot_.lifecycle;
  out.next_fault_substate = snapshot_.fault_substate;
  out.health = snapshot_.health;
  out.action_summary = impl_->ctx.action_summary;
  return out;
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
  if (impl_) {
    impl_->ctx.snapshot = &snapshot_;
    SyncMachineToState(impl_->machine, state, fault_substate);
    snapshot_.lifecycle = state;
    snapshot_.fault_substate = (state == LifecycleState::kFault) ? fault_substate
                                                                 : FaultSubstate::kNone;
  }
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
