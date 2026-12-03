#include <array>
#include <cstddef>
#include <cstdlib>
#include <iostream>
#include <string_view>

#include "daq_device_fsm_contract.hh"
#include "muon/daq/core/device_state_machine.hh"
#include "muon/daq/hardware/board_adapter.hh"
#include "muon/daq/hardware/fx3_protocol.hh"

namespace {

using muon::daq::ByteSpan;
using muon::daq::ContinuityState;
using muon::daq::DecodeFx3StatusFrame;
using muon::daq::DeviceStateMachine;
using muon::daq::Event;
using muon::daq::FaultSubstate;
using muon::daq::Fx3Gen1Capabilities;
using muon::daq::Health;
using muon::daq::LifecycleState;
using muon::daq::LinkState;
using muon::daq::StatusFrame;
using muon::daq::StorageState;
using muon::daq::ValidateFx3StatusFrame;
using muon::daq::ValidateStatusFrame;
using muon::daq::contract_test::ExpectedHealth;
using muon::daq::contract_test::GuardKind;
using muon::daq::contract_test::kCommandAcceptance;
using muon::daq::contract_test::kContractDefaultRecoveryBudget;
using muon::daq::contract_test::kContractInitialFaultSubstate;
using muon::daq::contract_test::kContractInitialState;
using muon::daq::contract_test::kContractStatusTimeoutMs;
using muon::daq::contract_test::kEvents;
using muon::daq::contract_test::kFaultSubstates;
using muon::daq::contract_test::kFx3ProfileAlignAvoidBytes;
using muon::daq::contract_test::kFx3ProfileDecodeErrorOp;
using muon::daq::contract_test::kFx3ProfileHeaderByte;
using muon::daq::contract_test::kFx3ProfilePreservesVolatileOnStop;
using muon::daq::contract_test::kFx3ProfileTailByte;
using muon::daq::contract_test::kStates;
using muon::daq::contract_test::kTransitions;

struct StateProfile {
  LifecycleState state;
  FaultSubstate substate;
};

constexpr std::array<StateProfile, 10> kReachableStateProfiles = {{
    {LifecycleState::kDisconnected, FaultSubstate::kNone},
    {LifecycleState::kInitializing, FaultSubstate::kNone},
    {LifecycleState::kStandby, FaultSubstate::kNone},
    {LifecycleState::kConfiguring, FaultSubstate::kNone},
    {LifecycleState::kReady, FaultSubstate::kNone},
    {LifecycleState::kStarting, FaultSubstate::kNone},
    {LifecycleState::kRunning, FaultSubstate::kNone},
    {LifecycleState::kStopping, FaultSubstate::kNone},
    {LifecycleState::kFault, FaultSubstate::kRecovering},
    {LifecycleState::kFault, FaultSubstate::kLatched},
}};

void ConfigureGuard(DeviceStateMachine& fsm,
                    LifecycleState state,
                    FaultSubstate substate,
                    GuardKind guard) {
  const Health base_health = (state == LifecycleState::kFault) ? Health::kFault : Health::kOk;
  fsm.ResetToState(state, substate, base_health, false);

  switch (guard) {
    case GuardKind::kNone:
    case GuardKind::kInFaultRecovering:
    case GuardKind::kInFaultLatched:
      break;
    case GuardKind::kFreshConfigReady:
      fsm.SetRearmVolatileOnly(false);
      break;
    case GuardKind::kPostStopRearmRequired:
      fsm.SetRearmVolatileOnly(true);
      break;
    case GuardKind::kInFaultRecoveringBudgetRemaining:
      fsm.SetRecoveryBudget(0, 3);
      break;
    case GuardKind::kInFaultRecoveringBudgetExhausted:
      fsm.SetRecoveryBudget(2, 3);
      break;
  }
}

bool HasAnyTransition(LifecycleState from, FaultSubstate from_substate, Event event) {
  for (const auto& t : kTransitions) {
    if (t.from == from && t.from_substate == from_substate && t.event == event) {
      return true;
    }
  }
  return false;
}

}  // namespace

int main() {
  // 1. Initial state & contract parameter checks (DAQ-7, DAQ-8, DAQ-16).
  DeviceStateMachine initial_fsm;
  if (initial_fsm.snapshot().lifecycle != kContractInitialState ||
      initial_fsm.snapshot().fault_substate != kContractInitialFaultSubstate) {
    std::cerr << "initial state or fault_substate mismatch\n";
    return EXIT_FAILURE;
  }
  if (muon::daq::kDefaultStatusTimeout.count() != kContractStatusTimeoutMs) {
    std::cerr << "DAQ-7 status timeout mismatch\n";
    return EXIT_FAILURE;
  }
  if (muon::daq::kDefaultRecoveryBudget != kContractDefaultRecoveryBudget) {
    std::cerr << "DAQ-8 recovery budget mismatch\n";
    return EXIT_FAILURE;
  }

  // 2. Verify state, fault_substate, and event string mappings match daq_device.yaml.
  for (const auto& s : kStates) {
    if (DeviceStateMachine::ToString(s.state) != s.id ||
        DeviceStateMachine::ParseState(s.id) != s.state) {
      std::cerr << "state string/parse mismatch for " << s.id << "\n";
      return EXIT_FAILURE;
    }
  }
  for (const auto& fs : kFaultSubstates) {
    if (DeviceStateMachine::ToString(fs.substate) != fs.id ||
        DeviceStateMachine::ParseFaultSubstate(fs.id) != fs.substate) {
      std::cerr << "fault_substate string/parse mismatch for " << fs.id << "\n";
      return EXIT_FAILURE;
    }
  }
  for (const auto& e : kEvents) {
    if (DeviceStateMachine::ToString(e.event) != e.id ||
        DeviceStateMachine::ParseEvent(e.id) != e.event) {
      std::cerr << "event string/parse mismatch for " << e.id << "\n";
      return EXIT_FAILURE;
    }
  }

  // 3. Verify every permitted transition row in daq_device.yaml (v2).
  std::size_t verified_permitted = 0;
  for (const auto& spec : kTransitions) {
    DeviceStateMachine fsm;
    ConfigureGuard(fsm, spec.from, spec.from_substate, spec.guard);
    const Health before_health = fsm.snapshot().health;
    const auto result = fsm.Handle(spec.event);

    if (!result.accepted ||
        result.previous != spec.from ||
        result.previous_fault_substate != spec.from_substate ||
        result.next != spec.to ||
        result.next_fault_substate != spec.to_substate ||
        result.action_summary != spec.primary_action) {
      std::cerr << "permitted transition failed: from="
                << DeviceStateMachine::ToString(spec.from) << "("
                << DeviceStateMachine::ToString(spec.from_substate) << ")"
                << " event=" << DeviceStateMachine::ToString(spec.event)
                << " got accepted=" << result.accepted
                << " next=" << DeviceStateMachine::ToString(result.next) << "("
                << DeviceStateMachine::ToString(result.next_fault_substate) << ")"
                << " action=" << result.action_summary << "\n";
      return EXIT_FAILURE;
    }

    Health expected_health = before_health;
    if (spec.health == ExpectedHealth::kOk) {
      expected_health = Health::kOk;
    } else if (spec.health == ExpectedHealth::kFault) {
      expected_health = Health::kFault;
    }
    if (result.health != expected_health) {
      std::cerr << "health mismatch on transition: from="
                << DeviceStateMachine::ToString(spec.from)
                << " event=" << DeviceStateMachine::ToString(spec.event) << "\n";
      return EXIT_FAILURE;
    }
    ++verified_permitted;
  }

  // 4. Verify every unpermitted (state, fault_substate, event) tuple is rejected.
  std::size_t verified_rejected = 0;
  for (const auto& profile : kReachableStateProfiles) {
    for (const auto& e : kEvents) {
      if (e.kind == "health") {
        continue;
      }
      if (HasAnyTransition(profile.state, profile.substate, e.event)) {
        continue;
      }
      DeviceStateMachine fsm;
      const Health base_health =
          (profile.state == LifecycleState::kFault) ? Health::kFault : Health::kOk;
      fsm.ResetToState(profile.state, profile.substate, base_health, false);
      const auto result = fsm.Handle(e.event);
      if (result.accepted ||
          result.previous != profile.state ||
          result.next != profile.state ||
          result.next_fault_substate != profile.substate ||
          result.action_summary != "rejected") {
        std::cerr << "expected rejection failed: state="
                  << DeviceStateMachine::ToString(profile.state) << "("
                  << DeviceStateMachine::ToString(profile.substate) << ")"
                  << " event=" << e.id << "\n";
        return EXIT_FAILURE;
      }
      ++verified_rejected;
    }
  }

  // 5. Verify 10x7 command acceptance matrix from daq_device.yaml (DAQ-14).
  for (const auto& cell : kCommandAcceptance) {
    DeviceStateMachine fsm;
    const Health base_health =
        (cell.state == LifecycleState::kFault) ? Health::kFault : Health::kOk;
    fsm.ResetToState(cell.state, cell.fault_substate, base_health, false);
    const auto result = fsm.Handle(cell.command);
    if (result.accepted != cell.accepted) {
      std::cerr << "command_acceptance mismatch: state="
                << DeviceStateMachine::ToString(cell.state) << "("
                << DeviceStateMachine::ToString(cell.fault_substate) << ")"
                << " cmd=" << DeviceStateMachine::ToString(cell.command)
                << " expected=" << cell.accepted << " got=" << result.accepted << "\n";
      return EXIT_FAILURE;
    }
  }

  // 6. Verify orthogonal dimensions & CompositeHealth() non-clobbering (DAQ-13).
  for (const auto& profile : kReachableStateProfiles) {
    DeviceStateMachine fsm;
    const Health base_health =
        (profile.state == LifecycleState::kFault) ? Health::kFault : Health::kOk;
    fsm.ResetToState(profile.state, profile.substate, base_health, false);

    const auto deg = fsm.Handle(Event::kConsumerDegraded);
    if (!deg.accepted || deg.next != profile.state || !fsm.snapshot().degraded ||
        deg.action_summary != "mark_degraded") {
      std::cerr << "consumer_degraded failed in state "
                << DeviceStateMachine::ToString(profile.state) << "\n";
      return EXIT_FAILURE;
    }
    const Health expected_deg =
        (base_health == Health::kFault) ? Health::kFault : Health::kDegraded;
    if (fsm.snapshot().health != expected_deg) {
      std::cerr << "degraded health mismatch in state "
                << DeviceStateMachine::ToString(profile.state) << "\n";
      return EXIT_FAILURE;
    }

    const auto res = fsm.Handle(Event::kConsumerRestored);
    if (!res.accepted || res.next != profile.state || fsm.snapshot().degraded ||
        res.action_summary != "clear_degraded" || fsm.snapshot().health != base_health) {
      std::cerr << "consumer_restored failed in state "
                << DeviceStateMachine::ToString(profile.state) << "\n";
      return EXIT_FAILURE;
    }
  }

  // Verify transitions with health=ok do NOT clobber active degradation or low storage watermark.
  {
    DeviceStateMachine fsm;
    fsm.ResetToState(LifecycleState::kConfiguring, FaultSubstate::kNone, Health::kOk, true);
    fsm.SetStorageState(StorageState::kLowWatermark);
    fsm.SetContinuityState(ContinuityState::kGapsDetected);
    const auto r = fsm.Handle(Event::kWorkflowSucceeded);
    if (!r.accepted || r.next != LifecycleState::kReady || r.health != Health::kDegraded) {
      std::cerr << "health=ok transition clobbered orthogonal degraded dimensions\n";
      return EXIT_FAILURE;
    }
    fsm.MarkDegraded(false);
    fsm.SetStorageState(StorageState::kRecording);
    if (fsm.snapshot().health != Health::kDegraded) {
      std::cerr << "continuity gap should keep health degraded\n";
      return EXIT_FAILURE;
    }
    fsm.SetContinuityState(ContinuityState::kClean);
    if (fsm.snapshot().health != Health::kOk) {
      std::cerr << "clearing all degraded dimensions should restore Health::kOk\n";
      return EXIT_FAILURE;
    }
  }

  // 7. Verify post-stop restart (rearm_volatile_only) vs full config_req (DAQ-14).
  {
    DeviceStateMachine fsm;
    if (!fsm.Handle(Event::kConnectRequested).accepted ||
        fsm.Handle(Event::kWorkflowStep).next != LifecycleState::kInitializing ||
        fsm.Handle(Event::kWorkflowSucceeded).next != LifecycleState::kStandby) {
      std::cerr << "connect -> initializing -> standby failed\n";
      return EXIT_FAILURE;
    }
    if (!fsm.Handle(Event::kConfigRequested).accepted ||
        fsm.Handle(Event::kWorkflowStep).next != LifecycleState::kConfiguring ||
        fsm.Handle(Event::kWorkflowSucceeded).next != LifecycleState::kReady ||
        fsm.snapshot().rearm_volatile_only) {
      std::cerr << "fresh configuring -> ready should leave rearm_volatile_only=false\n";
      return EXIT_FAILURE;
    }
    const auto fresh_start = fsm.Handle(Event::kStartRequested);
    if (!fresh_start.accepted || fresh_start.action_summary != "begin_start_workflow" ||
        fsm.Handle(Event::kWorkflowSucceeded).next != LifecycleState::kRunning) {
      std::cerr << "fresh start_req -> starting -> running failed\n";
      return EXIT_FAILURE;
    }
    if (!fsm.Handle(Event::kStopRequested).accepted ||
        fsm.Handle(Event::kWorkflowSucceeded).next != LifecycleState::kReady ||
        !fsm.snapshot().rearm_volatile_only) {
      std::cerr << "clean stopping -> ready must set rearm_volatile_only=true\n";
      return EXIT_FAILURE;
    }
    const auto rearm_start = fsm.Handle(Event::kStartRequested);
    if (!rearm_start.accepted || rearm_start.action_summary != "begin_rearm_start_workflow") {
      std::cerr << "post-stop start_req must select begin_rearm_start_workflow\n";
      return EXIT_FAILURE;
    }
    // Stop again to ready, then verify config_req clears rearm_volatile_only and runs full config.
    if (!fsm.Handle(Event::kStopRequested).accepted ||
        fsm.Handle(Event::kWorkflowSucceeded).next != LifecycleState::kReady) {
      std::cerr << "second stop -> ready failed\n";
      return EXIT_FAILURE;
    }
    const auto full_reconfig = fsm.Handle(Event::kConfigRequested);
    if (!full_reconfig.accepted ||
        full_reconfig.action_summary != "begin_full_config_workflow" ||
        fsm.snapshot().rearm_volatile_only) {
      std::cerr << "config_req from post-stop ready must run full config and clear rearm flag\n";
      return EXIT_FAILURE;
    }
  }

  // 8. Verify stopping failure arms recovery (no deadlock), retry exhaustion latches,
  //    and storage_full latches until operator reset_req (DAQ-8, DAQ-15).
  {
    DeviceStateMachine fsm;
    fsm.ResetToState(LifecycleState::kStopping);
    const auto stop_fail = fsm.Handle(Event::kWorkflowTimeout);
    if (!stop_fail.accepted ||
        stop_fail.next != LifecycleState::kFault ||
        stop_fail.next_fault_substate != FaultSubstate::kRecovering ||
        stop_fail.action_summary != "begin_recover_workflow") {
      std::cerr << "stopping timeout must arm begin_recover_workflow in fault(recovering)\n";
      return EXIT_FAILURE;
    }
    // Exhaust 3-attempt recovery budget -> fault(latched).
    if (fsm.Handle(Event::kWorkflowTimeout).next_fault_substate != FaultSubstate::kRecovering ||
        fsm.Handle(Event::kWorkflowFailed).next_fault_substate != FaultSubstate::kRecovering ||
        fsm.Handle(Event::kWorkflowTimeout).next_fault_substate != FaultSubstate::kLatched) {
      std::cerr << "recovery budget exhaustion must latch in fault(latched)\n";
      return EXIT_FAILURE;
    }
    // Operator reset_req re-arms recovery -> workflow_ok restores standby.
    if (fsm.Handle(Event::kResetRequested).next_fault_substate != FaultSubstate::kRecovering ||
        fsm.Handle(Event::kWorkflowSucceeded).next != LifecycleState::kStandby ||
        fsm.snapshot().health != Health::kOk) {
      std::cerr << "reset_req from fault(latched) -> standby recovery failed\n";
      return EXIT_FAILURE;
    }

    // Verify storage_full from running latches fault and clears via reset_req -> workflow_ok.
    fsm.ResetToState(LifecycleState::kRunning);
    const auto full = fsm.Handle(Event::kStorageFull);
    if (!full.accepted || full.next != LifecycleState::kFault ||
        full.next_fault_substate != FaultSubstate::kLatched ||
        fsm.snapshot().storage_state != StorageState::kFull) {
      std::cerr << "storage_full in running must latch fault(latched)\n";
      return EXIT_FAILURE;
    }
    if (!fsm.Handle(Event::kResetRequested).accepted ||
        fsm.Handle(Event::kWorkflowSucceeded).next != LifecycleState::kStandby ||
        fsm.snapshot().health != Health::kOk) {
      std::cerr << "storage_full reset_req recovery failed\n";
      return EXIT_FAILURE;
    }
  }

  // 9. Verify FX3 Gen1 target profile & status frame validation rules (DAQ-9, fx3/gen1/profile.yaml).
  {
    constexpr auto caps = Fx3Gen1Capabilities();
    if (caps.command_align_avoid_bytes != kFx3ProfileAlignAvoidBytes ||
        caps.preserves_volatile_on_stop != kFx3ProfilePreservesVolatileOnStop) {
      std::cerr << "Fx3Gen1Capabilities mismatch against fx3/gen1/profile.yaml\n";
      return EXIT_FAILURE;
    }

    const std::array<std::byte, 4> raw_ok = {
        static_cast<std::byte>(kFx3ProfileHeaderByte),
        static_cast<std::byte>(0x01),
        static_cast<std::byte>(0x07),
        static_cast<std::byte>(kFx3ProfileTailByte),
    };
    const StatusFrame decoded = DecodeFx3StatusFrame(ByteSpan{raw_ok.data(), raw_ok.size()});
    if (!decoded.decode_ok || !ValidateFx3StatusFrame(decoded, 0x01, 0xFF)) {
      std::cerr << "DecodeFx3StatusFrame / ValidateFx3StatusFrame valid 0x01 check failed\n";
      return EXIT_FAILURE;
    }
    if (ValidateStatusFrame(StatusFrame{0x01, 0x07, false}, 0x01, 0xFF) ||
        ValidateStatusFrame(StatusFrame{kFx3ProfileDecodeErrorOp, 0x07, true}, 0x01, 0xFF) ||
        ValidateStatusFrame(StatusFrame{0x02, 0x07, true}, 0x01, 0xFF) ||
        ValidateStatusFrame(StatusFrame{0x01, 0x00, true}, 0x01, 0xFF) ||
        !ValidateStatusFrame(StatusFrame{0x04, 0x07, true}, 0x04, 0x05) ||
        ValidateStatusFrame(StatusFrame{0x04, 0x04, true}, 0x04, 0x05) ||
        !ValidateStatusFrame(StatusFrame{0x81, 0x03, true}, 0x81, 0x00) ||
        ValidateStatusFrame(StatusFrame{0x81, 0x00, true}, 0x81, 0x00) ||
        ValidateStatusFrame(StatusFrame{0x08, 0x07, true}, 0x08, 0xFF)) {
      std::cerr << "DAQ-9 FX3 status frame validation rule check failed\n";
      return EXIT_FAILURE;
    }
  }

  std::cout << "state_machine_smoke ok (permitted=" << verified_permitted
            << ", rejected=" << verified_rejected << ")\n";
  return EXIT_SUCCESS;
}
