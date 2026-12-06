# MuonCore (`core/`)

Standalone, hardware-free scientific domain SDK and offline CLI (`muon-pipe`) for Muon Platform v3 (platform ADR-015, ADR-019).

## Build & Test

Requires CMake >= 3.20, Ninja, C++17, `oneTBB`, `Zstd`, `SQLite3`, `Catch2 v3`, and staged `MuonContracts` (`WireFx3`).

```sh
cmake --preset dev
cmake --build --preset dev -j
ctest --preset dev --output-on-failure
```

## Components (`Muon::Core`)

| Target | Path | Responsibility |
|---|---|---|
| `Muon::Edm` | `edm/` | `FlatTable<T>`, `BatchSchema`/`SlotId`, `FrameLease`, `ReadoutDepot`/`EventDepot` |
| `Muon::Conditions` | `conditions/` | JSON Schema validator, `ChannelMap`, `DetectorGeometry`, `SqliteConditionsStore` |
| `Muon::Pipeline` | `pipeline/` | `IStage`, `StageRegistry`, `oneTBB` `PipelineCompiler`, `NodeMetrics`, `NodeTap` |
| `Muon::Preprocess` | `preprocess/` | `Fx3PacketFramer`, `Adas1128Decoder`, `PedestalSubtractor`, `CommonModeFilter`, `GasGainNormalizer`, `ZeroSuppressor`, channel mappers |
| `Muon::Recon` | `recon/` | Clustering, centroids, `TriggerEventBuilder` (`M:1`), spacepoints, linear tracking, `SiteFrameTransformer`, `MultiSourceSynchronizer` |
| `Muon::Calibration` | `calibration/` | Guo LM 3x3 pedestal fitting, thresholds, `PedestalCalibrator` |
| `Muon::Monitoring` | `monitoring/` | 4-scope `MetricsRegistry`, `DqmAnalyzer`, `TelemetryHarvester`, `SqliteDqmSink` |
| `Muon::Io` | `io/` | `.dat`, `.mcap` (Zstd), `.edm` (Zstd+CRC32), aux CSV, JSONL, metrics CSV |
| `muon-pipe` | `cli/` | CLI: `run`, `calibrate`, `list-stages`, `inspect`, `convert` |
| Plugin demo | `plugins/demo_voxel/` | External dynamic plugin `libmuon_demo_voxel_plugin.so` (`DemoVoxelFusionStage`) |

Topology recipes live in `configs/topologies/T1..T5_*.toml`. External consumers import via `find_package(MuonCore REQUIRED)` and link `Muon::Core`.
