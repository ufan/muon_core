# Core agent guide

Read the platform-wide rules at `../platform/AGENTS.md` when using a workspace; this file and module rules apply in a standalone clone. ADR-012 defines repository ownership. Core contains shared online/offline implementation and canonical `contracts/`; external config contains detector parameter payloads. Do not vendor config, test data or legacy code.

Keep modules behind explicit CMake targets and APIs. Algorithms consume EDM and immutable conditions; hardware access stays behind domain services. Preserve raw data, scientific provenance, Linux ARM64 compatibility and existing DAQ requirement IDs. There are no implemented conditions, preprocess or recon modules yet.

Use `cmake --preset dev && cmake --build --preset dev && ctest --preset dev` or `west verify core` in a workspace. Tests must be nonempty. Verify hardware separately when behavior changes. Never edit or build inside legacy references or golden data roots.

Ordinary cross-module changes may land atomically in one core commit. Shared contract changes and promotions into the specification baseline require an approved platform change proposal. Use a matching topic branch in platform only when platform integration/docs also change. Do not create remotes, push or delete branches without user confirmation.
