# Core specification index

- Implemented DAQ prototype: [daq/SPEC.md](daq/SPEC.md). Existing `daq:FR-*` IDs remain valid.
- Shared contracts: [contracts/README.md](contracts/README.md).
- Conditions direction: [docs/conditions.md](docs/conditions.md), not implemented behavior.
- Structural migration requirements: platform `changes/2026-10-hybrid-core-migration/specs.md` (MIG-001 through MIG-008).

MIG-002 requires root and standalone DAQ builds and nonempty CTest. MIG-003 requires a relocated installed Daq package consumer and rejection of unavailable components. CTest labels link these checks to requirements. The existing state-machine smoke covers only a subset of DAQ behavior and is not full FR-001 or hardware acceptance.
