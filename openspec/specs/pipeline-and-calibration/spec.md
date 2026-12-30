# pipeline-and-calibration Specification

## Purpose
Defines the `oneTBB` configurable dataflow pipeline (`Muon::Pipeline`), shared `Muon::Component` plugin registry, physics preprocessing/reconstruction stages, calibration solvers with `[calibration]` certificates, and modular `Muon::Qc` (`ADR-001`, `ADR-019`, `ADR-021`, `ADR-023`, `ADR-029`).

## Requirements

### Requirement: Deterministic oneTBB pipeline execution and dormant NodeTap
`Muon::Pipeline` SHALL compile declarative TOML graphs (`T1..T12`) onto `oneTBB` `flow::graph` with `Muon::Component` ABI-checked stages/plugins, preserve `--until`/`--from`/`--keep` cuts, flush `M:1` windows cleanly at EOF, and keep `NodeTap` zero-cost when unsubscribed (`PIPE-001..009`, `ADR-001`, `ADR-023`).

#### Scenario: Multi-worker deterministic parity
- **WHEN** identical golden input is processed with 1 worker vs. multiple workers
- **THEN** reconstructed hit, cluster, and track outputs match within specified numeric tolerances

### Requirement: Qualified calibration solvers emitting certificates
`BaselineExtractor`, `ThresholdBuilder`, `AlignmentCalibrator`, and `ChamberResponseTuner` SHALL qualify input datasets before fitting and emit structured `[calibration]` certificates persisted in `cond_validity_windows.calibration_json` without hardcoding legacy `legacy/config/` loaders at runtime (`ADR-028`, `ADR-029`, `COND-015`).

#### Scenario: Pedestal extraction and alignment certificate emission
- **WHEN** `muon-pipe` runs `calibrate` or `align` on valid input fixtures
- **THEN** outputs include fit quality metrics, provenance digests, and valid threshold/alignment documents

#### Scenario: Acyclic 3-stage closure and CSV hot-mask threshold building
- **WHEN** `ChamberResponseTuner` runs with alignment polish enabled or `muon-pipe build-thresholds --hot-mask <csv>` consumes a `qc --emit-hot-mask` CSV
- **THEN** `Align(*)` is committed before `Response(*)` (whose certificate references `Align(*)` SHA-256 without cycles), `base_survey_only` strips active alignment, and `hot_strip_overlay_count` is recorded in `[calibration.method.solver_params]`

### Requirement: Modular Boost.Histogram QC with 5-state usability
`Muon::Qc` SHALL isolate `Boost.Histogram` behind pImpl boundaries, execute declarative TOML QC profiles through `QcComponentRegistry`, and classify detector/run health with the 5-state `UsabilityStatus` enum (`ADR-021`).

#### Scenario: Profile-driven QC evaluation
- **WHEN** `QcEngine` evaluates reconstructed tracks under a profile such as `field_target`
- **THEN** registered `IQcComponent` checks produce structured metrics and a deterministic `UsabilityStatus`

### Requirement: Relocatable `share/muon_core` resource discovery and `muon-pipe sweep` parameter grid benchmark
`muon-pipe` SHALL resolve default `topologies`, `conditions`, and `qc` directories relative to its installed `$ORIGIN/../share/muon_core` prefix without workspace source paths, and SHALL provide `muon-pipe sweep` evaluating Cartesian `--set <stage.param=v1,v2>` grids over `.dat`/`.mcap`/`.edm` inputs with structured track/residual/latency scorecards (`ADR-001`, `ADR-019`, `ADR-021`).

#### Scenario: Parameter sweep ranks candidate stage settings on real cosmic capture
- **WHEN** an analyst runs `muon-pipe sweep --input f2_cosmic_t0.dat --set hit_extract.min_charge_adc=10,40 --json` from a relocated install prefix
- **THEN** `muon-pipe` resolves installed topologies/conditions automatically and outputs per-point track counts, $\chi^2/\text{ndf}$, residual RMSE, and execution timing
