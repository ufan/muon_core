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

### Requirement: Modular Boost.Histogram QC with 5-state usability
`Muon::Qc` SHALL isolate `Boost.Histogram` behind pImpl boundaries, execute declarative TOML QC profiles through `QcComponentRegistry`, and classify detector/run health with the 5-state `UsabilityStatus` enum (`ADR-021`).

#### Scenario: Profile-driven QC evaluation
- **WHEN** `QcEngine` evaluates reconstructed tracks under a profile such as `field_target`
- **THEN** registered `IQcComponent` checks produce structured metrics and a deterministic `UsabilityStatus`
