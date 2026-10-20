# Implementation priorities

Status: initial dependency order; this is not a completed-work checklist. The [roadmap](roadmap.md) defines phase outcomes.

1. Review existing code/tests and the wire protocol; specify state transitions and command/status expectations. Add failing state-machine tests before implementation. Covers FR-001 and FR-002.
2. Establish the mockable transport boundary and deterministic failure injection. Implement serialized command dispatch, deadlines, and recovery; validate against hardware. Covers FR-002 and FR-003.
3. Implement raw ingestion and append-only persistence with metadata, rotation, and flush policy. Verify byte/order fidelity and failure handling, then replay. Covers FR-004 and FR-005.
4. Implement bounded fan-out, lag/drop metrics, disconnect handling, and durable-consumer policy. Covers FR-006 and the relevant parts of FR-009.
5. Expose control/status/run APIs and live events. Include access-control, binding, and audit boundaries as part of service implementation. Covers FR-007, FR-009, and FR-010.
6. Add thin browser and centralized CLI adapters, then connect preprocess as a stream consumer. Covers FR-008 and FR-011.
7. Specify event association, muon-rate and track-quality definitions, and measurable monitoring performance targets. Implement and validate the fast online event builder as an isolated downstream consumer, and expose live metrics through the service and operator interfaces. Covers FR-012; it depends on raw streaming and fan-out, and its specification can begin earlier.
8. Run hardware soak and recovery validation, including online monitoring load, document results, and write operational guides.

## Rules for choosing the next task

- Support `fx3/gen1` first, using `ref/fx3/gen1/` as the authoritative hardware contract. Identify hardware type/version/variant in tests and specifications; add other targets when required.
- Resolve correctness, data loss, and recovery defects before adding dependent features.
- Keep each change test driven and small enough to validate independently.
- Use `jw-muon-150test` when evidence depends on real DAQ hardware; identify any validation still pending.
- Do not prioritize legacy GUI porting, downstream analysis/reconstruction, or premature process splitting.
- Link new tasks/specifications to the requirement IDs in [feature-requirements.md](feature-requirements.md).

## Recommended first implementation

Build the first DAQ rewrite in this order:

1. define the host-side state machine in code and tests
2. implement transport adapter with mock transport for tests
3. implement serialized command dispatcher and status timeout handling
4. implement raw append-only persistence
5. implement bounded fan-out bus
6. expose basic HTTP and WebSocket service API
7. add a thin browser UI adapter
8. connect preprocess as the first pipeline consumer

Do not start by porting the old GUI.
