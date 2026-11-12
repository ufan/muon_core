# DAQ Host-Side State Machine

## Purpose

This document defines the formal host-side DAQ state machine for implementation reference.
The authoritative machine-readable contract table is [`../../../contracts/science/fsm/daq_device.yaml`](../../../contracts/science/fsm/daq_device.yaml) (schemas decide; prose explains).

It is derived from:

- [`ref/fx3/gen1/formal_protocol_spec.md`](../../ref/fx3/gen1/formal_protocol_spec.md)
- [`ref/fx3/gen1/pic/device_state_model.puml`](../../ref/fx3/gen1/pic/device_state_model.puml)
- [DAQ architecture decisions](../architecture-decisions.md)

This is the host service state machine, not the raw device-internal state machine. It includes additional orchestration states needed for robust service behavior.

## Design rules

- one command writer only
- one active command in flight at a time
- every command expecting a device reply must start a status timeout
- missing or invalid status must force controlled recovery
- transport data faults during acquisition must force controlled recovery
- state transitions must be observable as structured events

## State set

The host service uses these stable states:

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

## Event set

Recommended implementation event names:

- `connect_req`
- `connect_ok`
- `connect_fail`
- `disconnect_req`
- `transport_lost`
- `check_req`
- `config_req`
- `config_complete`
- `start_req`
- `stop_req`
- `status_ok`
- `status_error`
- `status_timeout`
- `stream_fault`
- `recovery_stop_sent`
- `recovery_complete`
- `consumer_degraded`
- `consumer_restored`
- `shutdown_req`

## Guard conventions

Recommended guards:

- `transport_open`
- `no_command_in_flight`
- `run_config_valid`
- `link_known`
- `all_required_config_applied`
- `acquisition_enabled`
- `stop_acknowledged`
- `recovery_budget_remaining`

## Action conventions

Recommended actions referenced in the tables:

- `open_transport`
- `close_transport`
- `clear_session`
- `reset_host_volatile_state`
- `emit_state_event`
- `emit_alarm`
- `send_check`
- `send_next_config_cmd`
- `send_start`
- `send_stop`
- `start_status_timer`
- `cancel_status_timer`
- `record_status`
- `record_fault`
- `begin_stream_ingest`
- `end_stream_ingest`
- `open_run_artifacts`
- `close_run_artifacts`
- `mark_degraded`
- `clear_degraded`

## State invariants

### `disconnected`

- transport closed
- no command in flight
- no active run
- no stream ingest

### `connecting`

- transport open in progress
- no device command sent yet

### `idle`

- transport open
- no acquisition active
- no command in flight
- volatile device configuration must be treated as unknown unless freshly established

### `checking`

- `Check(0x01)` in flight
- status timer active

### `link_ready`

- transport open
- connected ADM bitmap known from latest successful check
- no acquisition active

### `configuring`

- one configuration command in flight at a time
- status timer active whenever a config command is in flight

### `ready`

- required configuration accepted
- acquisition not yet started

### `starting`

- `Start(0x07,0x01)` in flight
- status timer active
- stream ingest not yet considered active until start is acknowledged

### `acquiring`

- stream ingest active
- raw persistence active
- live fan-out active
- device expected to emit USB frames

### `stopping`

- `Stop(0x07,0x00)` in flight or stop sequence in progress
- acquisition shutdown in progress

### `fault_recovery`

- no new user commands accepted except internal recovery actions
- service trying to restore a clean post-stop or disconnected baseline

### `degraded`

- main acquisition state remains otherwise valid
- one or more non-fatal downstream or consumer health conditions exist

`degraded` is best modeled as an orthogonal health flag over the primary lifecycle state, but if the implementation prefers a single flat enum, it may also be represented as a state class with remembered previous lifecycle state.

## Transition table

The primary lifecycle transitions are defined below.

| Current state | Event | Guard | Actions | Next state |
| --- | --- | --- | --- | --- |
| `disconnected` | `connect_req` | `no_command_in_flight` | `open_transport`, `emit_state_event` | `connecting` |
| `connecting` | `connect_ok` | `transport_open` | `reset_host_volatile_state`, `emit_state_event` | `idle` |
| `connecting` | `connect_fail` | none | `record_fault`, `close_transport`, `emit_alarm`, `emit_state_event` | `disconnected` |
| `idle` | `disconnect_req` | none | `close_transport`, `clear_session`, `emit_state_event` | `disconnected` |
| `idle` | `check_req` | `transport_open and no_command_in_flight` | `send_check`, `start_status_timer`, `emit_state_event` | `checking` |
| `checking` | `status_ok` | returned op is `0x01` | `cancel_status_timer`, `record_status`, `emit_state_event` | `link_ready` |
| `checking` | `status_error` | none | `cancel_status_timer`, `record_fault`, `emit_alarm`, `emit_state_event` | `idle` |
| `checking` | `status_timeout` | none | `record_fault`, `emit_alarm`, `send_stop`, `start_status_timer`, `emit_state_event` | `fault_recovery` |
| `checking` | `disconnect_req` | none | `cancel_status_timer`, `close_transport`, `clear_session`, `emit_state_event` | `disconnected` |
| `link_ready` | `config_req` | `run_config_valid and no_command_in_flight` | `send_next_config_cmd`, `start_status_timer`, `emit_state_event` | `configuring` |
| `link_ready` | `check_req` | `no_command_in_flight` | `send_check`, `start_status_timer`, `emit_state_event` | `checking` |
| `link_ready` | `disconnect_req` | none | `close_transport`, `clear_session`, `emit_state_event` | `disconnected` |
| `configuring` | `status_ok` | more config commands pending | `cancel_status_timer`, `record_status`, `send_next_config_cmd`, `start_status_timer` | `configuring` |
| `configuring` | `status_ok` | no more config commands pending and `all_required_config_applied` | `cancel_status_timer`, `record_status`, `emit_state_event` | `ready` |
| `configuring` | `status_error` | none | `cancel_status_timer`, `record_fault`, `emit_alarm`, `send_stop`, `start_status_timer`, `emit_state_event` | `fault_recovery` |
| `configuring` | `status_timeout` | none | `record_fault`, `emit_alarm`, `send_stop`, `start_status_timer`, `emit_state_event` | `fault_recovery` |
| `configuring` | `stop_req` | `no_command_in_flight` or current command can be abandoned by policy | `send_stop`, `start_status_timer`, `emit_state_event` | `stopping` |
| `ready` | `start_req` | `all_required_config_applied and no_command_in_flight` | `open_run_artifacts`, `send_start`, `start_status_timer`, `emit_state_event` | `starting` |
| `ready` | `config_req` | `run_config_valid and no_command_in_flight` | `send_next_config_cmd`, `start_status_timer`, `emit_state_event` | `configuring` |
| `ready` | `stop_req` | `no_command_in_flight` | `send_stop`, `start_status_timer`, `emit_state_event` | `stopping` |
| `ready` | `disconnect_req` | none | `close_transport`, `clear_session`, `emit_state_event` | `disconnected` |
| `starting` | `status_ok` | returned op is `0x07` with start accepted | `cancel_status_timer`, `record_status`, `begin_stream_ingest`, `emit_state_event` | `acquiring` |
| `starting` | `status_error` | none | `cancel_status_timer`, `record_fault`, `close_run_artifacts`, `emit_alarm`, `send_stop`, `start_status_timer`, `emit_state_event` | `fault_recovery` |
| `starting` | `status_timeout` | none | `record_fault`, `close_run_artifacts`, `emit_alarm`, `send_stop`, `start_status_timer`, `emit_state_event` | `fault_recovery` |
| `acquiring` | `stop_req` | `no_command_in_flight` | `send_stop`, `start_status_timer`, `emit_state_event` | `stopping` |
| `acquiring` | `stream_fault` | none | `record_fault`, `emit_alarm`, `end_stream_ingest`, `send_stop`, `start_status_timer`, `emit_state_event` | `fault_recovery` |
| `acquiring` | `transport_lost` | none | `record_fault`, `emit_alarm`, `end_stream_ingest`, `close_run_artifacts`, `emit_state_event` | `disconnected` |
| `acquiring` | `status_timeout` | none | `record_fault`, `emit_alarm`, `end_stream_ingest`, `send_stop`, `start_status_timer`, `emit_state_event` | `fault_recovery` |
| `stopping` | `status_ok` | returned op is `0x07` with stop accepted | `cancel_status_timer`, `record_status`, `end_stream_ingest`, `close_run_artifacts`, `reset_host_volatile_state`, `emit_state_event` | `idle` |
| `stopping` | `status_error` | none | `cancel_status_timer`, `record_fault`, `end_stream_ingest`, `close_run_artifacts`, `emit_alarm`, `emit_state_event` | `fault_recovery` |
| `stopping` | `status_timeout` | none | `record_fault`, `end_stream_ingest`, `close_run_artifacts`, `emit_alarm`, `emit_state_event` | `fault_recovery` |
| `fault_recovery` | `recovery_stop_sent` | none | `start_status_timer` | `fault_recovery` |
| `fault_recovery` | `status_ok` | returned op is `0x07` with stop accepted | `cancel_status_timer`, `record_status`, `reset_host_volatile_state`, `close_run_artifacts`, `emit_state_event` | `idle` |
| `fault_recovery` | `status_timeout` | `recovery_budget_remaining` | `record_fault`, `emit_alarm`, `send_stop`, `start_status_timer` | `fault_recovery` |
| `fault_recovery` | `status_timeout` | not `recovery_budget_remaining` | `record_fault`, `emit_alarm`, `close_transport`, `clear_session`, `emit_state_event` | `disconnected` |
| `fault_recovery` | `disconnect_req` | none | `close_transport`, `clear_session`, `emit_state_event` | `disconnected` |

## Degraded-mode transitions

`degraded` should usually not replace the primary lifecycle state. It should annotate it.

Recommended degraded transitions:

| Health flag state | Event | Guard | Actions | Next health flag state |
| --- | --- | --- | --- | --- |
| normal | `consumer_degraded` | non-fatal consumer failure or lag threshold exceeded | `mark_degraded`, `emit_alarm`, `emit_state_event` | degraded |
| degraded | `consumer_restored` | all degraded conditions cleared | `clear_degraded`, `emit_state_event` | normal |

Examples of degraded conditions:

- preprocess consumer disconnected
- debug websocket consumers dropped
- consumer queue overflow for best-effort subscribers
- persistence mirror unavailable while primary raw persistence still works

Examples of non-degraded fatal conditions:

- primary raw persistence unavailable
- transport unavailable
- unrecoverable command/status path fault

## Command acceptance matrix

This table defines whether a user-originated control request is accepted in each state.

| State | `connect_req` | `check_req` | `config_req` | `start_req` | `stop_req` | `disconnect_req` |
| --- | --- | --- | --- | --- | --- | --- |
| `disconnected` | accept | reject | reject | reject | reject | noop |
| `connecting` | reject | reject | reject | reject | reject | accept |
| `idle` | noop | accept | reject | reject | reject | accept |
| `checking` | reject | reject | reject | reject | reject or defer | accept |
| `link_ready` | noop | accept | accept | reject | reject | accept |
| `configuring` | reject | reject | reject or queue policy-defined | reject | accept | reject or defer |
| `ready` | noop | reject | accept | accept | accept | accept |
| `starting` | reject | reject | reject | reject | accept | reject or defer |
| `acquiring` | noop | reject | reject | reject | accept | reject or map to `stop_req` then disconnect |
| `stopping` | reject | reject | reject | reject | noop | reject or defer |
| `fault_recovery` | reject | reject | reject | reject | reject | accept |

## Status frame interpretation rules

These rules are required for transition logic:

- `return_op_type = 0x00` means command decode error and must be treated as `status_error`
- `return_op_type in {0x01..0x07}` means front-end acknowledgement bitmap in `value`
- `return_op_type = 0x81` means backend command result, where zero is failure and non-zero is success

Recommended acceptance check:

- the returned `return_op_type` must match the command currently in flight
- the acknowledgement bitmap must satisfy the policy for selected boards
- otherwise the result becomes `status_error`

## Stream fault rules in `acquiring`

The following should raise `stream_fault`:

- USB frame index discontinuity
- persistent transport read failures
- unrecoverable raw persistence failure
- packet integrity failure above configured tolerance

The following should not force `fault_recovery` by default:

- best-effort consumer disconnect
- websocket observer disconnect
- transient lag in non-durable debug subscribers

## Host-side recovery policy

Recommended recovery sequence:

1. mark current run degraded or aborted
2. stop live stream ingest
3. attempt protocol-level `Stop`
4. wait for stop acknowledgement within timeout
5. if acknowledged, return to `idle`
6. if not acknowledged after bounded retries, close transport and move to `disconnected`

This matches the protocol requirement that the host should send `Stop` and treat the device as reset/recovering.

## Run/session side effects by state

| State entry | Required side effects |
| --- | --- |
| `idle` | no active run, volatile configuration considered cleared |
| `link_ready` | connected ADM bitmap stored |
| `configuring` | configuration plan in progress |
| `ready` | configuration snapshot frozen for possible run start |
| `starting` | run id allocated, raw artifacts opened |
| `acquiring` | persistence and live fan-out enabled |
| `stopping` | run closing in progress |
| `fault_recovery` | run marked abnormal, recovery counters incremented |
| `disconnected` | transport context and session ownership released |

## Implementation notes

- implement the table directly rather than scattering rules across transport, UI, and service handlers
- keep the current command, selected boards, timeout deadline, and recovery retry count in explicit state context
- emit one structured transition record for every accepted state transition
- unit-test the transition table with protocol-level fixtures and mock transport/status inputs

## Recommended next artifacts

After this reference table, the next implementation-facing artifacts should be:

1. typed event enum and state enum in C++
2. transition function skeleton and tests
3. command-in-flight context structure
4. structured status-frame validator
5. recovery policy constants and configuration
