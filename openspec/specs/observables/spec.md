# observables Specification

## Purpose
Establishes `Muon::Observables` (`core/observables/`) as `MuonCore`'s open-set, qualitative pre-inversion physical and detector observables layer (`system_architecture.md` §5, `ADR-019`, `ADR-023` §5, `ADR-026`).

## Requirements

### Requirement: Qualitative pre-inversion boundary and open-set `IObservableCalculator` extensibility
`Muon::Observables` SHALL provide an open-set registry (`ObservableRegistry` on `Muon::Component`) where calculators bind arbitrary `BatchSchema` columns (`FlatTable<T>`) and optional `Conditions` / `ExposureEpochSummary` context to emit named, self-describing observable products without locking `MuonCore` to fixed input/output structs, excluding prior-dependent tomographic inversion (`ADR-002`, `ADR-019`, `ADR-023` §5).

#### Scenario: Custom observable calculator consumes a non-track EDM column without changing core interfaces
- **WHEN** a caller or plugin registers a custom `IObservableCalculator` reading an arbitrary `BatchFrame` column (such as cluster features or 3D segments) and runs an `ObservableSession`
- **THEN** `Muon::Observables` resolves its `BatchSchema` slots at `Bind()` time and emits the new named observable product alongside built-in observables without modifying core interfaces

### Requirement: Built-in multi-epoch directional flux, transmission ratio, and detector distribution observables
`Muon::Observables` SHALL ship built-in calculators for multi-epoch acceptance-weighted directional exposure, differential angular flux, relative transmission ratio $R \pm \sigma_R$ (over empirical reference maps or analytical $\cos^n\theta$ baselines), and standard track/detector distributions (zenith, residuals, cluster charge, and 2D DUT spatial efficiency) (`ADR-021`, `ADR-026`).

#### Scenario: Multi-epoch mid-run channel mask and HV efficiency drop cancels in exposure-normalized transmission ratio
- **WHEN** two runs with identical true cosmic angular flux experience different mid-run strip-mask and mesh-HV efficiency epochs recorded in `ExposureEpochSummary[]`
- **THEN** `Muon::Observables` computes exposure-normalized relative transmission $R(k_x, k_y) = 1.000 \pm 10^{-3}$ across active directional bins
