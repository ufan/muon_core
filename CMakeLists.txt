cmake_minimum_required(VERSION 3.20)
project(muon_daq LANGUAGES CXX)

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
    ${CMAKE_CURRENT_SOURCE_DIR}/include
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
