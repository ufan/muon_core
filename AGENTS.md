# core: agent rules

`MuonCore` (`core/`) is the standalone hardware-free scientific domain SDK and offline `muon-pipe` runner (ADR-019). Platform rules: `../platform/AGENTS.md`.

## Map

| Path | Role |
|---|---|
| `edm/` | SoA `FlatTable<T>`, `BatchSchema`/`SlotId`, `FrameLease`, `FrameDepot` |
| `conditions/` | Schema validator, `ChannelMap`, `DetectorGeometry`, `SqliteConditionsStore` |
| `pipeline/` | `oneTBB` `PipelineCompiler` (`T1..T10` TOML), `IStage`/`StageRegistry`, `NodeMetrics`, `NodeTap` |
| `preprocess/`, `recon/` | Decoding, calibration-prep, clustering, event builder, 3D/DUT tracking, fusion |
| `calibration/`, `monitoring/`, `qc/` | Pedestal/threshold/align/tune/pose CLI, `Boost.Histogram` DQM, 9-component `Muon::Qc` |
| `io/`, `cli/`, `plugins/` | `.dat`/`.mcap`/`.edm`/CSV/JSONL I/O, `muon-pipe`, plugins (`demo_voxel`, `clustering`, `track_fit_2d`, `mva_recon`) |
| `configs/{topologies,qc}/` | Declarative TOML DAGs (`T1..T10`) & QC profiles |

## Rules

- Keep `core/` strictly hardware- and network-free (`ADR-019`): zero `daq/`, `Backbone`, `Protobuf`, `ZeroMQ`, `libusb`, or `libhv` deps. Link only `Muon::WireFx3` from `contracts/`.
- Third-party deps stay behind pImpl / `PRIVATE` CMake links so `WS-004` exports stay clean.
- Algorithms consume immutable `BatchFrame` inputs and write only their declared `SlotId`.
- Raw captures and golden data are immutable. Keep Linux ARM64 (`OK3568-C`) supported.

## Science Algorithm & Statistical Guardrails (`muon-science-algorithm-tuning`)

- Activate `muon-science-algorithm-tuning` and consult `docs/science_pipeline_algorithms.md` before changing calibration, preprocess, recon, alignment, or QC algorithms.
- **Boundary**: Keep `Preprocess` fast/local (`dense_only` CM; `trigger_id` sync truth; explicit `fC/ADC` & Townsend refs). Put joint `(Track, SpacePoint, Cluster)` rejection in combinatorial `Recon` (Tier-1 `analytic_baseline` default; Tier-2 MVA plugin); keep alignment an IOV calibration gated by shadow canary.
- **Verification**: Cross-check EcoMug/PDG flux, HV-off & 2L-vs-3L negative controls, golden datasets, 3-zone apertures, sideband-subtracted Tag-and-Probe efficiency, and studentized pulls $\mathcal{N}(0,1)$ / $\chi^2(\nu)$ $p$-values. Sync `docs/science_pipeline_algorithms.md`.

Verify: `muon verify core` (or `cmake --preset dev && cmake --build --preset dev && ctest --preset dev`).
