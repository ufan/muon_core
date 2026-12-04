# Service API contracts (`core/contracts/science/api/`)

Open-standard control/status (OpenAPI 3.1.0 + RFC 9457 + OpenMetrics 1.0) and
live status/metrics/alarms watch streams (AsyncAPI 3.0.0 + WebSocket/SSE +
CloudEvents 1.0) for `muon_daqd`, built on top of
[`../../system/domain_service/domain_service.schema.json`](../../system/domain_service/domain_service.schema.json)
and aligned with [`../fsm/daq_device.yaml`](../fsm/daq_device.yaml) (`schema_version: 2`, `daq:ADR-010`).

## Entries

- [`openapi.yaml`](openapi.yaml): OpenAPI 3.1.0 specification covering the 7
  FSM control endpoints (`/api/v1/daq/commands/*`), `GET /api/v1/daq/status`,
  `GET /api/v1/daq/runs/current`, `GET /api/v1/daq/metrics`, `GET /metrics`
  (OpenMetrics 1.0), `GET /api/v1/daq/events/status` (SSE), `observe`/`control`
  role boundaries, and IETF RFC 9457 `application/problem+json` error responses.
- [`asyncapi.yaml`](asyncapi.yaml): AsyncAPI 3.0.0 specification for WebSocket
  (`/ws/v1/daq/status`, `/ws/v1/daq/metrics`) and SSE (`/api/v1/daq/events/status`)
  channels using CNCF CloudEvents 1.0 envelopes.
- [`daq_status.schema.json`](daq_status.schema.json): JSON Schema (Draft 2020-12)
  for the 9-state `DaqStatus` payload (`state`, `fault_substate`,
  `rearm_volatile_only`, `workflow_progress`, `link_state`, `storage_state`,
  `continuity`, `consumer_degraded`, `health`, `capabilities`, `alarms`).
