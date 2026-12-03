# Architecture decisions

Status: initial design baseline. These decisions describe the intended architecture, not verified implementation status.

## ADR-001: Service-owned acquisition core

Use C/C++ for an embedded-capable DAQ service with no desktop UI dependency. Keep device control, transport, stream ingestion, persistence, fan-out, and client adapters separate. Begin with one service process; introduce process boundaries only when measured needs justify them.

DAQ owns device control and raw stream durability. Preprocessing, reconstruction, and analysis belong to downstream subsystems.

## ADR-002: One command owner and explicit state machine

Serialize device commands through one service-owned command/session owner. Validate state before transmission, track command deadlines, consume the expected status response, and publish results and state transitions. UI and RPC handlers submit requests through the service rather than writing to USB.

Missing or invalid status responses trigger explicit recovery (refined by `ADR-008`): enter `fault` (`recovering`), execute the board recovery workflow (`Stop` + drain on `fx3/gen1`) within a bounded retry budget to restore `standby`, or latch in `fault` (`latched`) if retries are exhausted. Confirm timing and status-frame details against the target reference profile before implementation.

## ADR-003: Persistence and streaming tap isolation

Preserve raw acquisition bytes, ordering, and source/run metadata for replay, with explicit segment rotation and sync policy. As refined by `ADR-009` for OK3568-C SKUs, the input ring feeds a hybrid tap: a bounded zero-copy SHM/RAM ring for local `muon_preprocess` alongside an optional batched segment recorder (`emmc_only` / `external_ssd`).

Use bounded per-consumer queues and observable lag/drop policies. Downstream consumer failures must not stall device ingestion or segment recording. Durable-storage exhaustion transitions the lifecycle to `fault` (`latched`); non-fatal consumer lag raises orthogonal `Health::kDegraded`.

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

The first implementation target is [fx3/gen1](../ref/fx3/gen1/), including its [formal protocol specification](../ref/fx3/gen1/formal_protocol_spec.md) and [hardware profile](../ref/fx3/gen1/profile.yaml). Prototype code and historical documents provide secondary context; when they conflict with the applicable hardware references, record the discrepancy and follow `ref/`. Implement this target before adding generalization for future hardware.

## ADR-008: Board-independent 9-state lifecycle, pluggable `IBoardWorkflow` and `CommandTransaction` — 2026-12-03

Expose a fixed, board-independent **9-state public lifecycle** (`disconnected`, `initializing`, `standby`, `configuring`, `ready`, `starting`, `running`, `stopping`, `fault` with `fault::recovering` and `fault::latched`) in [`contracts/science/fsm/daq_device.yaml`](../../contracts/science/fsm/daq_device.yaml) (`schema_version: 2`). Never leak target wire bytes or hardware-specific register steps into the public state enum.

- **Pluggable workflows (`Approach B`):** Each hardware target implements `IBoardAdapter` (`BoardCapabilities`, `IStreamDemuxer`, and asynchronous `IBoardWorkflow` step chains for `initializing`, `configuring`, `starting`, `stopping`, and `fault::recovering`), reporting `{substate, step_index, step_total}` progress inside the stable outer state.
- **Post-stop restart & reconfiguration:** Clean `stopping` transitions to `ready` (`stopping → ready`). A direct `ready → starting` restart skips unchanged preserved registers (`Th_data`, `TriggerLayers` on `fx3/gen1`) and re-arms only volatile registers; every `config_req` (`standby/ready → configuring → ready`) sends the full configuration.
- **Orthogonal `DaqStatus` & transaction safety:** Expose `LinkState`, `StorageState`, `Continuity` (including deadtime-corrected `validated_live_time_ns`), and composite `Health = max(...)` alongside `DaqState`. A dedicated `CommandTransaction` manager tracks `transaction_id`, `connection_epoch`, deadlines (`2000 ms` on `fx3/gen1`), and command-specific retry rules (`0x00` decode-error resend vs. timeout recovery).

## ADR-009: Hybrid streaming tap (`SHM/RAM ring` + optional segment recorder) for OK3568-C SKUs — 2026-12-03

Target SBC is **Forlinx OK3568-C** (`RK3568` 4× Cortex-A55, 4 GB RAM, 32 GB soldered eMMC, optional external SSD, Buildroot Linux 5.10 C++17). To support both 32 GB eMMC-only SKUs and external-SSD SKUs without premature flash wear:

- **Input plane:** Dedicated realtime I/O thread (`libusb` async URB ring for USB; `Asio` sockets for future boards) feeds a zero-allocation Level-1 `IStreamDemuxer` (routing 4-byte `FA..FE` status frames to the control strand, validating outer `CRC-32` and `frame_index` continuity, with an optional pre-storage `record_raw` vs. `record_reduced` transform hook for future high-rate waveform boards).
- **Hybrid output tap:**
  1. **Live local `preprocess` path:** Bounded POSIX shared-memory / RAM ring buffer feeds same-host `muon_preprocess` with zero copies and **zero eMMC writes** even when raw disk recording is disabled.
  2. **Optional segment recorder (`emmc_only` & `external_ssd` profiles):** Parallel batched writer (`4–8 MB` / `5–10 s` sync + `zstd -1` on eMMC; `1 s` sync on SSD) writes self-contained segments indexed in `SQLite WAL`; sealed segments sync to optional remote backup servers via verified closed-file transfer (`rclone`/uploader) gated by `Retention ∧ BackupCommitted`.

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

This document proposes a new DAQ architecture for the hardware prototype defined in [`ref/fx3/gen1`](../ref/fx3/gen1/) (formerly `protocol/wire`) and informed by the old test GUI in [`legacy/usb_app2`](../../../legacy/usb_app2/) (formerly `archive/usb_app2`).

The current hardware has been tested with [jw-1404/usb_app2](https://github.com/jw-1404/usb_app2). Its `daemon-dev` branch is dedicated to the lab test machine's attached hardware, while `deploy` contains the latest field-deployed version. See the [prototype reference guide](guides/prototype-reference.md) for details.

The rewrite target is not a new GUI. It is a service-oriented DAQ core with:

- a C/C++ implementation suitable for embedded deployment
- a robust device state machine aligned with the wire protocol
- a local and remote control/status interface using web technology
- immediate stream persistence
- real-time fan-out into the online pipeline
- tolerance for multiple consumers appearing and disappearing at runtime

This DAQ project should also be treated as one subsystem service inside a larger detector instrument. It is not the whole instrument-control layer. For the wider system view, see [platform `design/instrument.md`](../../../platform/docs/notes/instrument.md).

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

The host DAQ service implements an explicit, board-independent **9-state lifecycle** (`ADR-008`, authoritative contract in [`contracts/science/fsm/daq_device.yaml`](../../contracts/science/fsm/daq_device.yaml)), rather than scattered UI callbacks or raw wire-command states (note: [`ref/fx3/gen1/pic/device_state_model.puml`](../ref/fx3/gen1/pic/device_state_model.puml) is only an informational sketch of the `fx3/gen1` 7-step command flow):

- `disconnected`
- `initializing`
- `standby`
- `configuring`
- `ready`
- `starting`
- `running`
- `stopping`
- `fault` (with internal `FaultSubstate`: `recovering` vs. `latched`)

Notes:

- hardware-specific multi-step command sequences (`Check(0x01)`, `TimeWindow`, `SelectLayers`, `Threshold`, `Start`/`Stop` + drain on `fx3/gen1`) run inside `IBoardWorkflow` step chains while reporting `{substate, step_index, step_total}` progress
- clean stop transitions `stopping → ready` so subsequent `ready → starting` restarts only re-arm volatile registers while `config_req` (`standby/ready → configuring → ready`) applies the full configuration
- link, storage, stream continuity, and consumer degradation are tracked as orthogonal `DaqStatus` dimensions contributing to `CompositeHealth()`, never as extra primary states
- every command transition is serialized through one command/session owner (`CommandTransaction`)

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
