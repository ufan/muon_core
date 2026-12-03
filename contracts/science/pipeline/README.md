# Pipeline record contracts

Status: proposed field lists; no schema yet. Carried over from the original platform event-builder and online-pipeline
design notes. Behaviour is specified in the [event builder requirements](../../../daq/doc/specs/event-builder.md);
target-specific names are mapped in hardware profiles such as the
[FX3 profile](../../../daq/doc/specs/event-builder-fx3.md#record-mapping). The machine-readable schema
replaces these tables when the decode stage or event building is implemented; until then, prose
explains and nothing here is frozen.

Fields are hardware-independent. Do not assume USB, ADM boards, chips or `trigger_id` on every target.
Live and replay sources produce identical records ([acquisition sources](../../../daq/doc/specs/acquisition-sources.md)).

## `raw_stream_chunk` (source adapter → decode stage)

Machine-readable schema: [`raw_stream_chunk.schema.json`](raw_stream_chunk.schema.json) (`DAQ iteration 1`, Task 5; `daq:ADR-009`, `daq:FR-011`).
Ordered raw bytes as observed by the live SHM/RAM tap or segment replay reader; the source never decodes inner detector hits.

| Field | Required | Meaning |
|---|---|---|
| bytes | yes | Byte-exact chunk, in source order. |
| source metadata | yes | Run, device, file or stream identity. |
| host observation timestamp | yes | Meaning set by the declared clock policy. |
| clock policy | yes | Live runtime clock, replay host time or preserved recorded time. |
| recorded timestamp | optional | Original run's host time, when replaying. |
| source offset | optional | Offset in the recording or stream, for reproducing failures. |
| replay pacing metadata | optional | Pacing mode and scale. |

## `decoded_board_frame` (decode stage → event building)

One validated record per decoded source contribution.

| Field | Required | Meaning |
|---|---|---|
| `run_id` | yes | Acquisition run identity. |
| `stream_id` / `device_id` | yes | Source stream or device identity. |
| event key | yes | The target's strict event key. |
| source index | yes | Which source (board) contributed this fragment. |
| sequence metadata | yes | Per-source frame counter, diagnostic only. |
| synchronization metadata | yes, where the target has it | Preserved, never a grouping key. |
| detector timestamp | if present in the transport frame | Detector-side timing context; separate from host time. |
| payloads | yes | Decoded per-channel/chip payloads, including empty ones. |
| validation flags | yes | Outcome of framing and field validation. |
| `host_receive_ts` | yes | Host receive time, microsecond precision or better. |
| CRC result | optional | Where the target defines one. |
| raw stream offset | optional | Byte or packet offset in the raw stream, for tracing back to raw capture. |
| malformed-fragment reference | optional | Link to the diagnostic side channel. |
| decode warnings | optional | Per-fragment non-fatal warnings. |

## `event_frame` (event building → downstream consumers)

One record per logical event; the canonical downstream handoff.

| Field | Required | Meaning |
|---|---|---|
| `run_id` | yes | Acquisition run identity. |
| `event_id` | yes | Host-assigned event identity. |
| event key | yes | The target's strict event key. |
| `event_status` | yes | `complete`, `partial_timeout`, `partial_corrupt`, `duplicate_conflict` (see the event builder requirements). |
| completion reason | yes | Why the event was finalized; reason code for incomplete events. |
| expected / received / missing coverage | yes | Source coverage, expected from the run configuration. |
| fragments | yes | The merged `decoded_board_frame` contributions, by source index. |
| `host_first_seen_ts`, `host_last_update_ts`, `host_completed_ts` | yes | Host lifecycle timestamps. |
| synchronization summary | recommended | Summary and consistency of the sources' synchronization metadata. |
| detector timestamp summary | recommended | |
| duplicate count | recommended | Duplicate contributions seen for this event. |
| corruption flags | recommended | Inherited from fragment metadata. |
| `schema_version` | recommended | Version of this record contract. |
