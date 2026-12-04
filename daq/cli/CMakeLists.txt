cmake_minimum_required(VERSION 3.20)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  project(muon_daq_cli LANGUAGES CXX)
  include(CTest)
  include(GNUInstallDirs)
  set(CMAKE_CXX_STANDARD 17)
  set(CMAKE_CXX_STANDARD_REQUIRED ON)
  set(CMAKE_CXX_EXTENSIONS OFF)
endif()

find_package(nlohmann_json REQUIRED)
find_package(Threads REQUIRED)

add_library(muon_daq_http_client STATIC
  src/http_client.cc
)
target_include_directories(muon_daq_http_client
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)
target_compile_features(muon_daq_http_client PUBLIC cxx_std_17)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(muon_daq_http_client PRIVATE -Wall -Wextra -Wpedantic)
endif()

add_executable(muon_daqctl
  src/muon_daqctl_main.cc
)
target_link_libraries(muon_daqctl
  PRIVATE
    muon_daq_http_client
    nlohmann_json::nlohmann_json
)
target_compile_features(muon_daqctl PRIVATE cxx_std_17)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(muon_daqctl PRIVATE -Wall -Wextra -Wpedantic)
endif()

install(TARGETS muon_daqctl
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)

if(BUILD_TESTING)
  add_executable(muon_daqctl_cli_test
    tests/daqctl_cli_test.cc
  )
  target_link_libraries(muon_daqctl_cli_test
    PRIVATE
      muon_daq_http_client
      nlohmann_json::nlohmann_json
      Threads::Threads
  )
  target_compile_features(muon_daqctl_cli_test PRIVATE cxx_std_17)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(muon_daqctl_cli_test PRIVATE -Wall -Wextra -Wpedantic)
  endif()
  target_compile_definitions(muon_daqctl_cli_test
    PRIVATE
      MUON_DAQCTL_BIN="$<TARGET_FILE:muon_daqctl>"
      MUON_DAQ_FIXTURE_COSMIC="${CMAKE_CURRENT_SOURCE_DIR}/../tests/fixtures/f2_cosmic_t0.dat"
  )
  add_dependencies(muon_daqctl_cli_test muon_daqctl)
  if(TARGET muon_daqd)
    target_compile_definitions(muon_daqctl_cli_test
      PRIVATE
        MUON_DAQD_BIN_DEFAULT="$<TARGET_FILE:muon_daqd>"
    )
    add_dependencies(muon_daqctl_cli_test muon_daqd)
  endif()

  add_test(NAME daq.daqctl_cli_test COMMAND muon_daqctl_cli_test)
  set_tests_properties(daq.daqctl_cli_test PROPERTIES LABELS "daq:FR-008;daq:FR-010")
endif()
