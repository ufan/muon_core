# contracts: agent rules

Contracts used inside core (`science/`) and system-level contracts staged here until a second
domain consumes them (`system/`, extracted to `muon_contracts` at that trigger; platform engineering process §5).
Inherits `../AGENTS.md`.

- Prefer machine-readable definitions (protobuf, JSON Schema, YAML transition tables) over prose.
  Prose explains; schemas decide.
- No implementation code. Codegen configuration and schema validators are allowed.
- Mark every change as breaking or additive in the commit message. While core is the only consumer,
  a contract change and the code that consumes it go into one commit.
- Wire protocols (device ↔ host) are not here: they live in `../daq/ref/<target>/`.
- `system/` changes affect future domains (HV, gas, env, pose, instrument). Keep them generic,
  and record the rationale in the system contract's README, or in `platform/governance/decisions.md` if it passes its log test.
