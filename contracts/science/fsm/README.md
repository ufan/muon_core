# State machine tables

Device and service state machines as data: states, events, guards, actions
and transitions in YAML. Implementations and exhaustive transition tests are
generated or checked against these tables.

## Entries

- [`daq_device.yaml`](daq_device.yaml): host-side DAQ device state machine for `fx3/gen1`
  (`daq:FR-001`, `daq:FR-002`; incorporates settled decisions DAQ-7, DAQ-8, DAQ-9 and
  provisional decisions DAQ-13 … DAQ-16). Derived from `daq/doc/specs/state_machine.md`
  and `daq/ref/fx3/gen1/`. Checked at build/test time against `muon::daq::DeviceStateMachine`
  via `daq/tests/generate_fsm_contract_header.py` and `daq.state_machine_smoke`.
