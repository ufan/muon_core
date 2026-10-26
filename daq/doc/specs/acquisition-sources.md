# Acquisition sources: live and replay ingress

Status: feature requirements migrated from the platform design note `online_pipeline.md`; implementation and validation are not implied. Related requirements: [FR-005](../feature-requirements.md) (replay of persisted raw streams) and [FR-012](../feature-requirements.md) (online event building). Rationale: platform [ADR-008](../../../../platform/docs/adr/ADR-008_data_sources_and_verification.md) and [system architecture](../../../../platform/docs/architecture/system_architecture.md) §7.

Live acquisition and replay of recorded raw data feed **one** pipeline: the same decode path, the same [event building](event-builder.md) and the same record contracts, with different ingress adapters. Replay is not a special-case reconstruction path. Physics simulation is not part of the project (platform ADR-008); a separate simulation project would have to present the same raw-stream contract.

```text
live source | replay source
-> raw stream chunks
-> decode and validation (future preprocess)
-> decoded_board_frame
-> event building (future recon)
-> event_frame
-> publisher -> consumers
```

## Identical in every mode

These semantics must not change between live and replay:

- target decode rules and fragment validation rules;
- event identity, coverage completion and timeout-flush semantics;
- the `raw_stream_chunk`, `decoded_board_frame` and `event_frame` [record contracts](../../../contracts/science/pipeline/README.md);
- the downstream publisher interface;
- the meaning of intermediate observability outputs when enabled.

Decode and event building may receive optional mode metadata but must not otherwise depend on whether input came from hardware or a recording.

## Source adapter

One source interface serves both modes:

```text
open(source_config)
read() -> raw_stream_chunk
close()
```

`source_config` selects the live hardware session or the replay file/dataset, the pacing policy and the clock policy. A source adapter only emits raw bytes plus source metadata; it never decodes detector frames.

## Mode-specific policies

Only these may differ by mode, and each choice is recorded explicitly in run or stream metadata.

| Policy | Live | Replay |
|---|---|---|
| Pacing | Paced by hardware arrival. | Original-time, scaled-time or maximum-throughput. Pacing lives in the source adapter, never in decode or event building. |
| Clock | Host receive timestamps from the current runtime clock. | Replay host time, preserved recorded host time, or both. Never overload one field with different meanings. |
| Backpressure | Bounded queues, explicit drop/degrade behavior and operator-visible pressure metrics; never stall raw persistence. | May pause and wait for slower sinks, giving deterministic re-runs. |
| Sinks (examples) | Online monitor, alerting, hot storage, rolling quality control. | Regression checker, offline storage, benchmark harness, debugging subscriber. |

## Reproducing failures

Replay must preserve enough metadata to reproduce live failures: source offsets, raw-fragment identity and recorded timing where available. Live capture therefore records them by default (see the persistence requirements in [feature requirements](../feature-requirements.md)).

Track in both modes: malformed raw fragments, decode failures, duplicate source fragments, timed-out events, partial event publication and sink publish failures.

## Observation points

Stage-local subscription points: raw-stream observer, decode observer, malformed-fragment observer, event-builder metrics observer and the final event-frame publisher. For hardware debugging, the decode stage exposes raw chunk rates, frame-boundary detection results and per-source decoded payload summaries; event-building counters are specified in [event building](event-builder.md#observability).

## Acceptance evidence

- Replaying a recording yields the same `decoded_board_frame` and `event_frame` content as the live run that captured it, apart from documented clock-policy fields.
- Each pacing mode reproduces the recorded order; original-time pacing stays within an agreed timing tolerance; maximum-throughput replay is deterministic across runs.
- Clock-policy fields are unambiguous in metadata for each policy.
- A failure captured live (malformed fragment, missing source) is reproduced from its recording with the same diagnostics and source offsets.

## Reference design (non-normative)

A practical first deployment is one process with mode-selected ingress (source adapter, decoder, event builder, publisher router), for example `muon_pipeline --mode live` and `muon_pipeline --mode replay --input run-42.raw`, before introducing separate services. The command name is illustrative.
