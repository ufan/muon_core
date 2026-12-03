# FX3 Gen1 Hardware Reference (`core/daq/ref/fx3/gen1/`)

This directory holds the hardware-facing wire protocol reference for the Cypress FX3 Gen1 DAQ target (`DCM` + `ADM`/`FEC` boards).

## Provenance & Authority Order

| File | Role | Status |
|---|---|---|
| [`通信协议说明-251107-1539.docx`](通信协议说明-251107-1539.docx) | **Upstream root of truth** from the electronics group (revisions 2025-11-07 and 2025-11-11, latest upstream version). Never edit. | Authoritative (upstream) |
| [`formal_protocol_spec.md`](formal_protocol_spec.md) | Formal implementation-oriented wire specification derived from the `.docx` and annotated with hardware-verified observations (`legacy/usb_app2` + golden captures) and open firmware questions (`D1`, `D2`, `D4`, `D9`–`D12`, `D14`). | Authoritative (derived) |
| [`profile.yaml`](profile.yaml) | Machine-readable `fx3/gen1` hardware capability flags, USB endpoint/alignment constraints, `0xFA..0xFE` status validation rules, post-`Stop` register retention rules, and `IBoardWorkflow` step recipes (`ADR-007`, `ADR-008`). | Authoritative (profile) |
| [`schema/protocol.asn`](schema/protocol.asn) | The sole formal wire-protocol schema for `fx3/gen1` (ASN.1). Models **wire frames only** (Host → DCM commands, DCM → Host status frames, and USB/ADM/Chip acquisition frames). Host-side event-building EDM lives in `core/contracts/science/pipeline/`. | Authoritative (schema) |
| [`pic/device_state_model.puml`](pic/device_state_model.puml), [`pic/device_state_model.zh-CN.puml`](pic/device_state_model.zh-CN.puml) (+ `.svg`) | Inferred hardware behavioral sketches deduced from the `.docx` workflow. The upstream `.docx` defines **no formal state machine** (only a 7-step command flow). **Not an implementation guide** for the host DAQ state machine (see `core/contracts/science/fsm/`). | Historical / informational |

## Notes

- Earlier draft schemas `schema/protocol.proto` and `schema/protocol.fbs` (which modeled a host-side aggregated `Event` rather than the FX3 wire protocol) were removed in the 2026-12-02 ground-truth cleanup so `schema/protocol.asn` is the single formal wire schema here.
- Working reference hardware demo: `legacy/usb_app2` (read-only; `daemon-dev` and `deploy-*` match lab vs. field firmware threshold conventions — see `formal_protocol_spec.md` §4.4).
