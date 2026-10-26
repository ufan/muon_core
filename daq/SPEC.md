# DAQ specification index

Entry point for the DAQ specification (platform engineering process §2). This file only indexes; the content lives in the linked documents.

| Layer | Document |
|---|---|
| Requirements (IDs `FR-001`…; platform-qualified as `daq:FR-NNN`) | [doc/feature-requirements.md](doc/feature-requirements.md) |
| Hardware source of truth (fx3/gen1) | [ref/fx3/gen1/formal_protocol_spec.md](ref/fx3/gen1/formal_protocol_spec.md), [ref/fx3/gen1/schema/](ref/fx3/gen1/schema/) |
| Architecture and decisions | [doc/architecture-decisions.md](doc/architecture-decisions.md), [doc/architecture-review.md](doc/architecture-review.md) |
| Detailed specs | [doc/specs/](doc/specs/README.md): state machine, device control, service API, event builder |
| Supported hardware | [doc/supported-hardware.md](doc/supported-hardware.md) |
| Contracts | `../contracts/` in core, at the same revision (platform repository model) |
| Current iteration | `platform/iterations/2026-10-daq-iteration-1/` |
| Legacy references | `../../legacy/usb_app2` and `../../legacy/muon400_process/src/fx3` (read-only); declared in `platform/repos/legacy.repos`; inventory in `platform/docs/legacy_inventory.md` |

Tests should name the `FR-NNN` IDs they cover.
