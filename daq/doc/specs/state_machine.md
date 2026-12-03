# DAQ Host-Side State Machine (`schema_version: 2`)

## Purpose

This document explains the formal board-independent host DAQ lifecycle state machine and its orthogonal status dimensions.
The authoritative machine-readable contract table is [`../../../contracts/science/fsm/daq_device.yaml`](../../../contracts/science/fsm/daq_device.yaml) (`schema_version: 2`; schemas decide, prose explains).

Hardware-specific wire opcodes, status-frame byte validation, USB alignment rules, post-`Stop` register retention, and multi-step `IBoardWorkflow` recipes live in target reference profiles under `daq/ref/<target>/` — for the first target, [`../../ref/fx3/gen1/formal_protocol_spec.md`](../../ref/fx3/gen1/formal_protocol_spec.md) and [`../../ref/fx3/gen1/profile.yaml`](../../ref/fx3/gen1/profile.yaml) (see [DAQ architecture decisions](../architecture-decisions.md) `ADR-007` and `ADR-008`).

## Core design rules

- **Board-independent outer lifecycle (`Approach B`):** Clients, supervisors, and CLI/UI adapters observe a fixed 9-state lifecycle regardless of readout board generation (`fx3/gen1`, future Ethernet/PCIe/waveform boards). Multi-command hardware sequences execute inside `IBoardWorkflow` step chains and report `{substate, step_index, step_total}` progress without changing the outer state enum.
- **Single command/transaction owner:** At most one hardware command transaction (`CommandTransaction`) is in flight at any time, tracked with `transaction_id`, `connection_epoch`, and a bounded deadline (`2000 ms` default, `DAQ-7`).
- **Post-stop restart efficiency (`DAQ-14`):** Clean acquisition stop transitions **`stopping → ready`** (`rearm_volatile_only = true`). A subsequent `start_req` (`ready → starting`) runs `begin_rearm_start_workflow` to restore only volatile registers cleared by `Stop` while skipping unchanged preserved registers (`Th_data` and `TriggerLayers` on `fx3/gen1`). Any explicit `config_req` (`standby/ready → configuring → ready`) always runs `begin_full_config_workflow` (`rearm_volatile_only = false`).
- **Deadlock-free recovery & latched faults (`DAQ-8`, `DAQ-15`):** Entering `fault::recovering` (including on `stopping` failure/timeout or `abort_req`) unconditionally starts `begin_recover_workflow` and its deadline timer. Exhausting `max_recovery_attempts` (`3` by default) or hitting `storage_full` transitions to `fault::latched` until operator `reset_req` or `disconnect_req`. Initial link/probe failure in `initializing` closes transport directly to `disconnected` without broadcasting `Stop`.
- **Orthogonal `DaqStatus` & pure `CompositeHealth()` (`DAQ-13`):** Link quality (`LinkState`), persistence capacity (`StorageState`), stream framing (`ContinuityState`), and downstream consumer lag (`consumer_degraded`) are tracked orthogonally alongside the primary lifecycle state. `CompositeHealth()` is computed purely as `max(lifecycle_or_sticky_fault, storage_health, continuity_health, consumer_degraded)` so lifecycle transitions never overwrite active degradation.

## Primary 9-state set & `FaultSubstate`

| State | C++ enum | Meaning & invariant |
| --- | --- | --- |
| `disconnected` | `kDisconnected` | Transport closed; no active command transaction, workflow, or stream ingest. |
| `initializing` | `kInitializing` | Transport opening and board/link discovery workflow in progress (`fx3/gen1`: open USB, flush stale `EP 0x81`, `Check(0x01)`). |
| `standby` | `kStandby` | Transport and link online (`LinkState::kOnline`); quiescent baseline; full configuration required before starting a run. |
| `configuring` | `kConfiguring` | Full configuration workflow in progress (`fx3/gen1`: `0x02`, `0x03`, `0x04`, `0x05`, `0x06`, `0x81`). |
| `ready` | `kReady` | Configuration baseline valid (`rearm_volatile_only == false` after `configuring`, `true` after clean `stopping`); ready for `start_req`, `config_req`, `reset_req`, or `disconnect_req`. |
| `starting` | `kStarting` | Run artifacts opened; start workflow in progress (`begin_start_workflow` or `begin_rearm_start_workflow`). |
| `running` | `kRunning` | Acquisition active; `IStreamDemuxer`, live SHM/RAM tap, and optional segment recorder running. |
| `stopping` | `kStopping` | Orderly stop and stream drain workflow in progress (`fx3/gen1`: broadcast `Stop(0x07, 0x00)` + drain `EP 0x81`). |
| `fault` | `kFault` | Abnormal condition qualified by `FaultSubstate`: `recovering` (active bounded recovery workflow toward `standby`) or `latched` (retries exhausted or `storage_full`; awaits `reset_req` or `disconnect_req`). |

## Event set

### User commands (`kind: user_command`)

- `connect_req`: Open transport and run board initialization workflow (`disconnected → initializing`).
- `disconnect_req`: Close transport and release session from quiescent or fault states (`initializing`, `standby`, `ready`, `fault::recovering`, `fault::latched → disconnected`).
- `config_req`: Apply a full configuration (`standby`, `ready → configuring`).
- `start_req`: Open run artifacts and arm acquisition (`ready → starting`).
- `stop_req`: Orderly run stop and stream drain (`starting`, `running → stopping`).
- `abort_req`: Immediate supervisory cancellation of an active workflow or run (`configuring`, `starting`, `running → fault::recovering`).
- `reset_req`: Reset configuration baseline (`ready → standby`) or re-arm recovery from a latched fault (`fault::latched → fault::recovering`).

### Workflow, transport, stream, storage & health events

- `workflow_step`: Intermediate step acknowledged inside an active `IBoardWorkflow`; updates `{substate, step_index, step_total}`.
- `workflow_ok`: Final step of the active `IBoardWorkflow` succeeded.
- `workflow_fail`: Active workflow step failed validation or device NACK after per-command transaction retries.
- `workflow_timeout`: Active workflow step exceeded transaction deadline (`2000 ms` default).
- `transport_lost`: Underlying USB/socket transport disconnected (`any connected state → disconnected`).
- `stream_fault`: Fatal stream framing/integrity/read error during `running` (`running → fault::recovering`).
- `storage_full`: Protected raw storage reached capacity without overwrite permission (`ready`, `starting`, `running`, `fault::recovering → fault::latched`).
- `consumer_degraded` / `consumer_restored`: Orthogonal downstream consumer health transitions (`DAQ-13`).

## Command acceptance matrix (`DAQ-14`)

Every `(state, fault_substate)` and user command pair resolves deterministically to `accept` or `reject`:

| State (`fault_substate`) | `connect_req` | `disconnect_req` | `config_req` | `start_req` | `stop_req` | `abort_req` | `reset_req` |
| --- | --- | --- | --- | --- | --- | --- | --- |
| `disconnected` (`none`) | accept | reject | reject | reject | reject | reject | reject |
| `initializing` (`none`) | reject | accept | reject | reject | reject | reject | reject |
| `standby` (`none`) | reject | accept | accept | reject | reject | reject | reject |
| `configuring` (`none`) | reject | reject | reject | reject | reject | accept | reject |
| `ready` (`none`) | reject | accept | accept | accept | reject | reject | accept |
| `starting` (`none`) | reject | reject | reject | reject | accept | accept | reject |
| `running` (`none`) | reject | reject | reject | reject | accept | accept | reject |
| `stopping` (`none`) | reject | reject | reject | reject | reject | reject | reject |
| `fault` (`recovering`) | reject | accept | reject | reject | reject | reject | reject |
| `fault` (`latched`) | reject | accept | reject | reject | reject | reject | accept |

## Orthogonal status dimensions & `CompositeHealth()` (`DAQ-13`)

`DaqStatus` reports orthogonal dimensions alongside `DaqState` and `FaultSubstate`:

- `LinkState`: `kOffline`, `kProbing`, `kOnline`, `kDegraded`, `kLost`
- `StorageState`: `kDisabled` (live-only SHM tap), `kReady`, `kRecording`, `kLowWatermark`, `kFull`
- `ContinuityState`: `kClean`, `kGapsDetected` (tracks `dropped_frames`, `crc_errors`, and deadtime-corrected `validated_live_time_ns`)
- `consumer_degraded`: `bool` (best-effort WebSocket or downstream `preprocess` consumer lag)

`CompositeHealth()` evaluates strictly in severity order (`kFault > kDegraded > kOk`):

1. `Health::kFault` if `lifecycle == kFault`, a transport/probe fault is sticky on `disconnected`, or `storage_state == kFull`.
2. `Health::kDegraded` if `consumer_degraded == true`, `storage_state == kLowWatermark`, or `continuity_state == kGapsDetected`.
3. `Health::kOk` otherwise.

## Target adapter boundary (`IBoardAdapter`, `ADR-008`)

Target-specific wire details do not appear in `daq_device.yaml`. Instead, each target implements `IBoardAdapter`:

- `fx3/gen1` (`core/daq/ref/fx3/gen1/profile.yaml`, `muon::daq::ValidateFx3StatusFrame` in `muon/daq/hardware/fx3_protocol.hh`):
  - `0xFA <op> <val> 0xFE` 4-byte status validation (`0x00` decode-error resend up to 2 times before `workflow_fail`, `0x01` non-zero board bitmap, `0x02..0x07` selected-board bitmap match, `0x81` non-zero backend ack).
  - Shared `EP 0x81` Level-1 demux (`IStreamDemuxer`) separating 4-byte `FA..FE` status frames from `55 AA FF 80` USB acquisition frames without heap allocation.
  - Post-`Stop` register retention: `stopping → ready` sets `rearm_volatile_only = true`, causing the next `start_req` to run `starting_rearm_volatile` (`0x02`, `0x03`, `0x05`, `0x06`, `0x07 Start`) while skipping `0x04` (`Th_data`) and `0x81` (`TriggerLayers`).
