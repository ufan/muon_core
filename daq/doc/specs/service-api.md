# Service API Specification

Status: provisional contract baseline (`DAQ iteration 1`, Task 6).
Authoritative machine-readable schemas:
- [`../../../contracts/science/api/daq_service_api.yaml`](../../../contracts/science/api/daq_service_api.yaml)
- [`../../../contracts/science/api/daq_status.schema.json`](../../../contracts/science/api/daq_status.schema.json)
- [`../../../contracts/system/domain_service/domain_service.schema.json`](../../../contracts/system/domain_service/domain_service.schema.json)

Related requirements: `FR-007`, `FR-008`, `FR-009`, and `FR-010` in [feature requirements](../feature-requirements.md). See [architecture decisions](../architecture-decisions.md) (`ADR-004`, `ADR-008`, `ADR-009`) and platform `ADR-016`.

## Transport & Envelope

- **HTTP/JSON** for request/response commands and status/manifest queries (`CommandRequest` / `CommandResponse` envelope from `domain_service.schema.json`).
- **WebSocket** (`/ws/v1/daq/...`) and **SSE** (`/api/v1/daq/events/status`) for live status, 1 Hz telemetry snapshots (`muon::mon`), and latched/active alarms (`WatchEventEnvelope`).
- Heavy raw acquisition bytes do **not** flow over JSON/WebSocket in production: local `muon_preprocess` attaches to the bounded POSIX SHM/RAM ring tap (`daq:ADR-009`), while backup uploaders read sealed `.rawseg` segments (`run_manifest.schema.json`).

## Control Endpoints (`role: control`, audited)

Mapped 1-to-1 to the 7 user commands of [`daq_device.yaml`](../../../contracts/science/fsm/daq_device.yaml) (`schema_version: 2`):

- `POST /api/v1/daq/commands/connect` (`connect_req`: `disconnected → initializing`)
- `POST /api/v1/daq/commands/disconnect` (`disconnect_req`: quiescent/fault → `disconnected`)
- `POST /api/v1/daq/commands/configure` (`config_req`: `standby`/`ready → configuring`, full configuration)
- `POST /api/v1/daq/commands/start` (`start_req`: `ready → starting`, fresh or volatile re-arm)
- `POST /api/v1/daq/commands/stop` (`stop_req`: `starting`/`running → stopping → ready`)
- `POST /api/v1/daq/commands/abort` (`abort_req`: `configuring`/`starting`/`running → fault::recovering`)
- `POST /api/v1/daq/commands/reset` (`reset_req`: `ready → standby`, `fault::latched → fault::recovering`)

## Query & Watch Endpoints (`role: observe`)

- `GET /api/v1/daq/status` (`daq_status.schema.json`)
- `GET /api/v1/daq/runs/current` (`run_manifest.schema.json`)
- `GET /api/v1/daq/metrics` (`1 Hz` `kDaq` accumulator snapshot)
- `WS /ws/v1/daq/status` and `GET /api/v1/daq/events/status` (SSE)
- `WS /ws/v1/daq/metrics`
