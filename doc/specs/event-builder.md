# Real-time event builder requirements

Status: feature requirements reorganized from the original `event_builder.md`; implementation and validation are not implied. Related requirement: [FR-012](../feature-requirements.md). See [ADR-006](../architecture-decisions.md) for placement in the acquisition pipeline.

This document defines hardware-independent behavior. The [FX3 profile](event-builder-fx3.md) defines the current hardware's frame hierarchy and event identity. Other hardware targets must define their own decoding and identity rules from their authoritative references; do not assume USB, ADM boards, chips, or `trigger_id` exist on every target.

## Incremental stream processing

- Consume incoming data continuously and decode incrementally as fragments arrive, rather than collecting a whole acquisition for offline decoding.
- Validate framing and fields according to the selected hardware specification, then immediately route decoded payloads into in-progress events using that target's event identity rule.
- Preserve source identity, timing, and diagnostic metadata. Support fragment arrival order differing from detector/source order.
- Publish built events for downstream monitoring and optional derived-event persistence. Preserve the independent raw persistence path.

## Completion and incomplete events

Support completion based on expected source coverage and/or timeout-based flushing of incomplete events. For FX3, source coverage means expected ADM board coverage. Make expected coverage and timeout policy explicit; distinguish complete events from timeout-flushed events and expose missing coverage.

Use bounded buffering and explicit overload/loss reporting so event building cannot stall raw acquisition or persistence. Define behavior for incomplete, late, duplicate, out-of-order, or discontinuous input before implementation. Concrete limits and late/duplicate policies are not yet specified.

## Host-side aggregation timestamps

Each built event must carry a host-generated date/time timestamp describing host observation or aggregation, preserving at least microsecond precision. The original requirement calls for microsecond accuracy; timestamp representation alone does not establish clock accuracy, which must be measured or qualified on the test host.

Recommended fields:

| Field | Meaning |
| --- | --- |
| `host_first_seen_ts` | Host receive time of the first fragment belonging to the event. |
| `host_last_update_ts` | Host time when the latest fragment is merged. |
| `host_completed_ts` | Host time when the event is finalized and emitted, including timeout-flushed events. |

Prefer retaining all three for latency measurement and debugging. If only one is retained, use `host_aggregated_ts` for host completion time.

Use a high-resolution host system clock and a representation preserving microseconds or better, such as Unix epoch microseconds, a datetime with microsecond fields, a seconds/microseconds pair, or internal nanoseconds exported at microsecond precision. Keep detector timestamps and trigger metadata separately: host time is not the physical event time or proof of synchronization to the detector clock.

## Muography monitoring

Provide live muon-rate and track-quality inspection through the shared service interfaces. Define counted-muon selection, rate windows, track-quality metrics, throughput, and end-to-end latency targets before implementation; numerical targets are not yet agreed.

## Acceptance evidence

- Incremental fixtures split across arbitrary input boundaries produce the same events as equivalent continuous input.
- Permuted fragment arrival order preserves correct event association and metadata.
- Coverage completion and timeout flushing produce distinguishable results with correct missing-source information.
- A controllable test clock verifies timestamp lifecycle and microsecond-preserving serialization; host validation qualifies clock accuracy separately.
- Replay and hardware tests measure throughput, monitoring latency, queue bounds, and overload isolation against agreed targets.

Target-specific identity and decoding tests are defined in the applicable hardware profile. Keep the design minimal; this separation of requirements does not require a generic plugin framework.
