# Platform context

- This project is the `daq` west project (maturity `active`) in the muon platform workspace. Platform-wide rules: `../platform/AGENTS.md` (also generated at the workspace root). Rules in this file add to them for DAQ work.
- Specification index: [SPEC.md](SPEC.md). Current iteration change proposal: `../platform/changes/2026-10-daq-iteration-1/`.
- Cross-project contracts (raw-capture format, service API, state-machine tables) come from the `contracts` project at the revision pinned in `../platform/west.yml`. Do not copy them here. The device ↔ host wire protocol is owned here, in `ref/<target>/` (decided 2026-10-22; `contracts` holds only cross-repository contracts).
- Verify with `west verify daq` (workspace) or the plain command below (anywhere). West is never required inside this repo.
- Legacy references (read-only, locked on disk with commits and pushes disabled; never edit, build in place, or depend on them):
  - `../legacy/usb_app2` (`jw-1404/usb_app2`, branch `daemon-dev`; `deploy` = field). Primary prototype reference. See `doc/guides/prototype-reference.md`.
  - `../legacy/muon400_process/src/fx3` (gitee `chinamyworld/muon400_process`, submodule `fx3`). Older FX3 readout.
  - Fetch and lock them with `muon-ws refs sync` (or `west refs sync`). Build legacy code only in `muon-ws refs build-dir <name>`.
- Test data: reference datasets as `<id>@<version>` from the `testdata` project (`../testdata/README.md`); pin them in `tests/golden.yml`; golden tests are labelled `golden` and skip when the data is missing on the host. Never write into the data root.
- Prototype lane (ADR-010 §8): prototyping inside this repo needs no platform change proposal. A proposal is needed only to change `contracts/`, or to promote prototype behaviour into the spec baseline.
- If `../platform` does not exist, this repository is checked out on its own. Follow this file for DAQ work. Get platform docs and contracts from GitHub (`ufan/muon_platform`, `ufan/muon_contracts`). Set up references and agent files with `uv tool install "git+https://github.com/ufan/muon_platform#subdirectory=tools/muon_ws"`, then `muon-ws refs sync` and `muon-ws agents sync`. Verify with `cmake -S . -B build && cmake --build build && ./build/muon_daq_state_machine_smoke`.

# Development workflow

- Follow a prototype-first workflow: briefly agree on features and component boundaries, build a runnable prototype for real hardware testing, iterate from feedback, then revisit architecture and prepare formal implementation documents. Existing design documents are provisional; do not delay the prototype with speculative design work.
- The agreed prototype test interfaces are a CLI and a simple browser dashboard for quick hardware-test iterations. Both use the same DAQ control/status API; keep the dashboard thin and focused on demonstrating the main functions.
- Implement and make the CLI toolset available before starting any local TUI or GUI. Add local interactive interfaces later when needed, using the shared service API; they must not introduce capabilities that are unavailable through the CLI. Deliver the prototype CLI before its thin browser dashboard as well.
- Provide a self-contained Linux/systemd test harness in this repository for upper-layer integration: a test agent beside DAQ and a test server that can run locally or on another Linux host. Use lightweight Python tooling, native files/HTTP/journald, and independent systemd services. This is test tooling, not the production instrument controller. See `doc/guides/instrument-test-harness.md`.
- Development in this project is test driven. Write or update a test that demonstrates the required behavior or reproduces a bug before implementing the change, then run the relevant tests to verify it.
- `jw-muon-150test` is the project's hardware test and debug machine. It is connected to real DAQ hardware and can be used for hardware integration tests and debugging.
- Connect using `ssh jw-muon-150test`. The verified remote hostname is `muon-150test`.
- Use this machine when validation requires real DAQ hardware. Report which tests were run and their results; explicitly identify any hardware validation that remains unperformed.
- The current DAQ hardware has already been tested using the prototype software at https://github.com/jw-1404/usb_app2. Use its `daemon-dev` branch as the dedicated reference for the hardware attached to `jw-muon-150test`, and its `deploy` branch as the latest field-deployed reference. See `doc/guides/prototype-reference.md` for branch roles and hostname naming.
- Use the prototype repository to understand the internal DAQ workflow and cross-check the rewrite's command sequencing, configuration, acquisition lifecycle, data handling, and recovery behavior. Compare findings with the wire protocol and hardware tests; record relevant branch/commit references and any discrepancies.
- Treat the prototype as a reference only. It may lack required features and its architecture may be unsuitable for this project. Do not use its feature set as the scope limit or copy its architecture by default. Follow this project's requirements and architecture decisions, and evaluate prototype behavior against the wire protocol and hardware evidence.

# Implementation guidance

## Hardware source of truth

- Maintain the hardware support register in `doc/supported-hardware.md`. Each target must identify its type, version, and variant, link its corresponding authoritative files in `ref/`, and state implementation/validation status without implying unverified compatibility. Update the register when adding or changing hardware support.
- `ref/` contains the specific DAQ hardware design files and is the single source of truth for hardware-facing DAQ software design. Derive command/status contracts, wire formats, timing, interfaces, and hardware constraints from the applicable reference files. The prototype repository and historical documents are secondary references; resolve conflicts against `ref/` and document discrepancies.
- Multiple hardware types may be defined, with different versions or variants within each type. Keep their contracts distinct and identify the applicable type/version/variant in specifications, tests, and hardware validation results. Do not assume one target's protocol or driver behavior applies to all targets.
- `ref/fx3/gen1/` is the first hardware target to support. Implement and validate this target first; keep boundaries practical for later targets without speculative generalization.
- `ref/fx3/gen1/formal_protocol_spec.md` is the authoritative specification of the current DAQ hardware. Consult it before implementing or changing current-target protocol handling, command sequencing, state transitions, timing, or data parsing.

`README.md` is the documentation index. Consult `doc/architecture-decisions.md` for design rationale and suggested module layout, `doc/feature-requirements.md` for behavior and acceptance criteria, `doc/roadmap.md` for phases, and `doc/implementation-priorities.md` for task ordering. Detailed contracts belong in `doc/specs/` and procedures in `doc/guides/`. These describe the proposed architecture; check the implementation before assuming a module or API exists.

## Scope and boundaries

- Allow the architecture to accommodate updated wire protocols, different transport layers, ports, and interface drivers through clear, replaceable boundaries. Keep the framework minimal and driven by concrete requirements: implement the current hardware path first, add abstractions when needed for testing or an actual supported variation, and avoid speculative plugin systems, generic frameworks, or unused extension points.
- Build a service-oriented DAQ core in C/C++, suitable for embedded deployment, without a desktop UI framework dependency. Use modern C++ for orchestration and C-compatible transport/protocol boundaries where embedded reuse matters.
- DAQ owns device control and raw stream durability. Keep preprocessing, reconstruction, and analysis in their respective downstream subsystems.
- The system serves muography applications and requires a fast online event builder for real-time inspection of muon rate, track quality, and related acquisition quality metrics. Run event building and lightweight track-quality processing as a downstream stream consumer with bounded buffering; protect raw acquisition and persistence from monitoring load. Define event association, rate/quality metrics, and measurable latency/throughput targets in a specification before implementation. This monitoring requirement does not imply embedding the full offline reconstruction/analysis stack in the DAQ core.
- Keep device control, stream ingestion, persistence, fan-out, and UI adapters separate. Start with one service process; split processes only when measured operational needs justify it.
- Treat browser UIs, CLI tools, and test harnesses as clients of the same service API. UI and RPC handlers must not write directly to USB or own acquisition/recovery policy.
- Integrate the DAQ CLI as a subsystem command group in the centralized instrument CLI, rather than adding an independent control path.

## Device control and recovery

- Implement an explicit, service-owned state machine aligned with the wire protocol. Serialize every command transition through one command/session owner; never introduce multiple device command writers.
- For each command: validate the current state, serialize transmission, track the timeout, wait for exactly one status frame, update state/health, and emit structured command-result and transition events.
- The device-control specification records one 4-byte status frame within 0–2 seconds for every command. Check the wire protocol when implementing or changing this behavior.
- On a missing or invalid status frame, enter `fault_recovery`, send `Stop`, reset volatile host acquisition state, and deliberately re-enter the link/configuration path.
- Keep control traffic and continuous acquisition data in separate planes. Preserve timeout handling, persistent run/session context, and observable transitions.

## Streaming and durability

- Deploy headlessly with one DCM per daemon. Network outages are expected: continue autonomous acquisition while local capacity permits, retaining raw data for later upload or peripheral export over days, weeks, or months as capacity allows.
- DAQ owns capture/spooling, stable run/segment identities, integrity metadata, replay/export reads, live raw/event/status interfaces, capacity reporting, and persistent acquisition alarms. The upper instrument layer owns server connections/credentials, reliable upload/retry and verified remote acknowledgements, retention/deletion policy, and export scheduling. Provide contracts and tests that support these integrations without absorbing the entire system into DAQ.
- When local storage cannot retain further raw data and no confirmed remote backup permits safe reclamation, stop acquisition and raise a persistent alarm. Never overwrite unexported/unconfirmed raw data. Network or monitoring disconnection alone must not stop acquisition while local recording remains viable.
- Persist raw acquisition data before best-effort downstream fan-out. Keep live consumers isolated from persistence latency.
- Produce replayable raw captures preserving byte fidelity, arrival order, and source metadata; retain host timing metadata when available. Record run/session metadata and file boundaries.
- Use append-only raw persistence with file rotation and an explicit fsync policy; do not default to per-packet fsync.
- Give each consumer a bounded queue, lag visibility, and an explicit drop/disconnect policy. Consumers must not stall device ingestion or raw persistence.
- When a best-effort consumer disappears, drop its queue, record the disconnect, and continue acquisition. On durable-consumer failure, raise a health alarm and apply the configured degraded-operation or controlled-stop policy.

## Service interfaces and diagnostics

- Expose request/response control through HTTP/JSON and live state, metrics, and events through WebSocket; SSE is an optional status-only interface.
- Expose state, last command/status frame, timeout counts, transport and packet rates, frame-index continuity errors, persistence queue depth, and per-consumer queue depth/drop/disconnect metrics for hardware debugging.
- Preserve boundaries for authentication, observe/control roles, command auditing, run/session audit metadata, and network binding policy.

## Implementation order

Follow the documented initial sequence as applicable to the current implementation: tested state machine, mockable transport, serialized dispatcher and timeout handling, raw persistence, bounded fan-out, service API, thin browser adapter, then preprocess integration. Do not begin by porting the old GUI.

<!-- codebase-memory-mcp:start -->
# Codebase Knowledge Graph (codebase-memory-mcp)

This project uses codebase-memory-mcp to maintain a knowledge graph of the codebase.
Always prefer MCP graph tools over grep/glob/file-search for code discovery. Run `index_repository` first if the project is not indexed.

## Priority Order
1. `search_graph` — find functions, classes, routes, variables by pattern
2. `trace_path` — trace who calls a function or what it calls
3. `get_code_snippet` — read specific function/class source code
4. `query_graph` — run Cypher queries for complex patterns
5. `get_architecture` — high-level project summary

## When to fall back to grep/glob
- Searching for string literals, error messages, config values
- Searching non-code files (Dockerfiles, shell scripts, configs)
- When MCP tools are unavailable or return insufficient results
<!-- codebase-memory-mcp:end -->
