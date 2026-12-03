# Service API contracts (`core/contracts/science/api/`)

Control/status (HTTP/JSON) and live status/metrics/alarms watch streams
(WebSocket and SSE) for `muon_daqd`, built on top of
[`../../system/domain_service/domain_service.schema.json`](../../system/domain_service/domain_service.schema.json)
and aligned with [`../fsm/daq_device.yaml`](../fsm/daq_device.yaml) (`schema_version: 2`).

## Entries

- [`daq_service_api.yaml`](daq_service_api.yaml): HTTP/JSON command & query
  endpoints (`/api/v1/daq/...`), `observe`/`control` role boundaries, and
  WebSocket/SSE watch endpoints (`/ws/v1/daq/...`), mapping 1-to-1 to the 7 user
  commands of `daq_device.yaml`.
- [`daq_status.schema.json`](daq_status.schema.json): JSON Schema for the
  9-state `DaqStatus` payload (`state`, `fault_substate`, `rearm_volatile_only`,
  `workflow_progress`, `link_state`, `storage_state`, `continuity`,
  `consumer_degraded`, `health`, `capabilities`, `alarms`).
