# Service API Specification

Status: provisional contract baseline (`DAQ iteration 1`, Task 6, upgraded per `daq:ADR-010`).
Authoritative machine-readable schemas:
- [`../../../contracts/science/api/openapi.yaml`](../../../contracts/science/api/openapi.yaml) (OpenAPI 3.1.0)
- [`../../../contracts/science/api/asyncapi.yaml`](../../../contracts/science/api/asyncapi.yaml) (AsyncAPI 3.0.0)
- [`../../../contracts/science/api/daq_status.schema.json`](../../../contracts/science/api/daq_status.schema.json) (JSON Schema Draft 2020-12)
- [`../../../contracts/system/domain_service/domain_service.schema.json`](../../../contracts/system/domain_service/domain_service.schema.json) (RFC 9457 `ProblemDetails` + CNCF CloudEvents 1.0 `CloudEvent`)

Related requirements: `FR-007`, `FR-008`, `FR-009`, and `FR-010` in [feature requirements](../feature-requirements.md). See [architecture decisions](../architecture-decisions.md) (`ADR-004`, `ADR-008`, `ADR-009`, `ADR-010`) and platform `ADR-016`.

## Transport, Standards & Server Baseline

- **Server (`P1`):** `libhv v1.3.4` (`IControlServer` → `LibhvControlServer`, `-DWITH_OPENSSL=OFF -DWITH_HTTP_CLIENT=OFF -DWITH_MQTT=OFF -DWITH_REDIS=OFF`), multi-loop `epoll`, native HTTP/WS/SSE. Fallbacks: `P2` `Boost.Beast + Boost.Asio`, `P3` `uWebSockets` / `CivetWeb v1.16`.
- **HTTP/JSON + RFC 9457:** Request/response commands (`CommandRequest` / `CommandResponse`) and queries. Every 4xx/5xx error returns `Content-Type: application/problem+json` conforming to IETF RFC 9457 (`ProblemDetails`).
- **WebSocket & SSE + CloudEvents 1.0:** `/ws/v1/daq/status`, `/ws/v1/daq/metrics`, and `/api/v1/daq/events/status` emit CNCF CloudEvents 1.0 JSON envelopes (`specversion: "1.0"`).
- **OpenMetrics 1.0:** `GET /metrics` serves `application/openmetrics-text; version=1.0.0; charset=utf-8` terminated by `# EOF`.
- **Data Plane Separation:** Heavy raw acquisition bytes do **not** flow over JSON/WebSocket: local and lab `muon_preprocess` processes subscribe to the formalized `ZeroMQ` `ZMQ_PUB`/`ZMQ_SUB` (`ipc://` / `tcp://`) live tap (`IRawStreamTap`, `daq:ADR-010`), while backup uploaders and offline replay read multi-channel Foxglove MCAP segments (`mcap.v1`, `run_manifest.schema.json`).

## Control Endpoints (`role: control`, audited)

Mapped 1-to-1 to the 7 user commands of [`daq_device.yaml`](../../../contracts/science/fsm/daq_device.yaml) (`schema_version: 2`):

- `POST /api/v1/daq/commands/connect` (`connect_req`: `disconnected → initializing`)
- `POST /api/v1/daq/commands/disconnect` (`disconnect_req`: quiescent/fault → `disconnected`)
- `POST /api/v1/daq/commands/configure` (`config_req`: `standby`/`ready → configuring`, full configuration)
- `POST /api/v1/daq/commands/start` (`start_req`: `ready → starting`, fresh or volatile re-arm)
- `POST /api/v1/daq/commands/stop` (`stop_req`: `starting`/`running → stopping → ready`)
- `POST /api/v1/daq/commands/abort` (`abort_req`: `configuring`/`starting`/`running → fault::recovering`)
- `POST /api/v1/daq/commands/reset` (`reset_req`: `ready → standby`, `fault::latched → fault::recovering`)

## Query, Metrics & Watch Endpoints (`role: observe`)

- `GET /api/v1/daq/status` (`daq_status.schema.json`)
- `GET /api/v1/daq/runs/current` (`run_manifest.schema.json`)
- `GET /api/v1/daq/metrics` (`1 Hz` `kDaq` accumulator JSON snapshot)
- `GET /metrics` (OpenMetrics 1.0 text exposition)
- `WS /ws/v1/daq/status` and `GET /api/v1/daq/events/status` (SSE, CloudEvents 1.0)
- `WS /ws/v1/daq/metrics` (WebSocket, CloudEvents 1.0)
