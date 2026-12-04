cmake_minimum_required(VERSION 3.20)
project(muon_monitoring LANGUAGES CXX)
include(CTest)
include(GNUInstallDirs)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(nlohmann_json REQUIRED)
find_package(Threads REQUIRED)

if(NOT TARGET muon_hv_static)
  add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../third_party/libhv"
                   "${CMAKE_CURRENT_BINARY_DIR}/third_party/libhv"
                   EXCLUDE_FROM_ALL)
endif()

# Transport-agnostic core monitoring library (zero libhv in public interface or link graph).
add_library(muon_monitoring_core STATIC
  src/metrics_registry.cc
  src/dqm_analyzer.cc
  src/telemetry_harvester.cc
)
add_library(Muon::Monitoring ALIAS muon_monitoring_core)
set_target_properties(muon_monitoring_core PROPERTIES EXPORT_NAME Monitoring)
target_compile_features(muon_monitoring_core PUBLIC cxx_std_17)
target_compile_options(muon_monitoring_core
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
)
target_include_directories(muon_monitoring_core
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)
target_link_libraries(muon_monitoring_core
  PUBLIC
    muon_conditions_core
    muon_preprocess_core
  PRIVATE
    nlohmann_json::nlohmann_json
    Threads::Threads
)

# Private HTTP/SSE/OpenMetrics transport adapter isolating libhv strictly inside libhv_dqm_server.cc.
add_library(muon_dqm_http STATIC
  src/libhv_dqm_server.cc
)
target_compile_features(muon_dqm_http PUBLIC cxx_std_17)
target_compile_options(muon_dqm_http
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
)
target_link_libraries(muon_dqm_http
  PUBLIC
    muon_monitoring_core
  PRIVATE
    muon_hv_static
    nlohmann_json::nlohmann_json
    Threads::Threads
)

add_executable(muon_dqm
  apps/muon_dqm_main.cc
)
target_compile_options(muon_dqm
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
)
target_compile_definitions(muon_dqm
  PRIVATE
    MUON_DEFAULT_CONTRACTS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../contracts"
)
target_link_libraries(muon_dqm
  PRIVATE
    muon_dqm_http
    muon_daq_ipc
    Threads::Threads
)

if(BUILD_TESTING)
  add_executable(muon_monitoring_dqm_test
    tests/monitoring_dqm_test.cc
  )
  target_compile_options(muon_monitoring_dqm_test
    PRIVATE
      -Wall
      -Wextra
      -Wpedantic
  )
  target_link_libraries(muon_monitoring_dqm_test
    PRIVATE
      muon_monitoring_core
      Threads::Threads
  )

  add_executable(muon_monitoring_dqm_service_e2e_test
    tests/dqm_service_e2e_test.cc
  )
  target_compile_options(muon_monitoring_dqm_service_e2e_test
    PRIVATE
      -Wall
      -Wextra
      -Wpedantic
  )
  target_compile_definitions(muon_monitoring_dqm_service_e2e_test
    PRIVATE
      MUON_DAQ_TESTS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../daq/tests"
      MUON_LEGACY_SHENTIE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../../legacy/config/shentie"
  )
  target_link_libraries(muon_monitoring_dqm_service_e2e_test
    PRIVATE
      muon_dqm_http
      muon_daq_ipc
      nlohmann_json::nlohmann_json
      Threads::Threads
  )

  add_test(NAME monitoring.dqm_test COMMAND muon_monitoring_dqm_test)
  set_tests_properties(monitoring.dqm_test PROPERTIES LABELS "daq:FR-009;daq:FR-012")

  add_test(NAME monitoring.dqm_service_e2e_test COMMAND muon_monitoring_dqm_service_e2e_test)
  set_tests_properties(monitoring.dqm_service_e2e_test
    PROPERTIES LABELS "daq:FR-007;daq:FR-009;daq:FR-011;daq:FR-012"
  )
endif()

install(TARGETS muon_monitoring_core
  EXPORT MuonCoreTargets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
install(FILES
  include/muon/monitoring/metrics_registry.hh
  include/muon/monitoring/dqm_analyzer.hh
  include/muon/monitoring/telemetry_harvester.hh
  include/muon/monitoring/dqm_server.hh
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/muon/monitoring
)
