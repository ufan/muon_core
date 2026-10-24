# Architecture decisions

Status: initial design baseline. These decisions describe the intended architecture, not verified implementation status.

## ADR-001: Service-owned acquisition core

Use C/C++ for an embedded-capable DAQ service with no desktop UI dependency. Keep device control, transport, stream ingestion, persistence, fan-out, and client adapters separate. Begin with one service process; introduce process boundaries only when measured needs justify them.

DAQ owns device control and raw stream durability. Preprocessing, reconstruction, and analysis belong to downstream subsystems.

## ADR-002: One command owner and explicit state machine

Serialize device commands through one service-owned command/session owner. Validate state before transmission, track command deadlines, consume the expected status response, and publish results and state transitions. UI and RPC handlers submit requests through the service rather than writing to USB.

Missing or invalid status responses trigger explicit recovery: enter `fault_recovery`, send `Stop`, reset volatile host acquisition state, and re-enter link/configuration. Confirm timing and status-frame details against the wire protocol before implementation.

## ADR-003: Persistence before best-effort fan-out

Append raw acquisition data durably before best-effort distribution. Preserve bytes, ordering, and source/run metadata for replay. Define file rotation and fsync policy explicitly.

Use bounded per-consumer queues and observable lag/drop policies. Consumer failures must not stall ingestion or raw persistence. Durable-consumer failures require a health alarm and a configured degraded-operation or controlled-stop policy.

## ADR-004: Shared control and observation interfaces

Use HTTP/JSON for request/response and WebSocket for live status, metrics, and events; SSE may provide status-only subscriptions. Browser UIs, CLI clients, and test harnesses use the same service interfaces. Integrate CLI commands into the instrument-wide command structure.

Maintain boundaries for authentication, observe/control roles, command auditing, and network binding policy.

## ADR-005: Practical extensibility without over-engineering

The architecture should accommodate updated wire protocols, different transport layers, ports, and interface drivers. Keep protocol behavior separate from transport and driver details so changes can remain localized while preserving service-level acquisition responsibilities.

Implement the current hardware path first. Introduce abstractions for concrete testing needs or actual supported variations, and extend them as requirements emerge. Do not build speculative plugin systems, generic frameworks, or unused extension points. Prefer the smallest design that supports the required behavior and can be validated with mocks and real hardware.

## ADR-006: Online event building for muography inspection

Muography operation requires a fast online event builder with live muon-rate and track-quality inspection. Place event association and lightweight track-quality processing in a downstream consumer of the DAQ stream. Publish derived monitoring metrics through the shared service interfaces.

Use bounded buffering and explicit overload/loss reporting. Monitoring work must not stall device ingestion or raw persistence. Keep raw data replayable for validation. Define event semantics and measurable performance targets before implementation; keep full offline reconstruction and analysis outside the acquisition core.

## ADR-007: Hardware contracts come from target-specific reference files

`ref/` is the single source of truth for hardware-facing DAQ software design. Support multiple hardware types and distinct versions or variants of each type without conflating their command, wire-format, timing, transport, or driver contracts. Specifications and validation results must identify the applicable target and reference files.

The first implementation target is [fx3/gen1](../ref/fx3/gen1/), including its [formal protocol specification](../ref/fx3/gen1/formal_protocol_spec.md). Prototype code and historical documents provide secondary context; when they conflict with the applicable hardware references, record the discrepancy and follow `ref/`. Implement this target before adding generalization for future hardware.

## Agreed deployment constraints — 2026-10-21

These constraints guide prototype work; detailed architecture remains provisional pending hardware trials.

- One DCM per daemon, running autonomously in a headless instrument.
- External servers receive raw backups and live status/event monitoring through upper-layer integration. Local disk retains data across network outages for as long as capacity allows and supports later upload or peripheral export.
- DAQ provides acquisition, durable spooling, stable capture identities/integrity metadata, resumable reads, live subscriptions, capacity reporting, and persistent alarms. Upload policy, server credentials, verified remote acknowledgements, retention/deletion decisions, and export scheduling belong to the upper instrument layer.
- Stop acquisition and raise a persistent alarm when storage cannot retain more data without overwriting unexported/unconfirmed captures. Network loss alone does not stop acquisition while local recording is viable.
- Prototype first: brief scope/boundary discussion, runnable hardware demonstration, short iterations, then architecture refinement and formal implementation documents.

See [deployment requirements](feature-requirements.md#headless-operation-and-external-integration) for validation expectations and open policies.

## Maintaining decisions

For new decisions, record context, the chosen approach, consequences, and status. Mark superseded decisions and link their replacements. Keep behavior requirements in [feature-requirements.md](feature-requirements.md) and detailed contracts in [specs/](specs/README.md).

## Purpose

This document proposes a new DAQ architecture for the hardware prototype defined in [`protocol/wire`](/home/yong/backup/src/muon_wkspc/protocol/wire) and informed by the old test GUI in [`archive/usb_app2`](/home/yong/backup/src/muon_wkspc/archive/usb_app2).

The current hardware has been tested with [jw-1404/usb_app2](https://github.com/jw-1404/usb_app2). Its `daemon-dev` branch is dedicated to the lab test machine's attached hardware, while `deploy` contains the latest field-deployed version. See the [prototype reference guide](guides/prototype-reference.md) for details.

The rewrite target is not a new GUI. It is a service-oriented DAQ core with:

- a C/C++ implementation suitable for embedded deployment
- a robust device state machine aligned with the wire protocol
- a local and remote control/status interface using web technology
- immediate stream persistence
- real-time fan-out into the online pipeline
- tolerance for multiple consumers appearing and disappearing at runtime

This DAQ project should also be treated as one subsystem service inside a larger detector instrument. It is not the whole instrument-control layer. For the wider system view, see [platform `design/instrument_architecture.md`](../../../platform/docs/design/instrument_architecture.md).

## Design drivers

The old `usb_app2` test application mixes:

- UI
- USB transport
- command sequencing
- file persistence
- decode helpers
- analysis logic

That is acceptable for a temporary test tool, but it is the wrong shape for a production DAQ stack.

The rewrite should separate:

- deterministic device control
- streaming ingestion
- persistence
- consumer fan-out
- UI adapters

## Top-level architecture

The recommended architecture is:

```text
                     +----------------------+
                     | local web UI         |
                     +----------+-----------+
                                |
                     +----------v-----------+
                     | remote web clients   |
                     +----------+-----------+
                                |
                     +----------v------------------------------+
                     | control/status service API             |
                     | HTTP + WebSocket / SSE                 |
                     +----------+-----------------------------+
                                |
                     +----------v-----------------------------+
                     | DAQ service core                       |
                     | state machine + run/session control    |
                     +-----+------------------+---------------+
                           |                  |
                 command/status path          data path
                           |                  |
                 +---------v----+     +------v--------------------+
                 | transport    |     | stream ingress            |
                 | USB / FX3    |     | packet capture            |
                 +------+-------+     +------+--------------------+
                        |                    |
                        +---------+----------+
                                  |
                         +--------v---------+
                         | write-ahead      |
                         | raw persistence  |
                         +---+----------+---+
                             |          |
                    +--------v--+   +---v-------------------+
                    | replay log |   | live fan-out bus      |
                    +-----------+   +---+-------------------+
                                         |
                        +----------------+-------------------+
                        |                                    |
              +---------v----------+              +----------v---------+
              | preprocess input   |              | debug / monitor    |
              | consumer           |              | consumers          |
              +--------------------+              +--------------------+
```

## Core principles

### 1. The core is C/C++ first

The production DAQ core should be implemented in C or C++, with no dependency on a desktop UI framework.

Reasons:

- deterministic lifecycle control
- direct hardware and transport access
- embedded deployment path
- smaller runtime surface
- easier integration into service and gateway processes

A practical split is:

- modern C++ for orchestration, state machine, queues, service layer, persistence coordination
- C-compatible transport and protocol boundary where embedded reuse matters

### 2. UI is only an adapter

The UI must not own the acquisition logic.

The UI should only:

- show status
- send control requests
- subscribe to metrics and events
- render debug data

This allows:

- local operator UI
- remote browser UI
- CLI automation
- test harnesses

All of them should talk to the same service API.

For the broader detector system, prefer a centralized CLI toolset with subsystem subcommand groups. The DAQ service should therefore expose clean request/response and watch interfaces that a shared `muonctl`-style tool can consume.

### 3. The device state machine is the center

The wire protocol already implies a strict operational state model in [`protocol/wire/doc/device_state_model.puml`](/home/yong/backup/src/muon/protocol/wire/doc/device_state_model.puml).

The DAQ core should implement that state machine explicitly, not as scattered UI callbacks.

Recommended host-side service states:

- `disconnected`
- `connecting`
- `idle`
- `checking`
- `link_ready`
- `configuring`
- `ready`
- `starting`
- `acquiring`
- `stopping`
- `fault_recovery`
- `degraded`

Notes:

- `idle`, `checking`, `link_ready`, `configuring`, `ready`, and `acquiring` map closely to the device model
- `connecting`, `starting`, `stopping`, and `degraded` are host-service states needed for robust orchestration
- every command transition should be serialized through one command/session owner

### 4. Control plane and data plane are separate

Do not let UI or RPC handlers write directly to the USB device.

Use two clearly separated planes:

- control plane: commands, configuration, status, run/session management
- data plane: continuous acquisition packets, persistence, fan-out

This is essential for:

- backpressure isolation
- replay support
- testability
- embedded portability

## Process model

The simplest correct deployment is one service process with internal modules. The design should still allow later split into multiple processes.

Recommended near-term shape:

```text
muon_daqd
  |- state machine
  |- command dispatcher
  |- transport adapter
  |- stream persistence writer
  |- fan-out bus
  |- web API server
```

Later optional splits:

- `muon_daqd`: device-facing control and raw ingest
- `muon_streamd`: persistence and bus gateway
- `muon_webd`: web API and remote UI adapter

Do not split early unless measured operational needs justify it.

## Internal module layout

Suggested internal ownership inside `daq/`:

```text
daq/
  README.md
  core/
    device_state_machine/
    run_controller/
    command_dispatcher/
    health_monitor/
  transport/
    usb_fx3/
    mock_transport/
  stream/
    ingress/
    spool/
    fanout/
    replay/
  persistence/
    raw_writer/
    manifest/
  service/
    api_http/
    api_ws/
    auth/
  adapters/
    ui/
    cli/
  tests/
    protocol/
    state_machine/
    soak/
```

The local `daq/adapters/cli/` slice should be treated as the DAQ-facing command group implementation for a centralized instrument CLI, not as an unrelated standalone control path.

## Interface to the rest of the system

The intended system boundary is:

```text
daq/
  owns device control and raw stream durability

preprocess/
  consumes raw stream or raw chunk feed from daq

recon/
  consumes decoded fragments from preprocess

analysis/
  consumes downstream reconstructed outputs
```

This keeps DAQ focused on trustworthy acquisition and service control, not on higher-level event interpretation.
