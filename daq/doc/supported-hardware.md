# Supported hardware

This register identifies DAQ hardware targets and their authoritative references. A listed target does not by itself establish that support in the rewrite is implemented or validated.

| Hardware type | Version | Variant | Authoritative reference | Support status |
| --- | --- | --- | --- | --- |
| FX3 | gen1 | No separate variant specified | [Formal protocol specification](../ref/fx3/gen1/formal_protocol_spec.md); [hardware reference directory](../ref/fx3/gen1/) | Current hardware and first implementation target. Tested with the prototype DAQ software; rewrite validation is not established by this register. |

## Validation references

The [FX3 event builder profile](specs/event-builder-fx3.md) records software feature requirements for the initial `fx3/gen1` target; the hardware specification linked above remains authoritative.

The current hardware is attached to the test machine accessed with `ssh jw-muon-150test`. The prototype repository's `daemon-dev` branch is the dedicated reference for this hardware; `deploy` is the field-deployed reference. See the [prototype reference guide](guides/prototype-reference.md).

## Maintaining the register

- Add a separate row for each supported hardware type/version/variant with distinct behavior or compatibility requirements.
- Link the exact authoritative specification under `ref/` and its hardware reference directory. Hardware references take precedence over prototype code and historical design documents.
- Record implementation and validation status accurately. Link validation results, the software revision, and the hardware identity when support is verified; do not infer compatibility from a shared hardware type.
- Keep future or unverified targets explicitly identified as such. Add abstractions only for concrete requirements or testing needs.
