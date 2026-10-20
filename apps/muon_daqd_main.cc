#include <iostream>

#include "muon/daq/core/device_state_machine.hh"

int main() {
  muon::daq::DeviceStateMachine state_machine;
  const auto& snapshot = state_machine.snapshot();

  std::cout << "muon_daqd scaffold\n";
  std::cout << "initial_state=" << muon::daq::DeviceStateMachine::ToString(snapshot.lifecycle) << '\n';
  return 0;
}
