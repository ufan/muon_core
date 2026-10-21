# muon contracts

Single source of truth for contracts that cross project boundaries in the muon
platform (ADR-009 §7). Consumers use the revision pinned in `platform/west.yml`.
They never copy these files.

| Directory | Contract | Producer → consumers | Status |
|---|---|---|---|
| `wire/` | host ↔ FX3 gen1 USB command/status/stream protocol (ASN.1 + spec) | hardware ↔ daq | provisional; see "Open issue" |
| `pipeline/` | raw-capture stream, decoded board-frame records, events/hits/tracks | daq → preprocess → recon → imaging/analysis | empty |
| `persistence/` | raw capture files, run/segment metadata, dataset manifests | daq, replay, analysis | empty |
| `api/` | service APIs (control, status, metrics, stream subscription) | daq, instrument services → CLI/UI/upper layer | empty |
| `fsm/` | device/service state machines as transition tables | daq (and later HV, gas, ...) | empty |
| `db/` | database schemas, if they become shared | — | empty |

## Versioning

- Semver tags `vMAJOR.MINOR.PATCH`. The `0.x` series means provisional: breaking
  changes are allowed with a change proposal in `platform/changes/`.
- From `1.0`, breaking changes need an ADR and a major version bump.
- Every change records its compatibility (breaking or additive) in the
  change proposal's `contracts.md`.

## Open issue: wire protocol ownership

`daq/ref/fx3/gen1/formal_protocol_spec.md` (with `schema/protocol.{asn,fbs,proto}`)
and `wire/doc/formal_protocol_spec.md` have diverged. Only DAQ talks to the hardware
(hardware abstraction rule), so the proposed resolution is:

- `daq/ref/` owns the device ↔ host wire protocol (hardware source of truth);
- `contracts/` owns what crosses *repository* boundaries: raw-capture format,
  pipeline records, service APIs, state-machine tables.

To be decided in `platform/changes/2026-10-daq-iteration-1/`.
