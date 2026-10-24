# Real-time event builder requirements

Status: feature requirements reorganized from the original `event_builder.md`; implementation and validation are not implied. Related requirement: [FR-012](../feature-requirements.md). See [ADR-006](../architecture-decisions.md) for placement in the acquisition pipeline.

This document defines hardware-independent behavior. The [FX3 profile](event-builder-fx3.md) defines the current hardware's frame hierarchy and event identity. Other hardware targets must define their own decoding and identity rules from their authoritative references; do not assume USB, ADM boards, chips, or `trigger_id` exist on every target.

## Ownership and boundary

Event building is a downstream consumer of the DAQ stream ([ADR-006](../architecture-decisions.md)) and belongs to the future `recon` module of core, as in the platform [system architecture](../../../../platform/docs/architecture/system_architecture.md) §5. This specification is staged under `daq/doc/` until that module exists.

- The decode stage (future `preprocess`) turns raw bytes into validated fragment records. Raw bytes are never input to event building, and full event aggregation does not belong in the decode stage.
- The published event frame is the canonical downstream handoff. Live and replay ingress share this path ([acquisition sources](acquisition-sources.md)). Record fields are drafted in [`contracts/science/pipeline/`](../../../contracts/science/pipeline/README.md).
- Debug and monitoring consumers may observe intermediate outputs (decoded fragments, diagnostics, builder metrics, lifecycle notifications), but these never replace the event frame.

## Incremental stream processing

- Consume incoming data continuously and decode incrementally as fragments arrive, rather than collecting a whole acquisition for offline decoding.
- Validate framing and fields according to the selected hardware specification, then immediately route decoded payloads into in-progress events using that target's event identity rule.
- Preserve source identity, timing, and diagnostic metadata. Support fragment arrival order differing from detector/source order.
- Publish built events for downstream monitoring and optional derived-event persistence. Preserve the independent raw persistence path.

## Completion and incomplete events

Support completion based on expected source coverage and/or timeout-based flushing of incomplete events. For FX3, source coverage means expected ADM board coverage. Make expected coverage and timeout policy explicit; distinguish complete events from timeout-flushed events and expose missing coverage.

Use bounded buffering and explicit overload/loss reporting so event building cannot stall raw acquisition or persistence. Define behavior for incomplete, late, duplicate, out-of-order, or discontinuous input before implementation. Concrete limits and late/duplicate policies are not yet specified.

Expected source coverage comes from the run configuration, never from a hard-coded source count. An event is complete when every expected source is present and no fatal fragment corruption blocks publication. Flush events as partial when the assembly timeout expires, so one missing source cannot stall the stream; never hold a partial event indefinitely.

Proposed default for duplicates (not yet decided): when the same event key and source index arrive more than once, keep the first accepted fragment and record the duplicate. Replace it only under an explicitly documented, deterministic rule, for example a later fragment with a better validation state.

## Fragment diagnostics

The decode stage may drop invalid fragments from the main path, but it must expose enough diagnostics for event building and monitoring to distinguish missing, corrupted, out-of-order and duplicate source contributions. Diagnostics include validation flags, the CRC result where the target has one, the fragment's raw stream offset, per-fragment decode warnings and a reference to the malformed-fragment diagnostic record.

## Event status and reasons

Every published event carries an explicit status, the completion reason and its expected, received and missing source coverage. Initial status vocabulary, extended only additively:

| Status | Meaning |
| --- | --- |
| `complete` | All expected sources present; no fatal corruption. |
| `partial_timeout` | Flushed by the assembly timeout before expected coverage was reached. |
| `partial_corrupt` | Published with one or more corrupt contributions; corruption flags are inherited from fragment metadata. |
| `duplicate_conflict` | Conflicting duplicate contributions were not resolved by the duplicate policy. |

Incomplete publication always carries a reason code.

## Publication

Publish finalized events through a generic publisher interface (`publish(event_frame)` with an ack, retry or drop result), not directly into one hard-coded sink. Required properties:

- non-blocking or bounded-blocking behavior, consistent with the bounded-buffering rule above;
- visible backpressure;
- accounting of every publish result;
- complete and partial events routed alike.

Example consumer classes: in-process subscriber, queue or socket publisher, file or database sink, monitoring/metrics sink. Consumers need not receive the same payload richness: publish the canonical full event frame and use thin per-consumer adapters.

## Observability

Expose, as side outputs that never replace the event frame:

- counts of in-progress events, timeouts, duplicates, corrupt contributions and publish failures;
- per-source coverage summaries;
- event lifecycle notifications: created, updated, completed, timed out.

Optional observers attach to decoded-fragment output, builder metrics, lifecycle notifications and debug dumps. These outputs feed the muography monitoring below and hardware debugging.

## Failure surfacing

Event building must not silently lose ambiguity. Surface missing source contributions, invalid or corrupt contributions, duplicates, impossible state transitions and publish failures, each with a counter and, for published events, a reason code.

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
- Fixtures for complete, timeout-partial, duplicate and corrupt cases each produce the specified status, reason code, coverage and counter values.
- A slow or failing consumer produces visible backpressure and counted publish failures without stalling event building or raw persistence.
- Lifecycle notifications and observability counters agree with the fixture event history.

Target-specific identity and decoding tests are defined in the applicable hardware profile. Keep the design minimal; this separation of requirements does not require a generic plugin framework.

## Reference design (non-normative)

Carried over from the original platform design note; a starting point, not a requirement.

- Keep an in-memory event table keyed by acquisition context and event key. Each entry holds the event header and lifecycle timestamps, the expected coverage for the run, received fragments indexed by source, duplicate/conflict bookkeeping, a timeout deadline and quality flags.
- Merge flow: receive a validated fragment; locate or create the entry by event key; merge the contribution under its source index; update coverage, timestamps and diagnostics; check the completion policy; if complete or expired, finalize and publish.
- Minimal module split: the decode stage holds the stream reader, the target's frame decoders and fragment emission; event building holds the event table, merge logic, completion policy, event-frame schema and publisher interface.
- First implementation scope: single process, in-memory table, coverage and timeout completion, one in-process publisher, and fixtures for complete, partial, duplicate and corrupt cases. Do not couple it to database persistence, UI transport, imaging or full tracking.
