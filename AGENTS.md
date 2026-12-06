# core: agent rules

`MuonCore` (`core/`) is the standalone hardware-free scientific domain SDK and offline `muon-pipe` runner (ADR-019). Platform rules: `../platform/AGENTS.md`.

## Map

| Path | Role |
|---|---|
| `edm/` | SoA `FlatTable<T>`, `BatchSchema`/`SlotId`, `FrameLease`, `FrameDepot` |
| `conditions/` | Schema validator, `ChannelMap`, `DetectorGeometry`, `SqliteConditionsStore` |
| `pipeline/` | `oneTBB` `PipelineCompiler` (`T1..T5` TOML), `IStage`/`StageRegistry`, `NodeMetrics`, `NodeTap` |
| `preprocess/`, `recon/` | Modular decoding, calibration-prep, clustering, event builder, tracking, fusion stages |
| `calibration/`, `monitoring/` | Pedestal/threshold tools, DQM metrics/SQLite telemetry (no HTTP server) |
| `io/`, `cli/`, `plugins/demo_voxel/` | `.dat`/`.mcap`/`.edm`/CSV/JSONL I/O, `muon-pipe`, external plugin demo |
| `configs/topologies/` | Declarative TOML DAGs `T1..T5` |

## Rules

- Keep `core/` strictly hardware- and network-free (`ADR-019`): zero `daq/`, `Backbone`, `Protobuf`, `ZeroMQ`, `libusb`, or `libhv` deps. Link only `Muon::WireFx3` from `contracts/`.
- Third-party deps stay behind pImpl / `PRIVATE` CMake links so `WS-004` exports stay clean.
- Algorithms consume immutable `BatchFrame` inputs and write only their declared `SlotId`.
- Raw captures and golden data are immutable. Keep Linux ARM64 (`OK3568-C`) supported.

Verify: `muon verify core` (or `cmake --preset dev && cmake --build --preset dev && ctest --preset dev`).
