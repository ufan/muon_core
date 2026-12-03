# Domain-Service Pattern Contracts (`core/contracts/system/domain_service/`)

Shared HTTP/JSON + WebSocket/SSE domain-service envelope staged in `core` for
DAQ and future instrument domains (`hv`, `gas`, `env`, `pose`, `lv`, and the
instrument coordinator; platform `ADR-003`, `ADR-015`, `ADR-016`, `daq:FR-007`).

## Rationale

- **Uniform edge control plane without gRPC/Abseil bloat (`ADR-016`):** Every
  autonomous domain daemon exposes lightweight HTTP/JSON request/response
  endpoints alongside WebSocket/SSE watch streams using the same command,
  health, alarm, and capability envelope so `muonctl`, the instrument
  coordinator, and browser UIs share one client convention.
- **Explicit command acceptance & composite health:** Every `CommandResponse`
  returns deterministic `accepted` (`true`/`false`), `previous_state`, `state`,
  and composite `health` (`ok`, `degraded`, `fault`), matching state-machine
  contract tables (`daq_device.yaml`).

## Schemas

- [`domain_service.schema.json`](domain_service.schema.json): reusable `$defs`
  for `Health`, `ServiceIdentity`, `CapabilityFlag`, `AlarmRecord`,
  `CommandRequest`, `CommandResponse`, and `WatchEventEnvelope`.
