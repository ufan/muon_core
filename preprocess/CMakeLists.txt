cmake_minimum_required(VERSION 3.20)
project(muon_preprocess LANGUAGES CXX)
include(CTest)
include(GNUInstallDirs)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(nlohmann_json REQUIRED)
find_package(Threads REQUIRED)

add_library(muon_preprocess_core
  src/fx3_board_frame_decoder.cc
  src/preprocess_runner.cc
  src/hit_calibrator.cc
)

add_library(Muon::Preprocess ALIAS muon_preprocess_core)
set_target_properties(muon_preprocess_core PROPERTIES EXPORT_NAME Preprocess)
target_compile_features(muon_preprocess_core PUBLIC cxx_std_17)

target_include_directories(muon_preprocess_core
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)

target_link_libraries(muon_preprocess_core
  PUBLIC
    muon_daq_core
    muon_conditions_core
  PRIVATE
    nlohmann_json::nlohmann_json
)

add_executable(muon_preprocess
  apps/muon_preprocess_main.cc
)
target_link_libraries(muon_preprocess
  PRIVATE
    muon_preprocess_core
    muon_daq_ipc
    Threads::Threads
)

add_executable(muon_preprocess_fx3_decoder_test
  tests/fx3_decoder_test.cc
)
target_compile_definitions(muon_preprocess_fx3_decoder_test
  PRIVATE
    MUON_DAQ_TESTS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../daq/tests"
)
target_link_libraries(muon_preprocess_fx3_decoder_test
  PRIVATE
    muon_preprocess_core
)

add_executable(muon_preprocess_parity_test
  tests/preprocess_parity_test.cc
)
target_compile_definitions(muon_preprocess_parity_test
  PRIVATE
    MUON_DAQ_TESTS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../daq/tests"
)
target_link_libraries(muon_preprocess_parity_test
  PRIVATE
    muon_preprocess_core
    muon_daq_ipc
    nlohmann_json::nlohmann_json
    Threads::Threads
)

if(BUILD_TESTING)
  add_test(NAME preprocess.fx3_decoder_test COMMAND muon_preprocess_fx3_decoder_test)
  set_tests_properties(preprocess.fx3_decoder_test PROPERTIES
    LABELS "daq:FR-004;daq:FR-011"
  )

  add_test(NAME preprocess.parity_test COMMAND muon_preprocess_parity_test)
  set_tests_properties(preprocess.parity_test PROPERTIES
    LABELS "daq:FR-005;daq:FR-011;daq:FR-012"
  )
  add_executable(muon_preprocess_hit_calibrator_test
    tests/hit_calibrator_test.cc
  )
  target_link_libraries(muon_preprocess_hit_calibrator_test
    PRIVATE
      muon_preprocess_core
  )

  add_test(NAME preprocess.hit_calibrator_test COMMAND muon_preprocess_hit_calibrator_test)
  set_tests_properties(preprocess.hit_calibrator_test PROPERTIES
    LABELS "daq:FR-004;daq:FR-009;daq:FR-011"
  )
endif()

install(TARGETS muon_preprocess_core EXPORT MuonCoreTargets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

install(FILES
  include/muon/preprocess/decoded_board_frame.hh
  include/muon/preprocess/fx3_board_frame_decoder.hh
  include/muon/preprocess/preprocess_runner.hh
  include/muon/preprocess/hit_calibrator.hh
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/muon/preprocess)
