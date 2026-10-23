# contracts — agent rules

Platform-wide rules: `../../platform/AGENTS.md` (or the generated workspace-root `AGENTS.md`). Workspace features (agent files, skills) come from a west workspace (`platform/docs/workflow/WORKSPACE_GUIDE.md`); nothing in this repository needs west.

- This module is the single source of truth for cross-project contracts. See `README.md` for what lives where. Device ↔ host wire protocols are not here: they belong to `../daq/ref/<target>/`.
- Every change here starts from an approved change proposal in `platform/changes/`. Agents may draft contract changes but must not treat them as final without human approval.
- Prefer machine-readable definitions (protobuf/flatbuffers, JSON Schema, OpenAPI/AsyncAPI, YAML transition tables) over prose. Prose documents explain; schemas decide.
- Mark every change as breaking or additive. Breaking changes need a version bump according to the semver policy in `README.md`.
- Do not add implementation code. Codegen configuration and schema validation helpers are allowed.
- Consumers within core share the same revision. External consumers pin the core revision; update the platform core pin when integrating a core change (skill `muon-bump-manifest`).
