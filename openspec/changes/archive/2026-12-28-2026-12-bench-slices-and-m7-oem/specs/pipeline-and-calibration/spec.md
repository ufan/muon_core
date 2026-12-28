## ADDED Requirements

### Requirement: Relocatable `share/muon_core` resource discovery and `muon-pipe sweep` parameter grid benchmark
`muon-pipe` SHALL resolve default `topologies`, `conditions`, and `qc` directories relative to its installed `$ORIGIN/../share/muon_core` prefix without workspace source paths, and SHALL provide `muon-pipe sweep` evaluating Cartesian `--set <stage.param=v1,v2>` grids over `.dat`/`.mcap`/`.edm` inputs with structured track/residual/latency scorecards (`ADR-001`, `ADR-019`, `ADR-021`).

#### Scenario: Parameter sweep ranks candidate stage settings on real cosmic capture
- **WHEN** an analyst runs `muon-pipe sweep --input f2_cosmic_t0.dat --set hit_extract.min_charge_adc=10,40 --json` from a relocated install prefix
- **THEN** `muon-pipe` resolves installed topologies/conditions automatically and outputs per-point track counts, $\chi^2/\text{ndf}$, residual RMSE, and execution timing
