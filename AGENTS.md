# core: agent rules

`muon_core` is the scientific domain of the platform: DAQ, scientific contracts, conditions
interpretation, preprocess, reconstruction and the online/offline runners. Platform rules:
`../platform/AGENTS.md` (or the generated workspace-root `AGENTS.md`). Module rules are in
`daq/AGENTS.md` and `contracts/AGENTS.md`.

## Read first (every AI tool)

In a muon workspace, start by reading `../platform/AGENTS.md`. It holds the workspace rules, which some
tools do not load automatically from outside this repository. Then follow the session protocol:
- **start:** read `## Next` in the current iteration's `../platform/changes/<iteration>/tasks.md` (the
  iteration is named in `../platform/AGENTS.md`), then run `muon status`;
- **end:** run `muon verify core`, update `## Next`, commit, and report what was and was not verified.

## Layout

| Path | What | Status |
|---|---|---|
| `daq/` | device control, raw capture, persistence, fan-out | prototype |
| `contracts/science/` | raw capture, EDM, pipeline records, DAQ service API, DAQ device state machine | placeholders |
| `contracts/system/` | domain-service pattern, telemetry catalog, time base (moves to `muon_contracts` when a second domain needs it) | placeholders |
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
