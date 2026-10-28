# core: agent rules

`muon_core` is the scientific domain of the platform: DAQ, scientific contracts, conditions
interpretation, preprocess, reconstruction and the online/offline runners. Platform rules:
`../platform/AGENTS.md` (or the generated workspace-root `AGENTS.md`). Module rules are in
`daq/AGENTS.md` and `contracts/AGENTS.md`.

## Read first (every AI tool)

In a muon workspace, start by reading `../platform/AGENTS.md`. It holds the workspace rules, which some
tools do not load automatically from outside this repository. Then follow the session protocol:
- follow the `muon-session` skill and `../platform/work/README.md`: explicit assignments first;
  otherwise use `../platform/work/index.yml` for orientation, without automatically taking work;
- verify and commit scoped changes; update only the relevant assigned handoff. Discussion alone
  requires no repository edits. Parallel workers report results to their integrator.

## Layout

| Path | What | Status |
|---|---|---|
| `daq/` | device control, raw capture, persistence, fan-out | prototype |
| `contracts/science/` | raw capture, EDM, pipeline records, DAQ service API, DAQ device state machine | placeholders |
| `contracts/system/` | domain-service pattern, telemetry catalog, time base (moves to `muon_contracts` when a second domain needs it) | placeholders |
| `openspec/` | behaviour specs and changes (engineering process §4); config in `openspec/config.yaml` | set up, no specs yet |
| `docs/conditions.md` | conditions boundary: payloads outside core (legacy `legacy/config` today), interpretation here | direction |
| future `conditions/`, `preprocess/`, `recon/`, runners | shared by online and offline | planned |

## Rules

- Online and offline use the **same** library targets. Never duplicate an algorithm for offline use.
- Algorithms consume EDM objects and immutable conditions snapshots. They never read files, config
  branches or live telemetry directly.
- Nothing in core depends on other domain repositories. Data from sensor domains arrives only
  through `contracts/system` (telemetry, time, conditions).
- Keep Linux ARM64 compatible. Keep heavy dependencies (ROOT, Qt, VTK) out of core libraries.
- Raw data is immutable. Every scientific product records the core SHA and the conditions snapshot identity.

Verify: `muon verify core`. Without the tool:
`cmake --preset dev && cmake --build --preset dev && ctest --preset dev`.
