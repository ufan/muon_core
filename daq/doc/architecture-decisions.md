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

## ADR-009: Hybrid streaming tap (`ZeroMQ` + `SlabStore` + optional multi-channel `MCAP` recorder) — 2026-12-03 (refined 2026-12-04)

Target rollout is **two-phase**: Phase 1 `x86_64` Ubuntu 24.04 desktop + live FX3 bench testing (`shentie-device-3` / `jw-muon-150test`) → Phase 2 **Forlinx OK3568-C** (`RK3568` 4× Cortex-A55, 4 GB RAM, 32 GB soldered eMMC, optional external SSD, Buildroot Linux 5.10 C++17). To support both 32 GB eMMC-only SKUs and external-SSD SKUs without premature flash wear:

- **Input plane & Buffer Store:** Dedicated realtime I/O thread (`libusb-1.0` async URB ring for USB; `Asio` sockets for future boards) receives into a pre-allocated, hard-bounded **`SlabStore`** (4 KiB-aligned arena, intrusive `atomic<uint32_t>` refcount, formal `boost::lockfree::queue<uint32_t, fixed_sized<true>>` free-list, `75%` soft / `95%` hard watermarks). `IStreamDemuxer` (`CommsChampion` `OrigDataView` / `StaticVector`) validates outer `CRC-32/MPEG-2`, `frame_index` continuity, and chip diagnostics (`TEMP`/`VT`/`SR`/`CR0`/`CR1`) inline, routing 4-byte `FA..FE` status frames to the control strand.
- **Hybrid output tap:**
  1. **Live local `preprocess` path (`IRawStreamTap`):** Formalized **`ZeroMQ` (`libzmq` + `cppzmq`, `ZMQ_PUB`/`SUB` over `ipc://`, `SNDHWM=64`, `ZMQ_XPUB_NODROP=0`)** using zero-copy `zmq_msg_init_data` directly onto `SlabStore` leases (zero payload copies inside `muon_daqd`, **zero eMMC writes** when recording is disabled, full OS process crash/SIGKILL isolation, and drop-in `tcp://` remote lab tap).
  2. **Optional multi-channel segment recorder (`emmc_only` & `external_ssd` profiles):** Parallel **Foxglove MCAP (`v2.2.0`, Zstd)** writer (`PosixSyncFileWriter` `::fdatasync` + `1 Hz` `closeLastChunk()` checkpoint) writes one self-contained `.mcap` segment holding `/daq/raw_frames` (immutable raw frames), `/daq/parse_diag` (realtime parsing diagnostics), `/daq/status_frames`, and `/daq/clock_corr` indexed in `SQLite WAL`, with closed-segment backup transfer gated by `Retention ∧ BackupCommitted`.

## ADR-010: Stage-2 verified priority-ranked DAQ technical stack (`P1` baseline + `P2`/`P3` fallbacks) — 2026-12-04

Following the two-stage technical stack evaluation gate (platform `engineering_process.md` §1; weighted for **API design quality, long-term maintainability, and operational stability**, with raw throughput secondary once muography rates `~0.04–50 MB/s` are met), `core/daq/` adopts **`P1` as the active baseline** behind clean C++17 interfaces and records **`P2`/`P3` as vetted fallbacks**:

| Layer & Boundary | `P1` — Active Baseline | `P2` — First Fallback | `P3` — Second Fallback |
|---|---|---|---|
| Wire framing & realtime decode (`IBoardAdapter`, `IStreamDemuxer`) | `CommsChampion` (`comms` v5.6 `MPL-2.0` + `CommsDSL` v8.2 `Apache-2.0` + `cc.buildroot`) | `Boost.Endian` (`buffers.hpp`, `BSL-1.0`) + span cursor | Hand-written `std::byte` span parser |
| Raw segment container (`IRawSegmentWriter`/`Reader`, `DAQ-2`) | `Foxglove MCAP` (`v2.2.0`, MIT, `-DMCAP_COMPRESSION_NO_LZ4 -lzstd`) + `PosixSyncFileWriter` + `1 Hz` `closeLastChunk()` + `onChunk` CRC check (+ bare `.dat` fallback) | Minimal binary envelope (`muon.rawseg.v1`) + JSON sidecar | Unchunked `MCAP` with segment-close Zstd |
| Service API, errors, events & metrics (`contracts/science/api/`) | `OpenAPI 3.1.0` + `AsyncAPI 3.0.0` + `RFC 9457` (`application/problem+json`) + `CloudEvents 1.0` + `OpenMetrics 1.0` over JSON Schema Draft 2020-12 | `OpenAPI 3.1.0` + `RFC 9457` + `OpenMetrics 1.0` (plain JSON WS/SSE) | — |
| Embedded HTTP + WS + SSE server (`IControlServer`) | `libhv` `v1.3.4` (BSD-3, `-DWITH_OPENSSL=OFF`, multi-loop `epoll`, native `SSEvent`) | `Boost.Beast` + `Boost.Asio` (`BSL-1.0`, Ubuntu + Buildroot native) | `uWebSockets` `v20.81.0` (Apache-2.0) or `CivetWeb` `v1.16` (MIT) |
| Cross-process live raw tap (`IRawStreamTap`) | `ZeroMQ` (`libzmq` + `cppzmq`, `ZMQ_PUB`/`SUB` `ipc://`/`tcp://`, `zmq_msg_init_data` zero-copy) | `NNG` (`nanomsg/nng`, MIT, `nng_pub0`/`nng_sub0`) | `Eclipse iceoryx2` (`iceoryx2-cxx` once Rust ≥ 1.89 / 1.0 stabilizes) or FairMQ `ZeroMQ` + `Boost.Interprocess` SHM |
| Buffer store (`ISlabBufferStore`, `BufferLease`) | Fixed pre-allocated intrusive-refcount `SlabStore` (`boost::lockfree::queue<uint32_t, fixed_sized<true>>` free-list + soft/hard watermarks) | `std::pmr::synchronized_pool_resource` over bounded `null_memory_resource` (1T scratch only) | `Boost.Interprocess::managed_shared_memory` slab arena |
| In-process ring buffers & queues | Unpatched `moodycamel::ReaderWriterQueue` (`07abad5`, zero local patches, non-blocking `try_enqueue`/`try_dequeue`) + `MonotonicEventSignal` (Linux `eventfd`/`poll` monotonic wake, glibc/musl/GCC 9+ safe) for SPSC; `Boost.CircularBuffer` for sliding history; `Boost.Beast::flat_buffer` for framing; `Boost.Lockfree::queue` for MPMC free-list | `Boost.Lockfree::spsc_queue<T, capacity<511>>` (`BSL-1.0`) | `rigtorp::SPSCQueue` `v1.1` (MIT, C++17) + `eventfd` / `Intel oneTBB` |
| Core edge utilities | `libusb-1.0`, `SQLite3` (`WAL`), `libzstd`, `xxHash`, `nlohmann/json`, `CLI11` (HEP-SF), `spdlog` + `fmt` | Native Ubuntu 24.04 & upstream Buildroot `BR2_PACKAGE_*` | — |

Key Stage-2 disqualifications recorded for traceability: `Google Emboss` (rejects variable `ChipFrame[]` arrays, `129×` $O(2^K)$ collapse when chained), `Kaitai` C++ runtime (read-only, JVM, `~14.8k` allocs/file), `Drogon` (Buildroot requires `GCC >= 11`), `Crow` (no SSE streaming), `oatpp-websocket` (stagnant since `2024-05`), `Boost.Interprocess::message_queue` (reproduced permanent `ENOTRECOVERABLE` mutex poisoning on subscriber `SIGKILL`), `eCAL` (`5–8+` background threads/process + `pthread_mutex_t` on SHM), `iceoryx v1` (`RouDi` daemon SPOF + `148.6 MiB` SHM), `Boost.Pool` (unbounded heap growth despite `max_size`), and `rigtorp v2.0+` (dropped C++17).

## ADR-011: Unified `HFSM2` device statechart, optional control lease, trigger naming, MCAP config provenance, and ZMQ burst hardening

Status: Accepted (2026-12-05; aligns with platform `ADR-015`, `ADR-016`, and `ADR-017`).

- **Unified statechart (`HFSM2 v2.12.1`, MIT):** `DeviceStateMachine` adopts the same `HFSM2` single-header engine as `muon_instrumentd` (`ContextT<StateSnapshot&>`, `static_assert`-checked `ChangeTo<S>()`, `HFSM2_ENABLE_TRANSITION_HISTORY` ON / `STRUCTURE_REPORT` OFF), keeping `device_state_machine.hh` API and `daq_device.yaml` contract conformance 100% unchanged.
- **Primitive lease & provenance:** `muon_daqd` stays strictly policy-free while exposing an optional lightweight control lease (`POST /api/v1/daq/lease` + `X-Muon-Lease-Id`), short trigger parameter names `fired_strips` (FX3 `0x05`, alias `threshold_count`) and `trigger_layers` (FX3 `0x81`), `campaign_id` / `run_type` manifest fields, and self-describing MCAP `muon.trigger_threshold_config` attachments.
- **Live ZMQ tap resilience (3-hour live soak finding):** Default `RawStreamTapConfig::sndhwm` is raised from `64` to `512` (matching `SlabStore`), and `LiveZmqRawSource` tracks `sequence_no` gaps explicitly in `dropped_chunks_before`.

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
