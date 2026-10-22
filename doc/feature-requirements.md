# Feature requirements

Status: initial requirements baseline. Inclusion here does not imply implementation or validation.

| ID | Requirement | Acceptance evidence |
| --- | --- | --- |
| FR-001 | Explicit service-owned device states and validated transitions | Tests cover permitted and rejected transitions and observable state events. |
| FR-002 | Serialized commands with protocol-aligned status handling and deadlines | Mock transport tests cover ordering, status validation, timeout, and recovery; hardware tests confirm protocol behavior. |
| FR-003 | USB/FX3 transport behind a mockable boundary | The same control logic runs with mock transport and real hardware. |
| FR-004 | Raw append-only capture with rotation, run metadata, and explicit flush policy | Tests verify captured byte fidelity, ordering, file boundaries, and write-failure handling. |
| FR-005 | Replay of persisted raw streams | Captured fixtures replay in order with source/run metadata preserved. |
| FR-006 | Multiple independently bounded stream consumers | Tests cover slow consumers, disconnects, queue limits, and durable-consumer failure policy without consumer-induced ingest stalls. |
| FR-007 | Shared control, status, run/session, metrics, and subscription API | API tests exercise requests, invalid-state rejection, and live events. |
| FR-008 | Thin browser and instrument CLI adapters | Adapters exercise the shared API without independent device command ownership. |
| FR-009 | Hardware debugging and health visibility | Expose state, last command/status, timeouts, rates, continuity errors, queue depths, drops, and disconnects. |
| FR-010 | Remote access boundaries and auditing | Tests cover configured observe/control permissions and audit records. Define authentication and binding policy before remote deployment. |
| FR-011 | Preprocess integration as a stream consumer | Integration tests demonstrate raw feed delivery and consumer failure isolation. |
| FR-012 | Fast online event building for muography monitoring, including live muon rate and track quality | Tests verify event association and metric correctness with known fixtures; replay and hardware tests measure throughput, monitoring latency, queue bounds, and overload behavior against agreed targets without stalling raw capture. |

## Headless operation and external integration

Agreed deployment requirements (2026-10-21): one DCM per daemon, normally hosted in a headless instrument. Raw streams are pushed to an external server for backup; DAQ status and built/reconstructed event objects are pushed for monitoring. Local disk provides durable backup/cache during unstable or absent connectivity, allowing autonomous operation for days, weeks, or months as capacity permits. Retained data must be available for catch-up upload after reconnection and explicit export through local peripherals.

DAQ owns raw capture/spooling, run/segment identities, ordering and integrity metadata, capacity/status reporting, replay/resumable read interfaces, and live raw/event/status interfaces. The upper instrument layer owns server destinations and credentials, upload/retry and verified remote acknowledgements, retention/deletion policy, and upload/peripheral-export scheduling. Supply testable interfaces and integration fixtures for these responsibilities; do not require the DAQ core to implement the entire instrument/server system.

**Storage exhaustion policy:** when no space remains for continued retention and no confirmed remote backup permits safe reclamation, stop acquisition and raise a persistent alarm. Never overwrite unexported/unconfirmed raw data. Detect approaching exhaustion early enough to attempt a controlled stop; record any incomplete or uncertain tail. Network loss or a slow monitoring consumer alone must not stop locally sustainable acquisition.

Acceptance evidence must cover network outage/recovery, long-lived retained segments, interrupted/resumed export reads, restart recovery, confirmed-versus-unconfirmed retention handling, and capacity exhaustion. Verify that acquisition stops without overwriting retained data and that the alarm remains observable after process restart. Alarm acknowledgement/clearance and restart/resume policy still need a concrete prototype contract; reconnection alone does not prove safe storage reclamation.

Historical event catch-up policy (retained event objects versus regeneration from raw data), durability checkpoint intervals, and the precise transfer protocol remain open for prototype testing.

## Muography event building and monitoring

Provide an online event builder and lightweight track-quality processing downstream of the raw stream. Expose muon rate, track-quality indicators, and monitoring health through the shared service interfaces so operators can inspect acquisition in real time.

Detailed requirements are in the [general event builder specification](specs/event-builder.md) and [FX3 profile](specs/event-builder-fx3.md). For `fx3/gen1`, `trigger_id` is the strict event key; synchronization IDs remain diagnostic metadata. General requirements include incremental decoding, coverage/timeout completion, and host aggregation timestamps preserving microseconds.

Before implementation, resolve the remaining target-specific event lifecycle policies and define the counted-muon selection, rate windows, track-quality metrics, and target throughput and end-to-end monitoring latency. Handle incomplete, out-of-order, and discontinuous data explicitly, and report dropped or incomplete events so monitoring losses are visible.

Keep monitoring queues bounded and processing isolated from device control and raw persistence. Preserve raw capture for replay and cross-checking. Full offline reconstruction and analysis remain downstream responsibilities.

## Validation policy

Use test-driven development: demonstrate the required behavior or bug with a test before implementing it. Use mocks for deterministic failure cases and `ssh jw-muon-150test` for real DAQ hardware integration and debugging. Record test commands, results, and unperformed hardware validation.

## Scope exclusions

The initial version does not embed reconstruction or analysis, port the legacy GUI as the acquisition authority, or tie capture formats to a UI.

## Streaming data path

The streaming path must satisfy two requirements at the same time:

- persist raw data immediately
- feed live consumers without coupling them to persistence latency

Recommended write path:

```text
transport ingress
-> raw packet normalization
-> durable append-only writer
-> fan-out bus
```

Important rule:

- persistence happens before best-effort downstream fan-out

This gives you:

- replayable raw capture
- better failure containment
- a stable source for offline replay service

### Immediate persistence

The persistence layer should:

- append raw acquisition chunks quickly
- rotate files by run/session policy
- record side metadata such as run id, device id, start time, mode, and file boundaries
- fsync or equivalent by policy, not per packet unless required

Recommended outputs:

- raw binary stream files
- run manifest metadata
- optional chunk index for replay and debugging

### Replay support

Replay should use persisted raw stream as first-class input.

That means the persistence format should preserve:

- byte fidelity
- arrival ordering
- source metadata
- optional host timing metadata

The live DAQ system should therefore produce replayable artifacts by default.

## Fan-out and multi-consumer model

The DAQ stream must support multiple consumers that may disconnect without notice.

This implies a fan-out model with per-consumer isolation.

Required properties:

- one producer, many consumers
- bounded per-consumer queues
- consumer lag visibility
- explicit drop/disconnect policy
- no consumer allowed to stall raw persistence
- no consumer allowed to stall device ingest

Recommended consumer classes:

- preprocess pipeline ingress
- debug raw stream viewer
- decode observer
- metrics collector
- storage mirror
- engineering analysis tool

### Consumer policy

Consumers should be classified:

- durable consumers
- best-effort consumers

Examples:

- raw persistence is durable
- web debug subscribers are best-effort
- online preprocess may be durable or semi-durable depending on deployment

If a best-effort consumer disappears:

- drop its queue
- record the disconnect
- keep acquisition running

If a durable consumer fails:

- raise service health alarm
- decide by policy whether acquisition continues degraded or transitions to controlled stop

## Observability

Hardware debugging requires visibility into middle stages, not only final stored files.

The DAQ service should expose live observability for:

- current state machine state
- last command and last status frame
- status timeout count
- transport read rate
- raw packet rate and byte rate
- frame-index continuity errors
- persistence queue depth
- per-consumer queue depth
- consumer drops and disconnects

Optional live debug outputs:

- raw packet headers
- status frame log
- decoded USB frame summaries
- board coverage summaries from downstream stages

## Local and remote UI model

For current prototype tests, provide a CLI and a simple browser dashboard for quick iteration. Both must use the shared DAQ control/status API. This is a test interface for the headless service; acquisition must continue independently of connected clients.

The CLI toolset must be implemented and available before any local TUI or GUI development. Deliver the prototype CLI before the browser dashboard too. Local interactive interfaces may be added as needs emerge, but their control and inspection capabilities must also be available through the CLI and shared service API.

The UI should be a thin client over the service API.

Supported frontends may include:

- local desktop shell embedding a browser view
- local browser UI
- remote browser UI
- command-line control tool

All of them should use the same web API and event streams.

This avoids re-embedding hardware logic into each frontend.

## Security and deployment notes

Because remote control is required, do not treat the service API as trusted-local forever.

At minimum plan for:

- authentication
- role separation for observe vs control
- command audit log
- run/session audit metadata
- network binding policy

For embedded or lab deployment, this can start minimal, but the boundary should exist from the beginning.

## Non-goals for the first version

The first rewrite should avoid:

- embedding analysis logic in `daq/`
- embedding reconstruction logic in `daq/`
- tying persistence format to one UI
- allowing multiple independent command writers
- making web clients part of the control authority
