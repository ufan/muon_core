#!/usr/bin/env python3
"""Validate JSON Schemas, YAML contracts, $ref links, and cross-contract enum parity in core/contracts/."""

from __future__ import annotations

import json
import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from generate_fsm_contract_header import fail, load_yaml  # noqa: E402


def _resolve_json_pointer(doc: dict, pointer: str, origin: pathlib.Path) -> dict:
    if not pointer.startswith("/"):
        fail(f"{origin}: unsupported JSON pointer {pointer}")
    cur = doc
    for token in pointer[1:].split("/"):
        if not isinstance(cur, dict) or token not in cur:
            fail(f"{origin}: unresolved JSON pointer #{pointer}")
        cur = cur[token]
    if not isinstance(cur, dict):
        fail(f"{origin}: JSON pointer #{pointer} did not resolve to object")
    return cur


def _walk_refs(node: object, current_file: pathlib.Path, json_cache: dict[pathlib.Path, dict]) -> None:
    if isinstance(node, dict):
        if "$ref" in node:
            ref = str(node["$ref"])
            if ref.startswith("#"):
                _resolve_json_pointer(json_cache[current_file], ref[1:], current_file)
            else:
                file_part, _, frag = ref.partition("#")
                target = (current_file.parent / file_part).resolve()
                if target not in json_cache:
                    fail(f"{current_file}: broken $ref target file {ref} -> {target}")
                if frag:
                    _resolve_json_pointer(json_cache[target], frag, current_file)
        for v in node.values():
            _walk_refs(v, current_file, json_cache)
    elif isinstance(node, list):
        for item in node:
            _walk_refs(item, current_file, json_cache)


def main() -> int:
    if len(sys.argv) != 2:
        fail("usage: check_contracts_schemas.py <core/contracts>")

    contracts_root = pathlib.Path(sys.argv[1]).resolve()
    if not contracts_root.is_dir():
        fail(f"missing contracts root: {contracts_root}")

    json_files = sorted(contracts_root.rglob("*.schema.json"))
    yaml_files = sorted(contracts_root.rglob("*.yaml"))
    if len(json_files) < 6 or len(yaml_files) < 3:
        fail(f"expected >=6 JSON schemas and >=3 YAML contracts, got {len(json_files)} and {len(yaml_files)}")

    json_cache: dict[pathlib.Path, dict] = {}
    for jf in json_files:
        doc = json.loads(jf.read_text(encoding="utf-8"))
        if doc.get("$schema") != "https://json-schema.org/draft/2020-12/schema":
            fail(f"{jf}: expected Draft 2020-12 $schema")
        json_cache[jf.resolve()] = doc

    for jf, doc in json_cache.items():
        _walk_refs(doc, jf, json_cache)

    yaml_cache = {yf.resolve(): load_yaml(yf) for yf in yaml_files}

    # Cross-check daq_device.yaml (v2) <-> daq_service_api.yaml & daq_status.schema.json.
    fsm = yaml_cache[(contracts_root / "science/fsm/daq_device.yaml").resolve()]
    api = yaml_cache[(contracts_root / "science/api/daq_service_api.yaml").resolve()]
    rawseg = yaml_cache[(contracts_root / "science/persistence/raw_segment_format.yaml").resolve()]
    status_schema = json_cache[(contracts_root / "science/api/daq_status.schema.json").resolve()]

    fsm_states = [s["id"] for s in fsm["states"]]
    fsm_substates = [s["id"] for s in fsm["fault_substates"]]
    fsm_user_cmds = [e["id"] for e in fsm["events"] if e["kind"] == "user_command"]

    api_cmds = [c["command"] for c in api["commands"]]
    if api_cmds != fsm_user_cmds:
        fail(f"daq_service_api.yaml commands {api_cmds} != daq_device.yaml user_commands {fsm_user_cmds}")

    props = status_schema["properties"]
    if props["state"]["enum"] != fsm_states:
        fail("daq_status.schema.json state enum mismatch against daq_device.yaml")
    if props["fault_substate"]["enum"] != fsm_substates:
        fail("daq_status.schema.json fault_substate enum mismatch against daq_device.yaml")
    if props["link_state"]["enum"] != fsm["orthogonal_dimensions"]["link_state"]:
        fail("daq_status.schema.json link_state enum mismatch against daq_device.yaml")
    if props["storage_state"]["enum"] != fsm["orthogonal_dimensions"]["storage_state"]:
        fail("daq_status.schema.json storage_state enum mismatch against daq_device.yaml")
    if props["continuity"]["properties"]["state"]["enum"] != fsm["orthogonal_dimensions"]["continuity_state"]:
        fail("daq_status.schema.json continuity.state enum mismatch against daq_device.yaml")

    # Verify raw_segment_format.yaml record header size = 32 bytes exact.
    type_sizes = {"u8": 1, "u16_le": 2, "u32_le": 4, "u64_le": 8}
    expected_off = 0
    for field in rawseg["record_header"]["fields"]:
        if int(field["offset"]) != expected_off:
            fail(f"raw_segment_format.yaml field {field['name']} offset mismatch")
        expected_off += type_sizes[field["type"]]
    if expected_off != int(rawseg["record_header"]["size_bytes"]) or expected_off != 32:
        fail(f"raw_segment_format.yaml header size expected 32, got {expected_off}")

    print(f"contracts_schema_check ok (json_schemas={len(json_files)}, yaml_contracts={len(yaml_files)})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
