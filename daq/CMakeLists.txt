cmake_minimum_required(VERSION 3.20)
project(muon_daq LANGUAGES CXX)
include(CTest)
include(GNUInstallDirs)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(zstd REQUIRED)
find_package(nlohmann_json REQUIRED)
find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBZMQ REQUIRED IMPORTED_TARGET libzmq)
pkg_check_modules(LIBUSB REQUIRED IMPORTED_TARGET libusb-1.0)

add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../third_party/libhv"
                 "${CMAKE_CURRENT_BINARY_DIR}/third_party/libhv"
                 EXCLUDE_FROM_ALL)

add_library(muon_daq_core
  src/buffer/monotonic_event_signal.cc
  src/buffer/slab_store.cc
  src/core/device_state_machine.cc
  src/core/command_dispatcher.cc
  src/hardware/fx3_stream_demuxer.cc
  src/hardware/fx3_threshold_loader.cc
  src/hardware/fx3_wire_codec.cc
  src/persistence/raw_segment.cc
  src/stream/raw_frame_bus.cc
)

target_compile_definitions(muon_daq_core
  PRIVATE
    MCAP_COMPRESSION_NO_LZ4
)

target_include_directories(muon_daq_core
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
  PRIVATE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../third_party/mcap/include>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../third_party/comms/include>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../third_party/hfsm2/include>
)

target_link_libraries(muon_daq_core
  PRIVATE
    zstd::libzstd_shared
    nlohmann_json::nlohmann_json
)

add_library(muon_daq_ipc STATIC
  src/stream/zmq_stream_tap.cc
  src/stream/raw_stream_source.cc
)
target_link_libraries(muon_daq_ipc
  PUBLIC
    muon_daq_core
  PRIVATE
    PkgConfig::LIBZMQ
    nlohmann_json::nlohmann_json
    Threads::Threads
)

add_library(muon_daq_http STATIC
  src/service/libhv_control_server.cc
)
target_link_libraries(muon_daq_http
  PUBLIC
    muon_daq_core
  PRIVATE
    muon_hv_static
    nlohmann_json::nlohmann_json
    Threads::Threads
)

add_library(muon_daq_hw STATIC
  src/hardware/fx3_board_adapter.cc
  src/hardware/mock_fx3_board_adapter.cc
)
target_link_libraries(muon_daq_hw
  PUBLIC
    muon_daq_core
  PRIVATE
    PkgConfig::LIBUSB
    Threads::Threads
)

add_library(muon_daq_runtime STATIC
  src/core/daq_daemon.cc
)
target_include_directories(muon_daq_runtime
  PRIVATE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../third_party/readerwriterqueue>
)
target_link_libraries(muon_daq_runtime
  PUBLIC
    muon_daq_core
    muon_daq_hw
    muon_daq_ipc
    muon_daq_http
  PRIVATE
    nlohmann_json::nlohmann_json
    Threads::Threads
)

add_executable(muon_daqd
  apps/muon_daqd_main.cc
)

target_link_libraries(muon_daqd
  PRIVATE
    muon_daq_runtime
)

add_executable(muon_replay
  apps/muon_replay_main.cc
)

target_link_libraries(muon_replay
  PRIVATE
    muon_daq_ipc
    nlohmann_json::nlohmann_json
    Threads::Threads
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

set(MUON_DAQ_GOLDEN_YAML
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/golden.yml"
)
set(MUON_DAQ_GOLDEN_GENERATOR
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/generate_golden_expectations_header.py"
)
set(MUON_DAQ_GOLDEN_HEADER
  "${CMAKE_CURRENT_BINARY_DIR}/generated/fx3_golden_expectations.hh"
)

add_custom_command(
  OUTPUT "${MUON_DAQ_GOLDEN_HEADER}"
  COMMAND "${Python3_EXECUTABLE}"
          "${MUON_DAQ_GOLDEN_GENERATOR}"
          "${MUON_DAQ_GOLDEN_YAML}"
          "${MUON_DAQ_GOLDEN_HEADER}"
  DEPENDS "${MUON_DAQ_GOLDEN_YAML}"
          "${MUON_DAQ_GOLDEN_GENERATOR}"
          "${MUON_DAQ_FSM_CONTRACT_GENERATOR}"
  COMMENT "Generating FX3 golden & T0 expectations header from golden.yml"
  VERBATIM
)

add_custom_target(muon_daq_golden_header DEPENDS "${MUON_DAQ_GOLDEN_HEADER}")

add_executable(muon_daq_fx3_stream_demux_t0
  tests/fx3_stream_demux_t0.cc
)
add_dependencies(muon_daq_fx3_stream_demux_t0 muon_daq_golden_header)
target_include_directories(muon_daq_fx3_stream_demux_t0
  PRIVATE
    "${CMAKE_CURRENT_BINARY_DIR}/generated"
)
target_compile_definitions(muon_daq_fx3_stream_demux_t0
  PRIVATE
    MUON_DAQ_TESTS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests"
)
target_link_libraries(muon_daq_fx3_stream_demux_t0
  PRIVATE
    muon_daq_core
)

add_executable(muon_daq_fx3_golden_replay
  tests/fx3_golden_replay.cc
)
add_dependencies(muon_daq_fx3_golden_replay muon_daq_golden_header)
target_include_directories(muon_daq_fx3_golden_replay
  PRIVATE
    "${CMAKE_CURRENT_BINARY_DIR}/generated"
)
target_compile_definitions(muon_daq_fx3_golden_replay
  PRIVATE
    MUON_DEFAULT_DATA_ROOT="${CMAKE_CURRENT_SOURCE_DIR}/../../testdata/golden"
)
target_link_libraries(muon_daq_fx3_golden_replay
  PRIVATE
    muon_daq_core
)

add_executable(muon_daq_raw_segment_roundtrip
  tests/raw_segment_roundtrip.cc
)
target_compile_definitions(muon_daq_raw_segment_roundtrip
  PRIVATE
    MUON_DAQ_TESTS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests"
)
target_link_libraries(muon_daq_raw_segment_roundtrip
  PRIVATE
    muon_daq_core
)

add_executable(muon_daq_slab_store_test
  tests/slab_store_test.cc
)
target_link_libraries(muon_daq_slab_store_test
  PRIVATE
    muon_daq_core
    Threads::Threads
)

add_executable(muon_daq_zmq_slab_tap_test
  tests/zmq_slab_tap_test.cc
)
target_link_libraries(muon_daq_zmq_slab_tap_test
  PRIVATE
    muon_daq_ipc
    Threads::Threads
)

add_executable(muon_daq_raw_stream_replay_test
  tests/raw_stream_replay_test.cc
)
target_compile_definitions(muon_daq_raw_stream_replay_test
  PRIVATE
    MUON_DAQ_TESTS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests"
)
target_link_libraries(muon_daq_raw_stream_replay_test
  PRIVATE
    muon_daq_ipc
    nlohmann_json::nlohmann_json
    Threads::Threads
)

add_executable(muon_daq_control_server_smoke
  tests/control_server_smoke.cc
)
target_link_libraries(muon_daq_control_server_smoke
  PRIVATE
    muon_daq_http
    nlohmann_json::nlohmann_json
    Threads::Threads
)

add_executable(muon_daq_fx3_threshold_loader_test
  tests/fx3_threshold_loader_test.cc
)
target_link_libraries(muon_daq_fx3_threshold_loader_test
  PRIVATE
    muon_daq_core
    nlohmann_json::nlohmann_json
)

add_executable(muon_daq_fx3_wire_codec_test
  tests/fx3_wire_codec_test.cc
)
target_compile_definitions(muon_daq_fx3_wire_codec_test
  PRIVATE
    MUON_DAQ_TESTS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests"
)
target_link_libraries(muon_daq_fx3_wire_codec_test
  PRIVATE
    muon_daq_core
)

add_executable(muon_daq_fx3_board_adapter_test
  tests/fx3_board_adapter_test.cc
)
target_compile_definitions(muon_daq_fx3_board_adapter_test
  PRIVATE
    MUON_DAQ_TESTS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests"
)
target_link_libraries(muon_daq_fx3_board_adapter_test
  PRIVATE
    muon_daq_hw
    Threads::Threads
)

add_executable(muon_daq_daemon_e2e_test
  tests/daq_daemon_e2e_test.cc
)
target_include_directories(muon_daq_daemon_e2e_test
  PRIVATE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../third_party/readerwriterqueue>
)
target_compile_definitions(muon_daq_daemon_e2e_test
  PRIVATE
    MUON_DAQ_TESTS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests"
)
target_link_libraries(muon_daq_daemon_e2e_test
  PRIVATE
    muon_daq_runtime
    nlohmann_json::nlohmann_json
    Threads::Threads
)

add_library(Muon::DaqCore ALIAS muon_daq_core)
set_target_properties(muon_daq_core PROPERTIES EXPORT_NAME DaqCore)
target_compile_features(muon_daq_core PUBLIC cxx_std_17)
if(BUILD_TESTING)
  add_test(NAME daq.state_machine_smoke COMMAND muon_daq_state_machine_smoke)
  set_tests_properties(daq.state_machine_smoke PROPERTIES LABELS "WS-003;daq:FR-001;daq:FR-002")

  add_test(NAME daq.fx3_stream_demux_t0 COMMAND muon_daq_fx3_stream_demux_t0)
  set_tests_properties(daq.fx3_stream_demux_t0 PROPERTIES LABELS "daq:FR-004;daq:FR-005;daq:FR-009")

  add_test(NAME daq.fx3_golden_replay COMMAND muon_daq_fx3_golden_replay)
  set_tests_properties(daq.fx3_golden_replay PROPERTIES
    LABELS "golden;daq:FR-004;daq:FR-005;daq:FR-009"
    SKIP_RETURN_CODE 77
  )

  add_test(NAME daq.raw_segment_roundtrip COMMAND muon_daq_raw_segment_roundtrip)
  set_tests_properties(daq.raw_segment_roundtrip PROPERTIES LABELS "daq:FR-004;daq:FR-005;daq:FR-011")

  add_test(NAME daq.slab_store_test COMMAND muon_daq_slab_store_test)
  set_tests_properties(daq.slab_store_test PROPERTIES LABELS "daq:FR-006;daq:FR-011")

  add_test(NAME daq.zmq_slab_tap_test COMMAND muon_daq_zmq_slab_tap_test)
  set_tests_properties(daq.zmq_slab_tap_test PROPERTIES LABELS "daq:FR-006;daq:FR-011")

  add_test(NAME daq.raw_stream_replay_test COMMAND muon_daq_raw_stream_replay_test)
  set_tests_properties(daq.raw_stream_replay_test PROPERTIES LABELS "daq:FR-005;daq:FR-011")

  add_test(NAME daq.control_server_smoke COMMAND muon_daq_control_server_smoke)
  set_tests_properties(daq.control_server_smoke PROPERTIES LABELS "daq:FR-007;daq:FR-009")

  add_test(NAME daq.fx3_threshold_loader_test COMMAND muon_daq_fx3_threshold_loader_test)
  set_tests_properties(daq.fx3_threshold_loader_test PROPERTIES LABELS "daq:FR-003;daq:FR-007")

  add_test(NAME daq.fx3_wire_codec_test COMMAND muon_daq_fx3_wire_codec_test)
  set_tests_properties(daq.fx3_wire_codec_test PROPERTIES LABELS "daq:FR-003;daq:FR-004;daq:FR-009")

  add_test(NAME daq.fx3_board_adapter_test COMMAND muon_daq_fx3_board_adapter_test)
  set_tests_properties(daq.fx3_board_adapter_test PROPERTIES LABELS "daq:FR-001;daq:FR-002;daq:FR-003")

  add_test(NAME daq.daemon_e2e_test COMMAND muon_daq_daemon_e2e_test)
  set_tests_properties(daq.daemon_e2e_test PROPERTIES LABELS "daq:FR-001;daq:FR-004;daq:FR-006;daq:FR-007;daq:FR-011")

  add_test(
    NAME daq.contracts_schema_check
    COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/check_contracts_schemas.py"
            "${CMAKE_CURRENT_SOURCE_DIR}/../contracts"
  )
  set_tests_properties(daq.contracts_schema_check PROPERTIES LABELS "WS-003;daq:FR-004;daq:FR-007;daq:FR-011")
endif()
add_subdirectory(cli)
install(TARGETS muon_daq_core EXPORT MuonCoreTargets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
# Only the implemented prototype interfaces are exported.
install(FILES include/muon/daq/buffer/monotonic_event_signal.hh
  include/muon/daq/buffer/slab_store.hh DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/muon/daq/buffer)
install(FILES include/muon/daq/core/device_state_machine.hh
  include/muon/daq/core/command_dispatcher.hh DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/muon/daq/core)
install(FILES include/muon/daq/hardware/board_adapter.hh
  include/muon/daq/hardware/fx3_protocol.hh
  include/muon/daq/hardware/fx3_stream_demuxer.hh
  include/muon/daq/hardware/fx3_threshold_loader.hh
  include/muon/daq/hardware/fx3_wire_codec.hh DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/muon/daq/hardware)
install(FILES include/muon/daq/persistence/raw_segment.hh
  include/muon/daq/persistence/sha256.hh DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/muon/daq/persistence)
install(FILES include/muon/daq/stream/raw_frame_bus.hh
  include/muon/daq/stream/raw_stream_source.hh DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/muon/daq/stream)
install(FILES include/muon/daq/types/common.hh
  include/muon/daq/types/time.hh DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/muon/daq/types)
