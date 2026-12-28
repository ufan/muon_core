# Proposal

## Why

Relocatable bench slices (`daq-pipe`) and `M7` OEM distributions require `MuonCore` (`muon-pipe`) to resolve installed `share/muon_core/{topologies,conditions,qc}` relative to its own binary/library prefix without workspace source paths, and pipeline algorithm tuning needs a scriptable multi-parameter grid sweep command (`muon-pipe sweep`). This change serves `../platform/iterations/2026-12-instrument-control-iteration-1/proposal.md` (`M7` & Bench Slices).

## What Changes

- Add relocatable install-prefix resource lookup (`$ORIGIN/../share/muon_core/{topologies,conditions,qc,contracts}`) in `MuonCore` / `muon-pipe` so installed binaries operate with zero workspace source tree references.
- Add `muon-pipe sweep` subcommand evaluating declarative stage parameter overrides (`--set <stage.key=v1,v2>` repeatable) over `.dat`/`.mcap`/`.edm` captures and emitting a ranked JSON/CSV/table scorecard (track count/rate, mean $\chi^2/\text{ndf}$, residual RMSE, cluster charge, elapsed ms).

## Capabilities

### Modified Capabilities

- `pipeline-and-calibration`: Relocatable `$ORIGIN/../share/muon_core` asset discovery and `muon-pipe sweep` multi-parameter pipeline tuning benchmark (`ADR-001`, `ADR-019`, `ADR-021`).

## Impact

- Updates `core/cli/src/muon_pipe_main.cc` and `core/tests/mcap_standalone_and_provenance_test.cc` with zero new external dependencies.

## Approval

Status: approved
By: owner (human, authority: owner; approved `m7_bench_slices_and_oem_dryrun_plan.md`)
Date: 2026-12-28
