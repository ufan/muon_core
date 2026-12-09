# MuonCore Specification Index (`core/`)

`MuonCore` is the standalone, hardware-free scientific processing domain of Muon Platform v3 (`platform/docs/adr/ADR-019_unified_v3_backbone_gateway_core_and_ok3568_bsp.md`).

- **Boundary invariant (`ADR-019`)**: Zero dependencies on `daq/`, `backbone/`, `Protobuf`, `ZeroMQ`, `libusb`, or `libhv`. Links only `Muon::WireFx3` from `contracts/`.
- **Modular CMake targets**:
  - `Muon::Edm` (`edm/`): SoA `FlatTable<T>`, startup-resolved `BatchSchema` (`SlotId`), bounded `ReadoutDepot`/`EventDepot` vending 8-byte atomic intrusive `FrameLease`.
  - `Muon::Conditions` (`conditions/`): Draft 2020-12 validator, `ChannelMap` (mixed 6/8-chip ADM `IsPhysicalChannel`), `DetectorGeometry` (mixed variants `0.4×384`, `0.8×512`, `1.0×384`, `1.6×256`, TPC + 3-zone spatial apertures `readout`/`fiducial`/`calib_core`), `LayerTuningProfile`, `CampaignConfig`, SQLite `SqliteConditionsStore`.
  - `Muon::Pipeline` (`pipeline/`): `IStage`/`StageRegistry` (+ dynamic `.so` plugins via `--plugin`), `oneTBB` `flow::graph` compiler (`T1..T8` TOML), `--until`/`--from`/`--keep`, lock-free `NodeMetrics`, zero-cost-when-dormant `NodeTap` (`broadcast_node -> lightweight -> LatestSlotMailbox`).
  - `Muon::Preprocess` (`preprocess/`): `Fx3PacketFramer`, `Adas1128Decoder` (delegating to `Muon::WireFx3`), `PedestalSubtractor`, `CommonModeFilter`, `GasGainNormalizer` (per-layer reference mesh HV), `ZeroSuppressor` (per-layer `LayerTuningProfile`), `DirectChannelMapper`, `MuxStripResolver`, `HitCombiner`, `HitCalibrator`, `PreprocessRunner`.
  - `Muon::Recon` (`recon/`): `StripClusterFinder`, `ClusterCentroidFitter` (pitch-normalized variance), `TriggerEventBuilder` (`kOrderedWindow` M:1), `PlanarSpacePointBuilder`, `LinearTrackFitter`, `RansacWeightedTrackFitter` (Two-Tier `ITrackQualityScorer`: Tier-1 `analytic_baseline` default + Tier-2 `libmuon_mva_recon_plugin.so` `gbdt_phys`/`mlp_phys`/`svd_qda`), `SiteFrameTransformer`, `CosmicTrackAligner` (Z-extremum pinning + `calib_core_box_mm`), `MultiSourceSynchronizer` (`kStreamJoin` `key_matching`).
  - `Muon::Calibration` (`calibration/`): Guo LM 3x3 `PedestalFitter`, `BaselineExtractor`, `ThresholdBuilder`, `PedestalCalibrator`, `AlignmentCalibrator` (`muon_calib align`), and 5-stage offline/testbench parameter tuner (`muon_calib tune` `T1..T5`).
  - `Muon::Monitoring` (`monitoring/`): 4-scope `MetricsRegistry` (pImpl-isolated `Boost.Histogram`, `ADR-021`), `DqmAnalyzer`, `TelemetryHarvester`, `SqliteDqmSink`, `DqmMonitorStage` (`libhv` purged).
  - `Muon::Qc` (`qc/`): Modular scientific Data Quality Control engine (`QcEngine`, `QcComponentRegistry`, 8 built-in `IQcComponent`s backed by `Boost.Histogram`, declarative TOML profiles in `configs/qc/`, and 5-state `UsabilityStatus`).
  - `Muon::Io` (`io/`): `RawDatFileSource`, `McapChunkSource`/`McapFileSource`/`McapFileSink`, `EdmFileSource`/`EdmBinarySink` (Zstd + CRC32), `AuxCsvSource`, `JsonlSummarySink`, `CsvMetricsSink`.
  - `muon-pipe` (`cli/`): unified CLI (`run`, `calibrate`, `align`, `tune`, `qc`, `export`, `list-stages`, `inspect`, `convert`).
- **Algorithm Reference**: `docs/science_pipeline_algorithms.md` (rationale, equations, covariance & pull verification, Tag-and-Probe efficiency, source map, and literature citations).
- **Verification**:
  - `PIPE-001..PIPE-005` (`tests/pipeline_integration_test.cc`): `T1`/`T2`/`M:1` EOF flush & `--until/--keep/--from`, `T3`/`T5` parallel branches & out-of-order `key_matching`, multi-worker deterministic parity, 30 Hz slow tap 0-leak stress, dynamic `libmuon_demo_voxel_plugin.so`.
  - `WS-004` (`tests/package_consumer.cmake`): relocated install consumer verification.
