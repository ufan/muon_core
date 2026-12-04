cmake_minimum_required(VERSION 3.20)
project(muon_calibration LANGUAGES CXX)
include(CTest)
include(GNUInstallDirs)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(nlohmann_json REQUIRED)
find_package(Threads REQUIRED)

add_library(muon_calibration_core STATIC
  src/pedestal_fitter.cc
  src/baseline_extractor.cc
  src/threshold_builder.cc
)
add_library(Muon::Calibration ALIAS muon_calibration_core)
set_target_properties(muon_calibration_core PROPERTIES EXPORT_NAME Calibration)
target_compile_features(muon_calibration_core PUBLIC cxx_std_17)
target_compile_options(muon_calibration_core
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
)
target_include_directories(muon_calibration_core
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)
target_link_libraries(muon_calibration_core
  PUBLIC
    muon_conditions_core
    muon_preprocess_core
  PRIVATE
    nlohmann_json::nlohmann_json
    Threads::Threads
)

add_executable(muon_calib
  apps/muon_calib_main.cc
)
target_compile_options(muon_calib
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
)
target_compile_definitions(muon_calib
  PRIVATE
    MUON_DEFAULT_CONTRACTS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../contracts"
)
target_link_libraries(muon_calib
  PRIVATE
    muon_calibration_core
    muon_daq_ipc
    nlohmann_json::nlohmann_json
    Threads::Threads
)

if(BUILD_TESTING)
  add_executable(muon_calibration_test
    tests/calibration_test.cc
  )
  target_compile_options(muon_calibration_test
    PRIVATE
      -Wall
      -Wextra
      -Wpedantic
  )
  target_compile_definitions(muon_calibration_test
    PRIVATE
      MUON_CONTRACTS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../contracts"
      MUON_LEGACY_SHENTIE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../../legacy/config/shentie"
      MUON_DAQ_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../daq/tests/fixtures"
  )
  target_link_libraries(muon_calibration_test
    PRIVATE
      muon_calibration_core
      muon_daq_ipc
      nlohmann_json::nlohmann_json
      Threads::Threads
  )

  add_test(NAME calibration.pedestal_test COMMAND muon_calibration_test)
  set_tests_properties(calibration.pedestal_test PROPERTIES
    LABELS "daq:FR-003;daq:FR-004;daq:FR-009"
  )
endif()

install(TARGETS muon_calibration_core
  EXPORT MuonCoreTargets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
install(TARGETS muon_calib
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
install(FILES
  include/muon/calibration/pedestal_fitter.hh
  include/muon/calibration/baseline_extractor.hh
  include/muon/calibration/threshold_builder.hh
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/muon/calibration
)
