# daq: agent rules

DAQ module of core: device control, durable raw capture, replay and live fan-out for the FX3/gen1
detector electronics. Inherits `../AGENTS.md`.

**Read before non-trivial work:** [doc/guides/agent-guidance.md](doc/guides/agent-guidance.md)
(workflow, hardware truth, boundaries, recovery, durability, interfaces, implementation order).
Spec: [SPEC.md](SPEC.md); requirements `daq:FR-*` in `doc/feature-requirements.md`.

Hard rules:
- `ref/<target>/` is the single source of truth for hardware-facing behaviour. Current target:
  `ref/fx3/gen1/formal_protocol_spec.md`. The device ↔ host wire protocol lives there, not in `../contracts/`.
- One command writer; an explicit service-owned state machine; persist raw data before fan-out;
  never overwrite unexported raw data; bounded consumer queues.
- Test first. Hardware validation runs on `ssh jw-muon-150test`. Always report which hardware
  tests ran and which did not.
- Prototype references (read-only): `../../legacy/usb_app2` (`daemon-dev` = lab hardware,
  `deploy` = field) and `../../legacy/muon400_process/src/fx3`. They are behaviour references
  only: never copy their architecture or scope.
- Golden data: pin `<id>@<version>` in `tests/golden.yml`. Missing data is an explicit skip,
  not a pass.

Verify: from `core/`, `muon verify core`. Without the tool:
`cmake -S . -B build && cmake --build build && ctest --test-dir build --output-on-failure --no-tests=error`
(run from this directory).
