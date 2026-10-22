# Roadmap

Status: proposed phases, without dates or completion claims. Assess existing code and tests before scheduling work. Task ordering is maintained in [implementation-priorities.md](implementation-priorities.md).

| Phase | Outcome | Exit criteria |
| --- | --- | --- |
| 1. Device control foundation | Explicit state machine, mockable transport, serialized dispatcher, deadlines, and recovery | Deterministic control/failure tests pass; real device command/status behavior is validated. |
| 2. Durable acquisition | Raw ingestion, append-only persistence, run metadata, rotation, and replay | Tests verify byte/order preservation, replay, and persistence failures; hardware capture is validated. |
| 3. Isolated distribution | Bounded fan-out with consumer policies and health metrics | Slow/disconnecting consumer tests pass; acquisition and persistence remain isolated. |
| 4. Service control | HTTP control and live status/metrics/events with access and audit boundaries | API and permission tests pass; hardware run lifecycle works through the service. |
| 5. Operator and pipeline integration | Thin browser adapter, instrument CLI group, and preprocess consumer | Clients use the shared API; pipeline integration and failure-isolation tests pass. |
| 5a. Muography monitoring | Fast online event builder and live muon-rate/track-quality inspection | Event and metric correctness tests pass; replay and hardware runs meet specified throughput/latency targets and demonstrate monitoring overload isolation. |
| 6. Operational hardening | Soak validation and documented deployment/debug procedures | Hardware soak results and observed failure/recovery behavior are recorded; operational guides are reproducible. |

Add detailed contracts to [specs/](specs/README.md) and repeatable procedures to [guides/](guides/README.md) as each phase develops.
