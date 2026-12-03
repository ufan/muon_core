cmake_minimum_required(VERSION 3.20)
project(muon_daq LANGUAGES CXX)
include(CTest)
include(GNUInstallDirs)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(muon_daq_core
  src/core/device_state_machine.cc
  src/core/command_dispatcher.cc
  src/stream/raw_frame_bus.cc
)

target_include_directories(muon_daq_core
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)

add_executable(muon_daqd
  apps/muon_daqd_main.cc
)

target_link_libraries(muon_daqd
  PRIVATE
    muon_daq_core
)

set(MUON_DAQ_FSM_CONTRACT_YAML
  "${CMAKE_CURRENT_SOURCE_DIR}/../contracts/science/fsm/daq_device.yaml"
)
set(MUON_DAQ_FX3_PROFILE_YAML
  "${CMAKE_CURRENT_SOURCE_DIR}/ref/fx3/gen1/profile.yaml"
)
set(MUON_DAQ_FSM_CONTRACT_GENERATOR
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/generate_fsm_contract_header.py"
)
set(MUON_DAQ_FSM_CONTRACT_HEADER
  "${CMAKE_CURRENT_BINARY_DIR}/generated/daq_device_fsm_contract.hh"
)

find_package(Python3 COMPONENTS Interpreter REQUIRED)

add_custom_command(
  OUTPUT "${MUON_DAQ_FSM_CONTRACT_HEADER}"
  COMMAND "${Python3_EXECUTABLE}"
          "${MUON_DAQ_FSM_CONTRACT_GENERATOR}"
          "${MUON_DAQ_FSM_CONTRACT_YAML}"
          "${MUON_DAQ_FX3_PROFILE_YAML}"
          "${MUON_DAQ_FSM_CONTRACT_HEADER}"
  DEPENDS "${MUON_DAQ_FSM_CONTRACT_YAML}"
          "${MUON_DAQ_FX3_PROFILE_YAML}"
          "${MUON_DAQ_FSM_CONTRACT_GENERATOR}"
  COMMENT "Generating DAQ device FSM contract header from daq_device.yaml and fx3/gen1/profile.yaml"
  VERBATIM
)

add_executable(muon_daq_state_machine_smoke
  tests/state_machine_smoke.cc
  "${MUON_DAQ_FSM_CONTRACT_HEADER}"
)

target_include_directories(muon_daq_state_machine_smoke
  PRIVATE
    "${CMAKE_CURRENT_BINARY_DIR}/generated"
)

target_link_libraries(muon_daq_state_machine_smoke
  PRIVATE
    muon_daq_core
)

add_library(Muon::DaqCore ALIAS muon_daq_core)
set_target_properties(muon_daq_core PROPERTIES EXPORT_NAME DaqCore)
target_compile_features(muon_daq_core PUBLIC cxx_std_17)
if(BUILD_TESTING)
  add_test(NAME daq.state_machine_smoke COMMAND muon_daq_state_machine_smoke)
  set_tests_properties(daq.state_machine_smoke PROPERTIES LABELS "WS-003;daq:FR-001;daq:FR-002")
endif()
install(TARGETS muon_daq_core EXPORT MuonCoreTargets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
# Only the implemented prototype interfaces are exported.
install(FILES include/muon/daq/core/device_state_machine.hh
  include/muon/daq/core/command_dispatcher.hh DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/muon/daq/core)
install(FILES include/muon/daq/hardware/board_adapter.hh
  include/muon/daq/hardware/fx3_protocol.hh DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/muon/daq/hardware)
install(FILES include/muon/daq/stream/raw_frame_bus.hh DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/muon/daq/stream)
install(FILES include/muon/daq/types/common.hh DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/muon/daq/types)
