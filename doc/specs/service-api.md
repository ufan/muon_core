# Service API proposal

Status: initial proposal migrated from the original README; implementation and protocol conformance have not been verified.

Related requirements: FR-007, FR-008, FR-009, and FR-010 in [feature requirements](../feature-requirements.md). See [architecture decisions](../architecture-decisions.md).

## Service-oriented API

The DAQ core should be controlled through a service API, not a GUI-only interface.

Recommended API classes:

- command API
- state/status API
- run/session API
- metrics API
- stream subscription API

Recommended web technologies:

- HTTP/JSON for request/response control
- WebSocket for live state, metrics, and debug event streaming
- optionally SSE for lightweight status-only subscriptions

### Example control endpoints

- `POST /api/v1/device/connect`
- `POST /api/v1/device/check`
- `POST /api/v1/device/configure`
- `POST /api/v1/device/start`
- `POST /api/v1/device/stop`
- `GET /api/v1/device/state`
- `GET /api/v1/runs/current`

### Example live subscriptions

- `/ws/status`
- `/ws/metrics`
- `/ws/debug/raw`
- `/ws/debug/decoded`
- `/ws/events`

The UI should be just one consumer of these interfaces.
