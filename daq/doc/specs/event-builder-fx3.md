# FX3 event builder profile

Status: FX3-specific feature requirements extracted from the original `event_builder.md`. Applies initially to `fx3/gen1`; other FX3 versions or variants require confirmation against their own references. Inherits the [general event builder requirements](event-builder.md), under [FR-012](../feature-requirements.md).

Authoritative current hardware contract: [ref/fx3/gen1/formal_protocol_spec.md](../../ref/fx3/gen1/formal_protocol_spec.md), particularly sections 6 and 7. This profile does not replace the wire specification. See the [hardware register](../supported-hardware.md).

## Event identity

- Use `trigger_id` as the only strict event key. Merge frames sharing a `trigger_id` into the same logical event within the active acquisition context.
- Decode and preserve synchronization IDs as auxiliary metadata: sampling-cycle context, diagnostic/analysis information, and possible alignment aids.
- Do not require matching `sync_id`, `frame_index`, ADM arrival order, or host receive order to merge fragments. DCM trigger assignment governs event identity, and different ADM boards' USB frames need not arrive in board order.
- The current wire specification expects matching synchronization IDs within an event and requires consistency checks. Record discrepancies without turning synchronization IDs into a second grouping key. Preserve both `dcm_sync_id` and `adm_sync_id` where available.

## Streaming decode pipeline

```text
USB byte stream
-> USB frame boundary detection, validation, and decoding
-> enclosed ADM frame decoding
-> all chip frame decoding
-> incremental board/chip payload aggregation by trigger_id
-> publish / optional derived persistence / monitor
```

Each USB frame contains exactly one ADM frame; the enclosing USB frame supplies `adm_index`. Decode and preserve chip payloads and relevant metadata according to the target wire specification, including empty chip frames. One event may gather up to eight ADM payloads for `fx3/gen1`.

Complete events using the configured expected ADM board coverage and/or flush incomplete events by timeout. Do not assume all eight boards are required for every run. Attach host timestamps using the [general semantics](event-builder.md).

`frame_index` is diagnostic metadata, not an event grouping condition. For `fx3/gen1`, discontinuity is a fault under the authoritative specification; expose it to the service recovery path. Do not silently treat a discontinuity as harmless reordering.

## Record mapping

How the generic [pipeline record fields](../../../contracts/science/pipeline/README.md) map onto `fx3/gen1`:

| Generic field | `fx3/gen1` |
| --- | --- |
| event key | `trigger_id` |
| source index | `adm_index`, supplied by the enclosing USB frame |
| sequence metadata | `frame_index` (diagnostic; discontinuity is a fault, see above) |
| synchronization metadata | `dcm_sync_id`, `adm_sync_id` (event frame: `sync_id_summary`) |
| expected/received/missing coverage | `expected_adm_mask`, `received_adm_mask`, `missing_adm_mask` over up to eight ADM boards |
| source payloads | decoded chip payloads, including empty chip frames |
| detector timestamp | the transport frame's detector-side timestamp, if present |

## Acceptance evidence

- Different ADM payloads with the same `trigger_id` merge even with permuted arrivals or differing synchronization metadata; synchronization inconsistencies remain observable.
- Different `trigger_id` values remain separate even when synchronization IDs match.
- USB/ADM/chip decoding, board identity, empty chip frames, and diagnostic fields agree with authoritative protocol fixtures.
- Coverage and timeout tests include missing boards; continuity faults reach the service fault/recovery path.
- Compare replay and real hardware behavior with the prototype `daemon-dev` reference while resolving discrepancies against `ref/fx3/gen1/`.

## Open policy details

Specify trigger counter wrap/reset and late-fragment handling across acquisition contexts, duplicate board fragments, timeout values, and expected-board configuration before implementation. Do not invent these behaviors from prototype code alone. For duplicate board fragments, the [general specification](event-builder.md#completion-and-incomplete-events) records a proposed keep-first default that still needs confirmation.
