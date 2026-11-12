# core contracts

Machine-readable contracts of the scientific domain, at the same revision as the code that uses
them (platform ADR-015). Consumers outside core use a pinned core revision or installed core
packages. They never copy these files.

## `science/`: scientific domain contracts

| Directory | Contract | Producer → consumers | Status |
|---|---|---|---|
| `science/pipeline/` | raw-capture stream, decoded board-frame records, events/hits/tracks (EDM) | daq → preprocess → recon → offline/imaging | proposed field lists for raw stream chunks, decoded board frames and event frames ([README](science/pipeline/README.md)); schemas planned; candidates: `daq/ref/fx3/gen1/schema/protocol.{fbs,proto}` (data frames) |
| `science/persistence/` | raw capture files, run/segment metadata (provenance, time-sync fields), dataset manifests | daq, replay, offline | planned (DAQ iteration 1) |
| `science/api/` | DAQ service API (control, status, metrics, stream subscription) | DAQ service → CLI/UI/instrument | planned (DAQ iteration 1) |
| `science/fsm/` | DAQ device state machine as a transition table ([`daq_device.yaml`](science/fsm/daq_device.yaml)) | daq | provisional (DAQ iteration 1; checked against `DeviceStateMachine` in `daq.state_machine_smoke`) |

## `system/`: system contracts (staged)

The domain-service pattern (lifecycle, health, alarms, capabilities), the telemetry signal catalog,
the time base (timestamp and clock-correlation records) and the conditions interchange format.
These are written here first, because DAQ is the first domain service. They move to
`muon_contracts` (with history) once a second domain or the first instrument consumes them
(platform engineering process §5, hardening triggers). See `system/README.md`.

## Versioning

Contracts version with core while core is their only consumer. A `system/` contract gets semver
tags when it is extracted. Every change is marked breaking or additive in its commit message.

## Not here

Device ↔ host wire protocols belong to the DAQ hardware references, one per target:
`daq/ref/<type>/<generation>/` (decided 2026-10-22, DAQ iteration 1).
