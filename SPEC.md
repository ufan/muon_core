# DAQ specification index

Entry point for the DAQ specification (ADR-010 §2). This file only indexes; the content lives in the linked documents.

| Layer | Document |
|---|---|
| Requirements (IDs `FR-001`…; platform-qualified as `daq:FR-NNN`) | [doc/feature-requirements.md](doc/feature-requirements.md) |
| Hardware source of truth (fx3/gen1) | [ref/fx3/gen1/formal_protocol_spec.md](ref/fx3/gen1/formal_protocol_spec.md), [ref/fx3/gen1/schema/](ref/fx3/gen1/schema/) |
| Architecture and decisions | [doc/architecture-decisions.md](doc/architecture-decisions.md), [doc/architecture-review.md](doc/architecture-review.md) |
| Detailed specs | [doc/specs/](doc/specs/README.md): state machine, device control, service API, event builder |
| Supported hardware | [doc/supported-hardware.md](doc/supported-hardware.md) |
| Cross-project contracts | `contracts/` project at the revision pinned in `platform/west.yml` |
| Current change | `platform/changes/2026-10-daq-iteration-1/` |
| Legacy references | `usb-app2-legacy` (`../legacy/usb_app2`) and `muon400-process-legacy` (`../legacy/muon400_process/src/fx3`); declared in [west.yml](west.yml) and `platform/west.yml`; inventory in `platform/docs/legacy_inventory.md` |

Tests should name the `FR-NNN` IDs they cover.
