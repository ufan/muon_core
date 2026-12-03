# Core specification index

- DAQ: [daq/SPEC.md](daq/SPEC.md); requirement IDs `daq:FR-*` remain valid.
- Behaviour specs: [openspec/specs/](openspec/specs/), changes in `openspec/changes/` (platform engineering
  process §4). None yet: the first baseline changes come at DAQ iteration 1 step 3.
- Contracts: [contracts/README.md](contracts/README.md) (`science/`, `system/`).
- Core scientific architecture & ADRs (`core:ADR-001..003` — `MuonEDM`, `Taskflow` algorithms, `muon::mon` telemetry): [docs/architecture.md](docs/architecture.md).
- Conditions direction: [docs/conditions.md](docs/conditions.md). This is not implemented behaviour.
- Repository structure requirements: platform `iterations/archive/2026-10-workspace-reorg/specs.md` (`WS-*`).

CTest labels link tests to requirement IDs:
- `WS-003` covers the root and standalone DAQ builds with a non-empty test set.
- `WS-004` covers an installed, relocated `MuonCore` package that is consumable and that rejects unimplemented components.

The state-machine smoke test covers only part of `daq:FR-001`. It is not hardware acceptance.
