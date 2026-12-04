# core contracts

Machine-readable contracts of the scientific domain, at the same revision as the code that uses
them (platform ADR-015). Consumers outside core use a pinned core revision or installed core
packages. They never copy these files.

## `science/`: scientific domain contracts

| Directory | Contract | Producer → consumers | Status |
|---|---|---|---|
| `science/pipeline/` | raw-capture stream ([`raw_stream_chunk.schema.json`](science/pipeline/raw_stream_chunk.schema.json)), decoded board-frame records, events/hits/tracks (`MuonEDM`) | daq → preprocess → recon → offline/imaging | provisional `raw_stream_chunk` schema (DAQ iteration 1); `MuonEDM` schemas planned for preprocess iteration ([README](science/pipeline/README.md)) |
| `science/persistence/` | multi-channel Foxglove MCAP segment profile ([`mcap_segment_profile.yaml`](science/persistence/mcap_segment_profile.yaml), `mcap.v1`), realtime parse diagnostics ([`parse_diagnostics.schema.json`](science/persistence/parse_diagnostics.schema.json)) and run/segment manifest ([`run_manifest.schema.json`](science/persistence/run_manifest.schema.json)) | daq, replay, offline | provisional (DAQ iteration 1, task 5, `DAQ-2` approved; checked in `daq.raw_segment_roundtrip` and `daq.contracts_schema_check`) |
| `science/api/` | DAQ service API ([`openapi.yaml`](science/api/openapi.yaml), [`asyncapi.yaml`](science/api/asyncapi.yaml), [`daq_status.schema.json`](science/api/daq_status.schema.json)) | DAQ service → CLI/UI/instrument | provisional (DAQ iteration 1, task 6; OpenAPI 3.1.0 + AsyncAPI 3.0.0 + RFC 9457 + CloudEvents 1.0 + OpenMetrics 1.0; checked in `daq.contracts_schema_check`) |
| `science/fsm/` | DAQ device state machine as a transition table ([`daq_device.yaml`](science/fsm/daq_device.yaml), `schema_version: 2`) | daq | provisional (DAQ iteration 1, task 4; checked against `DeviceStateMachine` in `daq.state_machine_smoke`) |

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
