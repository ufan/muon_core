#include <cstdlib>
#include <iostream>
#include <optional>
#include <string_view>

#include "daq_device_fsm_contract.hh"
#include "muon/daq/core/device_state_machine.hh"

namespace {

using muon::daq::DeviceStateMachine;
using muon::daq::Event;
using muon::daq::Health;
using muon::daq::LifecycleState;
using muon::daq::StatusFrame;
using muon::daq::ValidateStatusFrame;
using muon::daq::contract_test::ExpectedHealth;
using muon::daq::contract_test::GuardKind;
using muon::daq::contract_test::kCommandAcceptance;
using muon::daq::contract_test::kContractDecodeErrorOp;
using muon::daq::contract_test::kContractDefaultRecoveryBudget;
using muon::daq::contract_test::kContractInitialState;
using muon::daq::contract_test::kContractStatusTimeoutMs;
using muon::daq::contract_test::kEvents;
using muon::daq::contract_test::kStates;
using muon::daq::contract_test::kTransitions;
using muon::daq::contract_test::TransitionSpec;

bool ConfigureGuard(DeviceStateMachine& fsm, LifecycleState state, Event event, GuardKind guard) {
  const Health initial_health =
      (state == LifecycleState::kFaultRecovery) ? Health::kFault : Health::kOk;
  fsm.ResetToState(state, initial_health, false);

  switch (guard) {
    case GuardKind::kDefault:
      if (state == LifecycleState::kConfiguring && event == Event::kStatusOk) {
        return false;
      }
      if (state == LifecycleState::kFaultRecovery &&
          (event == Event::kStatusTimeout || event == Event::kStatusError)) {
        return false;
      }
      return true;
    case GuardKind::kMoreConfigPending:
      fsm.SetPendingConfigCommands(2);
      return true;
    case GuardKind::kAllConfigApplied:
      fsm.SetPendingConfigCommands(1);
      return true;
    case GuardKind::kRecoveryBudgetRemaining:
      fsm.SetRecoveryBudget(0, 3);
      return true;
    case GuardKind::kRecoveryBudgetExhausted:
      fsm.SetRecoveryBudget(2, 3);
      return true;
  }
  return false;
}

std::optional<TransitionSpec> FindTransition(LifecycleState from, Event event, GuardKind guard) {
  for (const auto& t : kTransitions) {
    if (t.from == from && t.event == event && t.guard == guard) {
      return t;
    }
  }
  return std::nullopt;
}

bool HasAnyTransition(LifecycleState from, Event event) {
  for (const auto& t : kTransitions) {
    if (t.from == from && t.event == event) {
      return true;
    }
  }
  return false;
}

}  // namespace

int main() {
  DeviceStateMachine initial_fsm;
  if (initial_fsm.snapshot().lifecycle != kContractInitialState) {
    std::cerr << "initial state mismatch\n";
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

  // Verify state and event string mappings match daq_device.yaml.
  for (const auto& s : kStates) {
    if (DeviceStateMachine::ToString(s.state) != s.id) {
      std::cerr << "state ToString mismatch for " << s.id << "\n";
      return EXIT_FAILURE;
    }
    if (DeviceStateMachine::ParseState(s.id) != s.state) {
      std::cerr << "ParseState mismatch for " << s.id << "\n";
      return EXIT_FAILURE;
    }
  }
  for (const auto& e : kEvents) {
    if (DeviceStateMachine::ToString(e.event) != e.id) {
      std::cerr << "event ToString mismatch for " << e.id << "\n";
      return EXIT_FAILURE;
    }
    if (DeviceStateMachine::ParseEvent(e.id) != e.event) {
      std::cerr << "ParseEvent mismatch for " << e.id << "\n";
      return EXIT_FAILURE;
    }
  }

  // Verify every permitted transition row in daq_device.yaml.
  std::size_t verified_permitted = 0;
  for (const auto& spec : kTransitions) {
    DeviceStateMachine fsm;
    ConfigureGuard(fsm, spec.from, spec.event, spec.guard);
    const Health before_health = fsm.snapshot().health;
    const auto result = fsm.Handle(spec.event);

    if (!result.accepted || result.previous != spec.from || result.next != spec.to ||
        result.action_summary != spec.primary_action) {
      std::cerr << "permitted transition failed: from="
                << DeviceStateMachine::ToString(spec.from)
                << " event=" << DeviceStateMachine::ToString(spec.event)
                << " got accepted=" << result.accepted
                << " next=" << DeviceStateMachine::ToString(result.next)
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

  // Verify every unpermitted (state, event) pair is rejected.
  std::size_t verified_rejected = 0;
  for (const auto& s : kStates) {
    for (const auto& e : kEvents) {
      if (e.kind == "health") {
        continue;
      }
      if (HasAnyTransition(s.state, e.event)) {
        continue;
      }
      DeviceStateMachine fsm;
      const Health initial_health =
          (s.state == LifecycleState::kFaultRecovery) ? Health::kFault : Health::kOk;
      fsm.ResetToState(s.state, initial_health, false);
      const auto result = fsm.Handle(e.event);
      if (result.accepted || result.previous != s.state || result.next != s.state ||
          result.action_summary != "rejected") {
        std::cerr << "expected rejection failed: state=" << s.id << " event=" << e.id << "\n";
        return EXIT_FAILURE;
      }
      ++verified_rejected;
    }
  }

  // Verify command acceptance matrix from daq_device.yaml.
  for (const auto& cell : kCommandAcceptance) {
    DeviceStateMachine fsm;
    fsm.ResetToState(cell.state);
    const auto result = fsm.Handle(cell.command);
    if (result.accepted != cell.accepted) {
      std::cerr << "command_acceptance mismatch: state="
                << DeviceStateMachine::ToString(cell.state)
                << " cmd=" << DeviceStateMachine::ToString(cell.command)
                << " expected=" << cell.accepted << " got=" << result.accepted << "\n";
      return EXIT_FAILURE;
    }
  }

  // Verify orthogonal degraded flag across all lifecycle states (DAQ-13).
  for (const auto& s : kStates) {
    DeviceStateMachine fsm;
    const Health base_health =
        (s.state == LifecycleState::kFaultRecovery) ? Health::kFault : Health::kOk;
    fsm.ResetToState(s.state, base_health, false);

    const auto deg = fsm.Handle(Event::kConsumerDegraded);
    if (!deg.accepted || deg.next != s.state || !fsm.snapshot().degraded ||
        deg.action_summary != "mark_degraded") {
      std::cerr << "consumer_degraded failed in state " << s.id << "\n";
      return EXIT_FAILURE;
    }
    const Health expected_deg_health =
        (base_health == Health::kFault) ? Health::kFault : Health::kDegraded;
    if (fsm.snapshot().health != expected_deg_health) {
      std::cerr << "degraded health mismatch in state " << s.id << "\n";
      return EXIT_FAILURE;
    }

    const auto res = fsm.Handle(Event::kConsumerRestored);
    if (!res.accepted || res.next != s.state || fsm.snapshot().degraded ||
        res.action_summary != "clear_degraded" || fsm.snapshot().health != base_health) {
      std::cerr << "consumer_restored failed in state " << s.id << "\n";
      return EXIT_FAILURE;
    }
  }

  // Verify multi-step configuration sequence and bounded recovery retry loop (DAQ-8).
  {
    DeviceStateMachine fsm;
    fsm.ResetToState(LifecycleState::kLinkReady);
    fsm.SetPendingConfigCommands(3);
    if (!fsm.Handle(Event::kConfigRequested).accepted ||
        fsm.snapshot().lifecycle != LifecycleState::kConfiguring) {
      std::cerr << "enter configuring failed\n";
      return EXIT_FAILURE;
    }
    auto r1 = fsm.Handle(Event::kStatusOk);
    auto r2 = fsm.Handle(Event::kStatusOk);
    auto r3 = fsm.Handle(Event::kStatusOk);
    if (r1.next != LifecycleState::kConfiguring || r2.next != LifecycleState::kConfiguring ||
        r3.next != LifecycleState::kReady) {
      std::cerr << "multi-step configuring sequence failed\n";
      return EXIT_FAILURE;
    }

    // Trigger fault from starting -> fault_recovery, then exhaust 3-attempt budget.
    if (!fsm.Handle(Event::kStartRequested).accepted ||
        fsm.Handle(Event::kStatusTimeout).next != LifecycleState::kFaultRecovery) {
      std::cerr << "enter fault_recovery failed\n";
      return EXIT_FAILURE;
    }
    if (fsm.Handle(Event::kStatusTimeout).next != LifecycleState::kFaultRecovery ||
        fsm.Handle(Event::kStatusError).next != LifecycleState::kFaultRecovery ||
        fsm.Handle(Event::kStatusTimeout).next != LifecycleState::kDisconnected) {
      std::cerr << "bounded recovery budget exhaustion failed\n";
      return EXIT_FAILURE;
    }
  }

  // Verify DAQ-9 status frame validation rules.
  {
    if (ValidateStatusFrame(StatusFrame{0x01, 0x07, false}, 0x01, 0xFF)) {
      std::cerr << "DAQ-9 accepted frame with decode_ok=false\n";
      return EXIT_FAILURE;
    }
    if (ValidateStatusFrame(StatusFrame{kContractDecodeErrorOp, 0x07, true}, 0x01, 0xFF)) {
      std::cerr << "DAQ-9 accepted decode error op 0x00\n";
      return EXIT_FAILURE;
    }
    if (ValidateStatusFrame(StatusFrame{0x02, 0x07, true}, 0x01, 0xFF)) {
      std::cerr << "DAQ-9 accepted mismatched op\n";
      return EXIT_FAILURE;
    }
    if (!ValidateStatusFrame(StatusFrame{0x01, 0x07, true}, 0x01, 0xFF) ||
        ValidateStatusFrame(StatusFrame{0x01, 0x00, true}, 0x01, 0xFF)) {
      std::cerr << "DAQ-9 Check(0x01) board bitmap validation failed\n";
      return EXIT_FAILURE;
    }
    if (!ValidateStatusFrame(StatusFrame{0x04, 0x07, true}, 0x04, 0x05) ||
        ValidateStatusFrame(StatusFrame{0x04, 0x04, true}, 0x04, 0x05)) {
      std::cerr << "DAQ-9 front-end ack bitmap validation failed\n";
      return EXIT_FAILURE;
    }
    if (!ValidateStatusFrame(StatusFrame{0x81, 0x03, true}, 0x81, 0x00) ||
        ValidateStatusFrame(StatusFrame{0x81, 0x00, true}, 0x81, 0x00)) {
      std::cerr << "DAQ-9 backend 0x81 validation failed\n";
      return EXIT_FAILURE;
    }
  }

  std::cout << "state_machine_smoke ok (permitted=" << verified_permitted
            << ", rejected=" << verified_rejected << ")\n";
  return EXIT_SUCCESS;
}
