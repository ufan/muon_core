#include <cstdlib>
#include <iostream>

#include "muon/daq/core/device_state_machine.hh"

int main() {
  muon::daq::DeviceStateMachine state_machine;

  auto result = state_machine.Handle(muon::daq::Event::kConnectRequested);
  if (!result.accepted || result.next != muon::daq::LifecycleState::kConnecting) {
    std::cerr << "connect transition failed\n";
    return EXIT_FAILURE;
  }

  result = state_machine.Handle(muon::daq::Event::kConnectSucceeded);
  if (!result.accepted || result.next != muon::daq::LifecycleState::kIdle) {
    std::cerr << "connect_ok transition failed\n";
    return EXIT_FAILURE;
  }

  result = state_machine.Handle(muon::daq::Event::kCheckRequested);
  if (!result.accepted || result.next != muon::daq::LifecycleState::kChecking) {
    std::cerr << "check transition failed\n";
    return EXIT_FAILURE;
  }

  std::cout << "state_machine_smoke ok\n";
  return EXIT_SUCCESS;
}
