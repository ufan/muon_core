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

add_executable(muon_daq_state_machine_smoke
  tests/state_machine_smoke.cc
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
  set_tests_properties(daq.state_machine_smoke PROPERTIES LABELS "MIG-002;daq:FR-001")
endif()
install(TARGETS muon_daq_core EXPORT MuonCoreTargets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
# Only the implemented prototype interfaces are exported.
install(FILES include/muon/daq/core/device_state_machine.hh
  include/muon/daq/core/command_dispatcher.hh DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/muon/daq/core)
install(FILES include/muon/daq/stream/raw_frame_bus.hh DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/muon/daq/stream)
install(FILES include/muon/daq/types/common.hh DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/muon/daq/types)
