# contracts — agent rules

Platform-wide rules: `../platform/AGENTS.md` (or the generated workspace-root `AGENTS.md`). If `../platform` does not exist, this repository is checked out on its own: follow this file, and read the platform docs on GitHub (`ufan/muon_platform`). Set up agent files with `muon-ws agents sync` (see the platform `04_workflow/WORKSPACE_GUIDE.md`). West is never required inside this repo.

- This repository is the single source of truth for cross-project contracts. See `README.md` for what lives where. Device ↔ host wire protocols are not here: they belong to `daq/ref/<target>/`.
- Every change here starts from an approved change proposal in `platform/changes/`. Agents may draft contract changes but must not treat them as final without human approval.
- Prefer machine-readable definitions (protobuf/flatbuffers, JSON Schema, OpenAPI/AsyncAPI, YAML transition tables) over prose. Prose documents explain; schemas decide.
- Mark every change as breaking or additive. Breaking changes need a version bump according to the semver policy in `README.md`.
- Do not add implementation code. Codegen configuration and schema validation helpers are allowed.
- Consumers pin a revision via `platform/west.yml`. After a contract change merges, a manifest update is needed (skill `bump-manifest`).
