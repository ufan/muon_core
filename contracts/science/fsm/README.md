# State machine tables

Device and service state machines as data: states, substates, events, guards,
actions, orthogonal status dimensions, and transitions in YAML. Implementations
and exhaustive transition tests are generated or checked against these tables.

## Entries

- [`daq_device.yaml`](daq_device.yaml) (`schema_version: 2`): board-independent
  9-state host DAQ lifecycle contract (`disconnected`, `initializing`, `standby`,
  `configuring`, `ready`, `starting`, `running`, `stopping`, `fault` with
  `recovering`/`latched` substates; `daq:FR-001`, `daq:FR-002`; settled decisions
  `DAQ-7` … `DAQ-9` and `DAQ-13` … `DAQ-16`). Target-specific wire framing,
  opcodes, register retention, and `IBoardWorkflow` step chains live in
  `daq/ref/<target>/profile.yaml` (first target: `daq/ref/fx3/gen1/profile.yaml`).
  Explained in `daq/doc/specs/state_machine.md` and verified at build/test time
  against `muon::daq::DeviceStateMachine` via
  `daq/tests/generate_fsm_contract_header.py` and `daq.state_machine_smoke`.
