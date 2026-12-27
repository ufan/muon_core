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
| `Muon::Conditions` | `conditions/` | JSON Schema validator, `ChannelMap` (6/8-chip), `DetectorGeometry` (`LayerRole` `tracker`/`dut`, 3-zone apertures), `SqliteConditionsStore` (pedestal, threshold, `detector_alignment`, `layer_tuning_profile`, `station_extrinsics` Pose IOV) |
| `Muon::Pipeline` | `pipeline/` | `IStage`, `StageRegistry`, `oneTBB` `PipelineCompiler`, `NodeMetrics`, `NodeTap` |
| `Muon::Preprocess` | `preprocess/` | `Fx3PacketFramer`, `Adas1128Decoder`, `PedestalSubtractor`, `CommonModeFilter`, `GasGainNormalizer`, `ZeroSuppressor`, channel mappers |
| `Muon::Recon` | `recon/` | Clustering, centroids, `TriggerEventBuilder` (`M:1`), 3-zone spacepoints, 3D coupled tracking + Two-Tier scoring, Reference-Telescope + 4-DOF DUT alignment, `SiteFrameTransformer`, `MultiSourceSynchronizer` |
| `Muon::Calibration` | `calibration/` | Guo LM 3x3 pedestal fitting, thresholds, multi-pass `AlignmentCalibrator`, 5-stage `LayerParameterTuner` (`T1..T5`), closed-loop `AutoRecalibrator`, driven via `muon-pipe` (`calibrate`, `align`, `tune`, `recalibrate`, `conditions`) |
| `Muon::Monitoring` | `monitoring/` | 4-scope `MetricsRegistry` (`Boost.Histogram`), `DqmAnalyzer`, `TelemetryHarvester`, `SqliteDqmSink` |
| `Muon::Qc` | `qc/` | Modular `QcEngine`, `QcComponentRegistry`, 9 built-in `IQcComponent`s (including `DutCalibrationQc`, sliding-window `PullRingBuffer`, `90x72` tilt-aware `AngularExposureQc`), 6 TOML profiles in `configs/qc/`, 5-state `UsabilityStatus` |
| `Muon::Io` | `io/` | `.dat`, `.mcap` (Zstd), `.edm` (Zstd+CRC32), aux CSV, JSONL, metrics CSV |
| `muon-pipe` | `cli/` | CLI: `run`, `calibrate`, `align`, `tune`, `qc` (`--auto-recalibrate`), `recalibrate`, `export`, `list-stages`, `inspect`, `convert` |
| Plugins | `plugins/` | Dynamic `.so` plugins: `demo_voxel`, `clustering`, `track_fit_2d`, `mva_recon` (`gbdt_phys`/`mlp_phys`/`svd_qda`) |

Topology recipes live in `configs/topologies/T1..T10_*.toml` (including `T8_advanced_mva_muon.toml`, `T9_dut_calibration_bench.toml`, and `T10_4layer_muon.toml`) and QC profiles in `configs/qc/*.toml` (installed under `<prefix>/share/muon_core/{topologies,qc,contracts}`). External consumers import via `find_package(MuonCore REQUIRED)` and link `Muon::Core`.
