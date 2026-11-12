#!/usr/bin/env python3
"""Generate C++ contract test expectations from core/contracts/science/fsm/daq_device.yaml."""

from __future__ import annotations

import pathlib
import sys
import yaml


def fail(msg: str) -> None:
    print(f"generate_fsm_contract_header.py: error: {msg}", file=sys.stderr)
    sys.exit(1)


def main() -> int:
    if len(sys.argv) != 3:
        fail("usage: generate_fsm_contract_header.py <input_yaml> <output_hh>")

    yaml_path = pathlib.Path(sys.argv[1])
    out_path = pathlib.Path(sys.argv[2])

    data = yaml.safe_load(yaml_path.read_text(encoding="utf-8"))
    if data.get("contract") != "daq_device_fsm":
        fail("unexpected contract name")

    states = data["states"]
    events = data["events"]
    guards = {g["id"] for g in data["guards"]}
    actions = set(data["actions"])

    state_map = {s["id"]: s["cpp_enum"] for s in states}
    event_map = {e["id"]: e["cpp_enum"] for e in events}
    user_commands = [e["id"] for e in events if e["kind"] == "user_command"]

    if data["initial_state"] not in state_map:
        fail(f"initial_state {data['initial_state']} not in states")

    transitions = data["transitions"]
    for t in transitions:
        if t["from"] not in state_map:
            fail(f"unknown from state: {t['from']}")
        if t["to"] not in state_map:
            fail(f"unknown to state: {t['to']}")
        if t["event"] not in event_map:
            fail(f"unknown event: {t['event']}")
        if t["guard"] not in guards:
            fail(f"unknown guard: {t['guard']}")
        for a in t["actions"]:
            if a not in actions:
                fail(f"unknown action: {a}")
        if t["health"] not in ("preserve", "ok", "fault"):
            fail(f"invalid health policy: {t['health']}")

    acceptance = data["command_acceptance"]
    for s_id in state_map:
        if s_id not in acceptance:
            fail(f"state {s_id} missing from command_acceptance")
        for cmd_id in user_commands:
            val = acceptance[s_id].get(cmd_id)
            if val not in ("accept", "reject"):
                fail(f"command_acceptance[{s_id}][{cmd_id}] must be accept or reject, got {val}")

    params = data["parameters"]
    sv = data["status_validation"]

    lines: list[str] = [
        "// Generated from core/contracts/science/fsm/daq_device.yaml. Do not edit.",
        "#pragma once",
        "",
        "#include <array>",
        "#include <cstddef>",
        "#include <cstdint>",
        "#include <string_view>",
        "",
        '#include "muon/daq/core/device_state_machine.hh"',
        "",
        "namespace muon::daq::contract_test {",
        "",
        f"inline constexpr int kContractStatusTimeoutMs = {int(params['status_timeout_ms'])};",
        f"inline constexpr std::size_t kContractDefaultRecoveryBudget = {int(params['default_recovery_budget'])};",
        f"inline constexpr std::uint8_t kContractStatusHeaderByte = 0x{int(sv['header_byte']):02X};",
        f"inline constexpr std::uint8_t kContractStatusTailByte = 0x{int(sv['tail_byte']):02X};",
        f"inline constexpr std::uint8_t kContractDecodeErrorOp = 0x{int(sv['decode_error_op']):02X};",
        f"inline constexpr LifecycleState kContractInitialState = LifecycleState::{state_map[data['initial_state']]};",
        "",
        "struct StateSpec {",
        "  std::string_view id;",
        "  LifecycleState state;",
        "};",
        "",
        f"inline constexpr std::array<StateSpec, {len(states)}> kStates = {{{{",
    ]
    for s in states:
        lines.append(f'    {{"{s["id"]}", LifecycleState::{s["cpp_enum"]}}},')
    lines += [
        "}};",
        "",
        "struct EventSpec {",
        "  std::string_view id;",
        "  Event event;",
        "  std::string_view kind;",
        "};",
        "",
        f"inline constexpr std::array<EventSpec, {len(events)}> kEvents = {{{{",
    ]
    for e in events:
        lines.append(f'    {{"{e["id"]}", Event::{e["cpp_enum"]}, "{e["kind"]}"}},')
    lines += [
        "}};",
        "",
        "enum class GuardKind {",
        "  kDefault,",
        "  kMoreConfigPending,",
        "  kAllConfigApplied,",
        "  kRecoveryBudgetRemaining,",
        "  kRecoveryBudgetExhausted,",
        "};",
        "",
        "enum class ExpectedHealth {",
        "  kPreserve,",
        "  kOk,",
        "  kFault,",
        "};",
        "",
        "struct TransitionSpec {",
        "  LifecycleState from;",
        "  Event event;",
        "  GuardKind guard;",
        "  LifecycleState to;",
        "  std::string_view primary_action;",
        "  ExpectedHealth health;",
        "};",
        "",
        f"inline constexpr std::array<TransitionSpec, {len(transitions)}> kTransitions = {{{{",
    ]

    guard_cpp = {
        "none": "GuardKind::kDefault",
        "transport_open": "GuardKind::kDefault",
        "no_command_in_flight": "GuardKind::kDefault",
        "run_config_valid": "GuardKind::kDefault",
        "more_config_commands_pending": "GuardKind::kMoreConfigPending",
        "all_required_config_applied": "GuardKind::kAllConfigApplied",
        "recovery_budget_remaining": "GuardKind::kRecoveryBudgetRemaining",
        "recovery_budget_exhausted": "GuardKind::kRecoveryBudgetExhausted",
    }
    health_cpp = {
        "preserve": "ExpectedHealth::kPreserve",
        "ok": "ExpectedHealth::kOk",
        "fault": "ExpectedHealth::kFault",
    }

    for t in transitions:
        lines.append(
            f"    {{LifecycleState::{state_map[t['from']]}, "
            f"Event::{event_map[t['event']]}, "
            f"{guard_cpp[t['guard']]}, "
            f"LifecycleState::{state_map[t['to']]}, "
            f'"{t["primary_action"]}", '
            f"{health_cpp[t['health']]}}},"
        )
    lines += [
        "}};",
        "",
        "struct CommandAcceptanceSpec {",
        "  LifecycleState state;",
        "  Event command;",
        "  bool accepted;",
        "};",
        "",
        f"inline constexpr std::array<CommandAcceptanceSpec, {len(states) * len(user_commands)}> kCommandAcceptance = {{{{",
    ]
    for s in states:
        s_id = s["id"]
        for cmd_id in user_commands:
            acc = "true" if acceptance[s_id][cmd_id] == "accept" else "false"
            lines.append(
                f"    {{LifecycleState::{s['cpp_enum']}, Event::{event_map[cmd_id]}, {acc}}},"
            )
    lines += [
        "}};",
        "",
        "}  // namespace muon::daq::contract_test",
        "",
    ]

    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text("\n".join(lines), encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
