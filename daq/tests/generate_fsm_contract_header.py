#!/usr/bin/env python3
"""Generate C++ contract test expectations from daq_device.yaml (v2) and fx3/gen1/profile.yaml."""

from __future__ import annotations

import pathlib
import sys
from typing import Any


def fail(msg: str) -> None:
    print(f"generate_fsm_contract_header.py: error: {msg}", file=sys.stderr)
    sys.exit(1)


def _parse_scalar(token: str) -> Any:
    token = token.strip()
    if not token:
        return ""
    if (token.startswith('"') and token.endswith('"')) or (
        token.startswith("'") and token.endswith("'")
    ):
        return token[1:-1]
    if token in ("true", "True"):
        return True
    if token in ("false", "False"):
        return False
    if token.startswith("[") and token.endswith("]"):
        inner = token[1:-1].strip()
        if not inner:
            return []
        return [_parse_scalar(part) for part in inner.split(",")]
    try:
        if token.lower().startswith("0x"):
            return int(token, 16)
        return int(token, 10)
    except ValueError:
        return token


def _strip_comment(line: str) -> str:
    in_single = False
    in_double = False
    for idx, ch in enumerate(line):
        if ch == "'" and not in_double:
            in_single = not in_single
        elif ch == '"' and not in_single:
            in_double = not in_double
        elif ch == "#" and not in_single and not in_double:
            return line[:idx]
    return line


def _stdlib_load_yaml_subset(text: str) -> dict[str, Any]:
    """Minimal indentation-based YAML subset loader for Buildroot host-Python without PyYAML."""
    clean_lines: list[tuple[int, str]] = []
    for raw in text.splitlines():
        stripped_comment = _strip_comment(raw).rstrip()
        if not stripped_comment.strip():
            continue
        indent = len(stripped_comment) - len(stripped_comment.lstrip(" "))
        clean_lines.append((indent, stripped_comment.lstrip(" ")))

    def parse_block(index: int, expected_indent: int) -> tuple[Any, int]:
        if index >= len(clean_lines):
            return {}, index
        _, first = clean_lines[index]
        if first.startswith("- "):
            items: list[Any] = []
            while index < len(clean_lines):
                ind, content = clean_lines[index]
                if ind < expected_indent or not content.startswith("- "):
                    break
                if ind > expected_indent:
                    fail(f"unexpected list indentation at: {content}")
                rest = content[2:].strip()
                index += 1
                if not rest:
                    sub, index = parse_block(index, expected_indent + 2)
                    items.append(sub)
                elif (": " in rest or rest.endswith(":")) and not (
                    rest.startswith('"') or rest.startswith("'")
                ):
                    k, v = rest.split(":", 1)
                    obj: dict[str, Any] = {}
                    v_str = v.strip()
                    if v_str:
                        obj[k.strip()] = _parse_scalar(v_str)
                    else:
                        sub, index = parse_block(index, expected_indent + 4)
                        obj[k.strip()] = sub
                    while index < len(clean_lines) and clean_lines[index][0] == expected_indent + 2:
                        _, sub_line = clean_lines[index]
                        sk, sv = sub_line.split(":", 1)
                        index += 1
                        sv_str = sv.strip()
                        if sv_str:
                            obj[sk.strip()] = _parse_scalar(sv_str)
                        else:
                            sub, index = parse_block(index, expected_indent + 4)
                            obj[sk.strip()] = sub
                    items.append(obj)
                else:
                    items.append(_parse_scalar(rest))
            return items, index

        mapping: dict[str, Any] = {}
        while index < len(clean_lines):
            ind, content = clean_lines[index]
            if ind < expected_indent or content.startswith("- "):
                break
            if ind > expected_indent:
                fail(f"unexpected mapping indentation at: {content}")
            k, v = content.split(":", 1)
            index += 1
            v_str = v.strip()
            if v_str:
                mapping[k.strip()] = _parse_scalar(v_str)
            else:
                sub, index = parse_block(index, expected_indent + 2)
                mapping[k.strip()] = sub
        return mapping, index

    parsed, next_idx = parse_block(0, 0)
    if next_idx != len(clean_lines) or not isinstance(parsed, dict):
        fail("failed to parse YAML root mapping")
    return parsed


def load_yaml(path: pathlib.Path) -> dict[str, Any]:
    raw_text = path.read_text(encoding="utf-8")
    try:
        import yaml  # type: ignore[import-not-found]

        loaded = yaml.safe_load(raw_text)
        if not isinstance(loaded, dict):
            fail(f"{path}: expected YAML root mapping")
        return loaded
    except ModuleNotFoundError:
        return _stdlib_load_yaml_subset(raw_text)


def main() -> int:
    if len(sys.argv) != 4:
        fail("usage: generate_fsm_contract_header.py <daq_device.yaml> <fx3_profile.yaml> <output_hh>")

    fsm_path = pathlib.Path(sys.argv[1])
    profile_path = pathlib.Path(sys.argv[2])
    out_path = pathlib.Path(sys.argv[3])

    data = load_yaml(fsm_path)
    profile = load_yaml(profile_path)

    if data.get("contract") != "daq_device_fsm" or int(data.get("schema_version", 0)) != 2:
        fail("expected contract=daq_device_fsm and schema_version=2")
    if data.get("scope") != "board_independent":
        fail("daq_device.yaml scope must be board_independent")
    if "status_validation" in data or "target" in data:
        fail("target-specific wire details must live in ref/<target>/profile.yaml, not daq_device.yaml")

    if profile.get("target") != "fx3/gen1":
        fail("unexpected target in fx3/gen1/profile.yaml")

    states = data["states"]
    fault_substates = data["fault_substates"]
    events = data["events"]
    guards = {g["id"] for g in data["guards"]}
    actions = set(data["actions"])

    if len(states) != 9:
        fail(f"expected 9 board-independent outer states, got {len(states)}")

    state_map = {s["id"]: s["cpp_enum"] for s in states}
    substate_map = {fs["id"]: fs["cpp_enum"] for fs in fault_substates}
    event_map = {e["id"]: e["cpp_enum"] for e in events}
    user_commands = [e["id"] for e in events if e["kind"] == "user_command"]

    if data["initial_state"] not in state_map:
        fail(f"initial_state {data['initial_state']} not in states")
    if data["initial_fault_substate"] not in substate_map:
        fail(f"initial_fault_substate {data['initial_fault_substate']} not in fault_substates")

    guard_cpp = {
        "none": "GuardKind::kNone",
        "fresh_config_ready": "GuardKind::kFreshConfigReady",
        "post_stop_rearm_required": "GuardKind::kPostStopRearmRequired",
        "in_fault_recovering": "GuardKind::kInFaultRecovering",
        "in_fault_latched": "GuardKind::kInFaultLatched",
        "in_fault_recovering_budget_remaining": "GuardKind::kInFaultRecoveringBudgetRemaining",
        "in_fault_recovering_budget_exhausted": "GuardKind::kInFaultRecoveringBudgetExhausted",
    }
    health_cpp = {
        "preserve": "ExpectedHealth::kPreserve",
        "ok": "ExpectedHealth::kOk",
        "fault": "ExpectedHealth::kFault",
    }

    transitions = data["transitions"]
    for t in transitions:
        if t["from"] not in state_map:
            fail(f"unknown from state: {t['from']}")
        if t["from_fault_substate"] not in substate_map:
            fail(f"unknown from_fault_substate: {t['from_fault_substate']}")
        if t["to"] not in state_map:
            fail(f"unknown to state: {t['to']}")
        if t["to_fault_substate"] not in substate_map:
            fail(f"unknown to_fault_substate: {t['to_fault_substate']}")
        if (t["from"] == "fault") == (t["from_fault_substate"] == "none"):
            fail(f"invalid (from, from_fault_substate): ({t['from']}, {t['from_fault_substate']})")
        if (t["to"] == "fault") == (t["to_fault_substate"] == "none"):
            fail(f"invalid (to, to_fault_substate): ({t['to']}, {t['to_fault_substate']})")
        if t["event"] not in event_map:
            fail(f"unknown event: {t['event']}")
        if t["guard"] not in guards or t["guard"] not in guard_cpp:
            fail(f"unknown guard: {t['guard']}")
        for a in t["actions"]:
            if a not in actions:
                fail(f"unknown action: {a}")
        if t["primary_action"] not in actions:
            fail(f"primary_action {t['primary_action']} not in actions")
        if t["health"] not in health_cpp:
            fail(f"invalid health policy: {t['health']}")

    acceptance_rows = data["command_acceptance"]
    expected_profiles = [
        ("disconnected", "none"),
        ("initializing", "none"),
        ("standby", "none"),
        ("configuring", "none"),
        ("ready", "none"),
        ("starting", "none"),
        ("running", "none"),
        ("stopping", "none"),
        ("fault", "recovering"),
        ("fault", "latched"),
    ]
    seen_profiles = [(row["state"], row["fault_substate"]) for row in acceptance_rows]
    if seen_profiles != expected_profiles:
        fail(f"command_acceptance profiles mismatch: got {seen_profiles}")

    for row in acceptance_rows:
        cmds = row["commands"]
        for cmd_id in user_commands:
            val = cmds.get(cmd_id)
            if val not in ("accept", "reject"):
                fail(
                    f"command_acceptance[{row['state']}:{row['fault_substate']}][{cmd_id}] "
                    f"must be accept or reject, got {val}"
                )

    params = data["parameters"]
    sv = profile["status_validation"]
    caps = profile["capabilities"]

    lines: list[str] = [
        "// Generated from daq_device.yaml (v2) and fx3/gen1/profile.yaml. Do not edit.",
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
        f"inline constexpr int kContractStatusTimeoutMs = {int(params['default_status_timeout_ms'])};",
        f"inline constexpr std::size_t kContractDefaultRecoveryBudget = {int(params['default_recovery_budget'])};",
        f"inline constexpr LifecycleState kContractInitialState = LifecycleState::{state_map[data['initial_state']]};",
        f"inline constexpr FaultSubstate kContractInitialFaultSubstate = FaultSubstate::{substate_map[data['initial_fault_substate']]};",
        "",
        f"inline constexpr std::uint8_t kFx3ProfileHeaderByte = 0x{int(sv['header_byte']):02X};",
        f"inline constexpr std::uint8_t kFx3ProfileTailByte = 0x{int(sv['tail_byte']):02X};",
        f"inline constexpr std::uint8_t kFx3ProfileDecodeErrorOp = 0x{int(sv['decode_error_op']):02X};",
        f"inline constexpr std::size_t kFx3ProfileAlignAvoidBytes = {int(caps['command_align_avoid_bytes'])};",
        f"inline constexpr bool kFx3ProfilePreservesVolatileOnStop = {'true' if caps['preserves_volatile_on_stop'] else 'false'};",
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
        "struct FaultSubstateSpec {",
        "  std::string_view id;",
        "  FaultSubstate substate;",
        "};",
        "",
        f"inline constexpr std::array<FaultSubstateSpec, {len(fault_substates)}> kFaultSubstates = {{{{",
    ]
    for fs in fault_substates:
        lines.append(f'    {{"{fs["id"]}", FaultSubstate::{fs["cpp_enum"]}}},')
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
        "  kNone,",
        "  kFreshConfigReady,",
        "  kPostStopRearmRequired,",
        "  kInFaultRecovering,",
        "  kInFaultLatched,",
        "  kInFaultRecoveringBudgetRemaining,",
        "  kInFaultRecoveringBudgetExhausted,",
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
        "  FaultSubstate from_substate;",
        "  Event event;",
        "  GuardKind guard;",
        "  LifecycleState to;",
        "  FaultSubstate to_substate;",
        "  std::string_view primary_action;",
        "  ExpectedHealth health;",
        "};",
        "",
        f"inline constexpr std::array<TransitionSpec, {len(transitions)}> kTransitions = {{{{",
    ]

    for t in transitions:
        lines.append(
            f"    {{LifecycleState::{state_map[t['from']]}, "
            f"FaultSubstate::{substate_map[t['from_fault_substate']]}, "
            f"Event::{event_map[t['event']]}, "
            f"{guard_cpp[t['guard']]}, "
            f"LifecycleState::{state_map[t['to']]}, "
            f"FaultSubstate::{substate_map[t['to_fault_substate']]}, "
            f'"{t["primary_action"]}", '
            f"{health_cpp[t['health']]}}},"
        )

    lines += [
        "}};",
        "",
        "struct CommandAcceptanceSpec {",
        "  LifecycleState state;",
        "  FaultSubstate fault_substate;",
        "  Event command;",
        "  bool accepted;",
        "};",
        "",
        f"inline constexpr std::array<CommandAcceptanceSpec, {len(acceptance_rows) * len(user_commands)}> kCommandAcceptance = {{{{",
    ]
    for row in acceptance_rows:
        s_enum = state_map[row["state"]]
        fs_enum = substate_map[row["fault_substate"]]
        for cmd_id in user_commands:
            acc = "true" if row["commands"][cmd_id] == "accept" else "false"
            lines.append(
                f"    {{LifecycleState::{s_enum}, FaultSubstate::{fs_enum}, "
                f"Event::{event_map[cmd_id]}, {acc}}},"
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
