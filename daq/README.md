> Repository migration: this module now lives in core. Shared contracts are `core/contracts/`; platform, config, testdata and legacy remain workspace siblings of core. Historical workspace commands below are superseded by the [core guide](../README.md).

# DAQ

An embedded-capable C/C++ acquisition service for device control, durable raw capture, replay, and live stream distribution within the detector instrument. Browser and CLI clients use a shared control/status API.

The documents below describe the proposed rewrite. They do not imply that all described features are implemented or validated.

## Documentation

Hardware design files in [ref/](ref/) are the single source of truth for hardware-facing software design. The first target is [fx3/gen1](ref/fx3/gen1/). Hardware types may have distinct versions and variants; use the reference files for the specific target.

The current DAQ hardware is specified by [ref/fx3/gen1/formal_protocol_spec.md](ref/fx3/gen1/formal_protocol_spec.md).

- [Architecture decisions](doc/architecture-decisions.md): design rationale, system diagram, process model, module ownership, and subsystem boundaries.
- [Architecture review](doc/architecture-review.md): implementation gaps, researched alternatives, and pending design choices.
- [Supported hardware](doc/supported-hardware.md): hardware types, versions, variants, authoritative references, and support status.
- [Feature requirements](doc/feature-requirements.md): requirement IDs, acceptance evidence, streaming behavior, diagnostics, security, and scope exclusions.
- [Roadmap](doc/roadmap.md): proposed phases and exit criteria.
- [Implementation priorities](doc/implementation-priorities.md): dependency order and initial implementation sequence.
- [Guides](doc/guides/README.md): development, hardware debugging, and operational procedures.
- [Specifications](doc/specs/README.md): detailed device control and service API proposals.

Development is test driven. Real DAQ hardware is available through `ssh jw-muon-150test`. See [AGENTS.md](AGENTS.md) for development workflow and agent instructions.
