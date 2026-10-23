> Repository migration: this module now lives in core. Shared contracts are `core/contracts/`; platform, config, testdata and legacy remain workspace siblings of core. Historical workspace commands below are superseded by the [core guide](../README.md).

# muon contracts

Single source of truth for contracts that cross project boundaries in the muon
platform (ADR-009 §7). Consumers use the revision pinned in `platform/west.yml`.
They never copy these files.

| Directory | Contract | Producer → consumers | Status |
|---|---|---|---|
| `pipeline/` | raw-capture stream, decoded board-frame records, events/hits/tracks | daq → preprocess → recon → imaging/analysis | empty; candidates: `daq/ref/fx3/gen1/schema/protocol.{fbs,proto}` (data frames) |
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

## Scope: what is not here

Device ↔ host **wire protocols** are not cross-project contracts. Only DAQ talks to the hardware
(hardware abstraction rule), so they belong to the DAQ hardware references, one per target:
`daq/ref/<type>/<generation>/` (e.g. `daq/ref/fx3/gen1/formal_protocol_spec.md` + `schema/protocol.asn`).
This repository covers what crosses *repository* boundaries: raw-capture format, pipeline records,
service APIs and state-machine tables. (Decided 2026-10-22 in `platform/changes/2026-10-daq-iteration-1/`;
the earlier `wire/` copy was retired.)
