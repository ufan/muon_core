#!/usr/bin/env python3
"""Validate JSON Schemas, OpenAPI 3.1.0, AsyncAPI 3.0.0, MCAP profile, $ref links, and enum parity in core/contracts/."""

from __future__ import annotations

import json
import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from generate_fsm_contract_header import fail, load_yaml  # noqa: E402


def _resolve_json_pointer(doc: dict, pointer: str, origin: pathlib.Path) -> object:
    if not pointer.startswith("/"):
        fail(f"{origin}: unsupported JSON pointer {pointer}")
    cur: object = doc
    for raw_token in pointer[1:].split("/"):
        token = raw_token.replace("~1", "/").replace("~0", "~")
        if not isinstance(cur, dict) or token not in cur:
            fail(f"{origin}: unresolved JSON pointer #{pointer}")
        cur = cur[token]
    return cur


def _walk_refs(node: object, current_file: pathlib.Path, doc_cache: dict[pathlib.Path, dict]) -> None:
    if isinstance(node, dict):
        if "$ref" in node:
            ref = str(node["$ref"])
            if ref.startswith("#"):
                _resolve_json_pointer(doc_cache[current_file], ref[1:], current_file)
            else:
                file_part, _, frag = ref.partition("#")
                target = (current_file.parent / file_part).resolve()
                if target not in doc_cache:
                    fail(f"{current_file}: broken $ref target file {ref} -> {target}")
                if frag:
                    _resolve_json_pointer(doc_cache[target], frag, current_file)
        for v in node.values():
            _walk_refs(v, current_file, doc_cache)
    elif isinstance(node, list):
        for item in node:
            _walk_refs(item, current_file, doc_cache)


def main() -> int:
    if len(sys.argv) != 2:
        fail("usage: check_contracts_schemas.py <core/contracts>")

    contracts_root = pathlib.Path(sys.argv[1]).resolve()
    if not contracts_root.is_dir():
        fail(f"missing contracts root: {contracts_root}")

    json_files = sorted(contracts_root.rglob("*.schema.json"))
    yaml_files = sorted(contracts_root.rglob("*.yaml"))
    if len(json_files) < 7 or len(yaml_files) < 4:
        fail(f"expected >=7 JSON schemas and >=4 YAML contracts, got {len(json_files)} and {len(yaml_files)}")

    doc_cache: dict[pathlib.Path, dict] = {}
    json_cache: dict[pathlib.Path, dict] = {}
    for jf in json_files:
        doc = json.loads(jf.read_text(encoding="utf-8"))
        if doc.get("$schema") != "https://json-schema.org/draft/2020-12/schema":
            fail(f"{jf}: expected Draft 2020-12 $schema")
        json_cache[jf.resolve()] = doc
        doc_cache[jf.resolve()] = doc

    yaml_cache: dict[pathlib.Path, dict] = {}
    for yf in yaml_files:
        doc = load_yaml(yf)
        yaml_cache[yf.resolve()] = doc
        doc_cache[yf.resolve()] = doc

    for path, doc in doc_cache.items():
        _walk_refs(doc, path, doc_cache)

    # 1. Cross-check domain_service.schema.json for RFC 9457 ProblemDetails & CloudEvents 1.0.
    ds = json_cache[(contracts_root / "system/domain_service/domain_service.schema.json").resolve()]
    for required_def in ("Health", "ServiceIdentity", "AlarmRecord", "CommandRequest", "CommandResponse",
                         "ProblemDetails", "CloudEvent"):
        if required_def not in ds.get("$defs", {}):
            fail(f"domain_service.schema.json missing $defs.{required_def}")

    # 2. Cross-check OpenAPI 3.1.0 <-> daq_device.yaml (v2) commands & OpenMetrics / RFC 9457.
    fsm = yaml_cache[(contracts_root / "science/fsm/daq_device.yaml").resolve()]
    openapi = yaml_cache[(contracts_root / "science/api/openapi.yaml").resolve()]
    asyncapi = yaml_cache[(contracts_root / "science/api/asyncapi.yaml").resolve()]
    mcap_profile = yaml_cache[(contracts_root / "science/persistence/mcap_segment_profile.yaml").resolve()]
    status_schema = json_cache[(contracts_root / "science/api/daq_status.schema.json").resolve()]

    if openapi.get("openapi") != "3.1.0":
        fail(f"openapi.yaml expected openapi 3.1.0, got {openapi.get('openapi')}")
    if asyncapi.get("asyncapi") != "3.0.0":
        fail(f"asyncapi.yaml expected asyncapi 3.0.0, got {asyncapi.get('asyncapi')}")

    fsm_states = [s["id"] for s in fsm["states"]]
    fsm_substates = [s["id"] for s in fsm["fault_substates"]]
    fsm_user_cmds = [e["id"] for e in fsm["events"] if e["kind"] == "user_command"]

    openapi_cmds: list[str] = []
    for path_key, path_item in openapi.get("paths", {}).items():
        post_op = path_item.get("post")
        if isinstance(post_op, dict) and "x-muon-fsm-command" in post_op:
            openapi_cmds.append(str(post_op["x-muon-fsm-command"]))
    if openapi_cmds != fsm_user_cmds:
        fail(f"openapi.yaml commands {openapi_cmds} != daq_device.yaml user_commands {fsm_user_cmds}")

    metrics_path = openapi.get("paths", {}).get("/metrics", {}).get("get", {})
    metrics_ct = metrics_path.get("responses", {}).get("200", {}).get("content", {})
    if "application/openmetrics-text; version=1.0.0; charset=utf-8" not in metrics_ct:
        fail("openapi.yaml /metrics missing OpenMetrics 1.0 media type")

    # 3. Verify AsyncAPI 3.0.0 channels.
    async_addresses = {ch.get("address") for ch in asyncapi.get("channels", {}).values()}
    expected_async = {"/ws/v1/daq/status", "/ws/v1/daq/metrics", "/api/v1/daq/events/status"}
    if not expected_async.issubset(async_addresses):
        fail(f"asyncapi.yaml missing channels {expected_async - async_addresses}")

    # 4. Cross-check daq_status.schema.json enums against daq_device.yaml.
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

    # 5. Verify Foxglove MCAP segment profile (mcap.v1).
    if mcap_profile.get("format_id") != "mcap.v1":
        fail(f"mcap_segment_profile.yaml expected format_id mcap.v1, got {mcap_profile.get('format_id')}")
    topics = [ch["topic"] for ch in mcap_profile.get("channels", [])]
    expected_topics = ["/daq/raw_frames", "/daq/parse_diag", "/daq/status_frames", "/daq/clock_corr"]
    if topics != expected_topics:
        fail(f"mcap_segment_profile.yaml topics {topics} != expected {expected_topics}")
    guardrails = mcap_profile.get("durability_guardrails", {})
    if not (guardrails.get("posix_fdatasync") and guardrails.get("verify_chunk_crc")
            and int(guardrails.get("chunk_flush_hz", 0)) >= 1):
        fail("mcap_segment_profile.yaml missing mandatory durability guardrails")

    print(f"contracts_schema_check ok (json_schemas={len(json_files)}, yaml_contracts={len(yaml_files)})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
