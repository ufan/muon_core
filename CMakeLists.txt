cmake_minimum_required(VERSION 3.20)
project(MuonCore VERSION 0.3.0 LANGUAGES C CXX)

include(CTest)
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

if(UNIX AND NOT APPLE)
  set(CMAKE_INSTALL_RPATH "$ORIGIN;$ORIGIN/../${CMAKE_INSTALL_LIBDIR}")
endif()

find_package(Git QUIET)
set(MUON_CORE_GIT_SHA "dev0000")
if(Git_FOUND)
  execute_process(
    COMMAND ${GIT_EXECUTABLE} rev-parse --short=12 HEAD
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    OUTPUT_VARIABLE _muon_core_git_sha
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET
  )
  if(_muon_core_git_sha)
    set(MUON_CORE_GIT_SHA "${_muon_core_git_sha}")
  endif()
endif()
add_compile_definitions(MUON_CORE_GIT_SHA="${MUON_CORE_GIT_SHA}")

# Locate MuonCMake in superbuild, sibling platform/, or CMAKE_PREFIX_PATH.
if(NOT DEFINED MUON_CMAKE_DIR)
  if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../platform/cmake/MuonCMake.cmake")
    get_filename_component(MUON_CMAKE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../platform/cmake" REALPATH)
  endif()
endif()
if(DEFINED MUON_CMAKE_DIR)
  include("${MUON_CMAKE_DIR}/MuonCMake.cmake")
else()
  find_package(MuonCMake REQUIRED)
endif()

if(NOT TARGET Muon::WireFx3)
  set(_contracts_stage_dir "${CMAKE_CURRENT_BINARY_DIR}/_deps/contracts_stage")
  set(_contracts_build_dir "${CMAKE_CURRENT_BINARY_DIR}/_deps/contracts_build")
  get_filename_component(_stage_contracts_real "${_contracts_stage_dir}" REALPATH)

  set(_stage_contracts_from_sibling FALSE)
  if(DEFINED MuonContracts_DIR AND MuonContracts_DIR)
    get_filename_component(_cached_contracts_real "${MuonContracts_DIR}" REALPATH)
    string(FIND "${_cached_contracts_real}" "${_stage_contracts_real}/" _c_stage_pos)
    if(_c_stage_pos EQUAL 0)
      set(_stage_contracts_from_sibling TRUE)
    endif()
  endif()

  if(NOT _stage_contracts_from_sibling)
    find_package(MuonContracts CONFIG QUIET COMPONENTS WireFx3)
    if(NOT MuonContracts_FOUND)
      set(_stage_contracts_from_sibling TRUE)
    endif()
  endif()

  if(_stage_contracts_from_sibling AND NOT CMAKE_CROSSCOMPILING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../contracts/CMakeLists.txt")
    set(_cfg_type "${CMAKE_BUILD_TYPE}")
    if(NOT _cfg_type)
      set(_cfg_type "RelWithDebInfo")
    endif()
    set(_contracts_stage_flags_val
      "${_cfg_type}|${CMAKE_C_FLAGS}|${CMAKE_CXX_FLAGS}|${CMAKE_EXE_LINKER_FLAGS}|${CMAKE_SHARED_LINKER_FLAGS}")
    set(_contracts_stage_stamp "${_contracts_build_dir}/.muon_stage_flags")
    set(_contracts_stage_reconfigure FALSE)
    if(NOT EXISTS "${_contracts_build_dir}/CMakeCache.txt" OR
       NOT EXISTS "${_contracts_stage_dir}/lib/cmake/MuonContracts/MuonContractsConfig.cmake" OR
       NOT EXISTS "${_contracts_stage_stamp}")
      set(_contracts_stage_reconfigure TRUE)
    else()
      file(READ "${_contracts_stage_stamp}" _prev_contracts_stage_flags)
      if(NOT "${_prev_contracts_stage_flags}" STREQUAL "${_contracts_stage_flags_val}")
        set(_contracts_stage_reconfigure TRUE)
      endif()
    endif()
    if(_contracts_stage_reconfigure)
      message(STATUS "MuonCore: configuring sibling ../contracts into ${_contracts_stage_dir}")
      execute_process(
        COMMAND "${CMAKE_COMMAND}" -S "${CMAKE_CURRENT_SOURCE_DIR}/../contracts" -B "${_contracts_build_dir}"
          -G "${CMAKE_GENERATOR}" -DCMAKE_BUILD_TYPE=${_cfg_type}
          "-DCMAKE_C_FLAGS=${CMAKE_C_FLAGS}"
          "-DCMAKE_CXX_FLAGS=${CMAKE_CXX_FLAGS}"
          "-DCMAKE_EXE_LINKER_FLAGS=${CMAKE_EXE_LINKER_FLAGS}"
          "-DCMAKE_SHARED_LINKER_FLAGS=${CMAKE_SHARED_LINKER_FLAGS}"
          -DCMAKE_INSTALL_RPATH=\$ORIGIN -DCMAKE_INSTALL_RPATH_USE_LINK_PATH=TRUE
          -DMUON_CONTRACTS_BUILD_WIRE=ON -DMUON_CONTRACTS_BUILD_PROTO=OFF -DBUILD_TESTING=OFF
          -DCMAKE_INSTALL_PREFIX=${_contracts_stage_dir}
        RESULT_VARIABLE _rc)
      if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "MuonCore: failed to configure ../contracts (${_rc})")
      endif()
      file(WRITE "${_contracts_stage_stamp}" "${_contracts_stage_flags_val}")
    endif()
    message(STATUS "MuonCore: incrementally building/installing sibling ../contracts into ${_contracts_stage_dir}")
    execute_process(COMMAND "${CMAKE_COMMAND}" --build "${_contracts_build_dir}" --parallel RESULT_VARIABLE _rc)
    if(NOT _rc EQUAL 0)
      message(FATAL_ERROR "MuonCore: failed to build ../contracts (${_rc})")
    endif()
    execute_process(COMMAND "${CMAKE_COMMAND}" --install "${_contracts_build_dir}" RESULT_VARIABLE _rc)
    if(NOT _rc EQUAL 0)
      message(FATAL_ERROR "MuonCore: failed to install ../contracts (${_rc})")
    endif()
    unset(MuonContracts_DIR CACHE)
    list(PREPEND CMAKE_PREFIX_PATH "${_contracts_stage_dir}")
    find_package(MuonContracts CONFIG REQUIRED COMPONENTS WireFx3)
  elseif(NOT TARGET Muon::WireFx3)
    find_package(MuonContracts CONFIG REQUIRED COMPONENTS WireFx3)
  endif()
endif()

muon_provide_catch2()
muon_provide_nlohmann_json()

add_subdirectory(edm)
add_subdirectory(component)
add_subdirectory(conditions)
add_subdirectory(pipeline)
add_subdirectory(preprocess)
add_subdirectory(recon)
add_subdirectory(qc)
add_subdirectory(calibration)
add_subdirectory(monitoring)
add_subdirectory(io)
add_subdirectory(plugins/demo_voxel)
add_subdirectory(plugins/track_fit_2d)
add_subdirectory(plugins/clustering)
add_subdirectory(plugins/mva_recon)
add_subdirectory(cli)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tools/legacy_convert/CMakeLists.txt")
  add_subdirectory(tools/legacy_convert)
endif()

# Enforce ADR-015 / ADR-019 DAG purity across all core shared libraries and binaries.
muon_assert_targets_forbid_links(
  TARGETS
    muon_core_component
    muon_core_edm
    muon_core_conditions
    muon_core_pipeline
    muon_core_preprocess
    muon_core_recon
    muon_core_qc
    muon_core_calibration
    muon_core_monitoring
    muon_core_io
    muon-pipe
  FORBIDDEN
    Muon::Backbone
    Muon::Daq
    Muon::Gateway
    Muon::ContractsProto
    Muon::ContractsCommon
    protobuf::libprotobuf
    Muon::Zmq
    PkgConfig::LIBUSB
    usb-1.0
    Muon::Libhv
    muon_hv_static
  MESSAGE "ADR-015 / ADR-019 DAG purity violation: MuonCore must stay hardware-, network-, and protobuf-free"
)

# Stamp SONAME ABI versioning consistently across all exported MuonCore shared libraries.
foreach(_core_shlib IN ITEMS
    muon_core_component
    muon_core_edm
    muon_core_conditions
    muon_core_pipeline
    muon_core_preprocess
    muon_core_recon
    muon_core_qc
    muon_core_calibration
    muon_core_monitoring
    muon_core_io)
  if(TARGET ${_core_shlib})
    set_target_properties(${_core_shlib} PROPERTIES
      VERSION ${PROJECT_VERSION}
      SOVERSION 0
    )
  endif()
endforeach()

add_library(muon_core_umbrella INTERFACE)
add_library(Muon::Core ALIAS muon_core_umbrella)
set_target_properties(muon_core_umbrella PROPERTIES EXPORT_NAME Core)
target_link_libraries(muon_core_umbrella
  INTERFACE
    Muon::Component
    Muon::Edm
    Muon::Conditions
    Muon::Pipeline
    Muon::Preprocess
    Muon::Recon
    Muon::Calibration
    Muon::Monitoring
    Muon::Qc
    Muon::Io
)

install(TARGETS muon_core_umbrella
  EXPORT MuonCoreTargets
)

install(EXPORT MuonCoreTargets
  FILE MuonCoreTargets.cmake
  NAMESPACE Muon::
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/MuonCore
)

configure_package_config_file(cmake/MuonCoreConfig.cmake.in
  ${CMAKE_CURRENT_BINARY_DIR}/MuonCoreConfig.cmake
  INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/MuonCore
)
write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/MuonCoreConfigVersion.cmake
  VERSION ${PROJECT_VERSION}
  COMPATIBILITY SameMajorVersion
)
install(FILES
  ${CMAKE_CURRENT_BINARY_DIR}/MuonCoreConfig.cmake
  ${CMAKE_CURRENT_BINARY_DIR}/MuonCoreConfigVersion.cmake
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/MuonCore
)
install(DIRECTORY configs/topologies/ DESTINATION ${CMAKE_INSTALL_DATADIR}/muon_core/topologies)
install(DIRECTORY configs/qc/ DESTINATION ${CMAKE_INSTALL_DATADIR}/muon_core/qc)
install(DIRECTORY configs/conditions/ DESTINATION ${CMAKE_INSTALL_DATADIR}/muon_core/conditions)
install(DIRECTORY contracts/ DESTINATION ${CMAKE_INSTALL_DATADIR}/muon_core/contracts)

if(BUILD_TESTING)
  add_executable(muon_core_pipeline_integration_test
    tests/pipeline_integration_test.cc
  )
  muon_apply_compile_options(muon_core_pipeline_integration_test)
  target_compile_definitions(muon_core_pipeline_integration_test
    PRIVATE
      MUON_CORE_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures"
      MUON_CORE_TOPOLOGIES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/configs/topologies"
      MUON_LEGACY_SHENTIE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../legacy/config/shentie"
      MUON_DEMO_VOXEL_PLUGIN_PATH="$<TARGET_FILE:muon_demo_voxel_plugin>"
  )
  target_link_libraries(muon_core_pipeline_integration_test
    PRIVATE
      Muon::Core
      Catch2::Catch2WithMain
  )
  foreach(_pid PIPE-001 PIPE-002 PIPE-003 PIPE-004 PIPE-005 PIPE-006 PIPE-009)
    add_test(NAME "core.${_pid}"
      COMMAND muon_core_pipeline_integration_test "[${_pid}]"
    )
    set_tests_properties("core.${_pid}" PROPERTIES LABELS "${_pid}")
  endforeach()

  add_executable(muon_core_concurrent_fanout_same_type_test
    tests/concurrent_fanout_same_type_test.cc
  )
  muon_apply_compile_options(muon_core_concurrent_fanout_same_type_test)
  target_link_libraries(muon_core_concurrent_fanout_same_type_test
    PRIVATE
      Muon::Core
      Catch2::Catch2WithMain
  )
  add_test(NAME core.concurrent_fanout_same_type_test
    COMMAND muon_core_concurrent_fanout_same_type_test
  )
  set_tests_properties(core.concurrent_fanout_same_type_test PROPERTIES LABELS "core:issue5")

  add_executable(muon_core_v2_features_test
    tests/v2_features_test.cc
  )
  muon_apply_compile_options(muon_core_v2_features_test)
  target_compile_definitions(muon_core_v2_features_test
    PRIVATE
      MUON_CORE_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures"
      MUON_CORE_TOPOLOGIES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/configs/topologies"
      MUON_LEGACY_SHENTIE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../legacy/config/shentie"
      MUON_CORE_CONDITIONS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/configs/conditions"
      MUON_PIPE_BIN="$<TARGET_FILE:muon-pipe>"
  )
  target_link_libraries(muon_core_v2_features_test
    PRIVATE
      Muon::Core
      nlohmann_json::nlohmann_json
      Catch2::Catch2WithMain
  )
  add_test(NAME core.v2_features_test
    COMMAND muon_core_v2_features_test
  )
  set_tests_properties(core.v2_features_test PROPERTIES LABELS "core:v2")

  add_executable(muon_core_phase3_science_audit_and_plugins_test
    tests/phase3_science_audit_and_plugins_test.cc
  )
  muon_apply_compile_options(muon_core_phase3_science_audit_and_plugins_test)
  target_compile_definitions(muon_core_phase3_science_audit_and_plugins_test
    PRIVATE
      MUON_CORE_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures"
      MUON_CORE_TOPOLOGIES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/configs/topologies"
      MUON_LEGACY_SHENTIE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../legacy/config/shentie"
      MUON_TRACK_FIT_2D_PLUGIN_PATH="$<TARGET_FILE:muon_track_fit_2d_plugin>"
      MUON_CLUSTERING_PLUGIN_PATH="$<TARGET_FILE:muon_clustering_plugins>"
  )
  target_link_libraries(muon_core_phase3_science_audit_and_plugins_test
    PRIVATE
      Muon::Core
      Muon::WireFx3
      nlohmann_json::nlohmann_json
      Catch2::Catch2WithMain
  )
  add_test(NAME core.phase3_science_audit_and_plugins_test
    COMMAND muon_core_phase3_science_audit_and_plugins_test
  )
  set_tests_properties(core.phase3_science_audit_and_plugins_test PROPERTIES LABELS "core:phase3")

  add_executable(muon_core_mixed_variants_and_tuning_test
    tests/mixed_variants_and_tuning_test.cc
  )
  muon_apply_compile_options(muon_core_mixed_variants_and_tuning_test)
  target_compile_definitions(muon_core_mixed_variants_and_tuning_test
    PRIVATE
      MUON_MVA_RECON_PLUGIN_PATH="$<TARGET_FILE:muon_mva_recon_plugin>"
  )
  target_link_libraries(muon_core_mixed_variants_and_tuning_test
    PRIVATE
      Muon::Core
      Catch2::Catch2WithMain
  )
  add_test(NAME core.mixed_variants_and_tuning_test
    COMMAND muon_core_mixed_variants_and_tuning_test
  )
  set_tests_properties(core.mixed_variants_and_tuning_test PROPERTIES LABELS "core:variants")

  add_executable(muon_core_mcap_standalone_and_provenance_test
    tests/mcap_standalone_and_provenance_test.cc
  )
  muon_apply_compile_options(muon_core_mcap_standalone_and_provenance_test)
  target_compile_definitions(muon_core_mcap_standalone_and_provenance_test
    PRIVATE
      MUON_CORE_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures"
      MUON_CORE_TOPOLOGIES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/configs/topologies"
      MUON_CORE_CONDITIONS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/configs/conditions"
      MUON_PIPE_BIN="$<TARGET_FILE:muon-pipe>"
      MCAP_COMPRESSION_NO_LZ4=1
  )
  target_link_libraries(muon_core_mcap_standalone_and_provenance_test
    PRIVATE
      Muon::Core
      Muon::Mcap
      nlohmann_json::nlohmann_json
      Catch2::Catch2WithMain
  )
  add_test(NAME core.mcap_standalone_and_provenance_test
    COMMAND muon_core_mcap_standalone_and_provenance_test
  )
  set_tests_properties(core.mcap_standalone_and_provenance_test PROPERTIES LABELS "core:v3:w5")

  add_executable(muon_core_imaging_exposure_parity_test
    tests/imaging_exposure_parity_test.cc
  )
  muon_apply_compile_options(muon_core_imaging_exposure_parity_test)
  target_compile_definitions(muon_core_imaging_exposure_parity_test
    PRIVATE
      MUON_CORE_TOPOLOGIES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/configs/topologies"
      MUON_CORE_CONDITIONS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/configs/conditions"
  )
  target_link_libraries(muon_core_imaging_exposure_parity_test
    PRIVATE
      Muon::Core
      nlohmann_json::nlohmann_json
      Catch2::Catch2WithMain
  )
  add_test(NAME core.imaging_exposure_parity_test
    COMMAND muon_core_imaging_exposure_parity_test
  )
  set_tests_properties(core.imaging_exposure_parity_test PROPERTIES LABELS "core:v3:w5")

  add_test(NAME core.package_consumer
    COMMAND ${CMAKE_COMMAND}
      -DCORE_BINARY_DIR=${CMAKE_BINARY_DIR}
      -DMUON_CONTRACTS_DIR_HINT=${MuonContracts_DIR}
      "-DCONSUMER_CXX_FLAGS=${CMAKE_CXX_FLAGS}"
      -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/package_consumer.cmake
  )
  set_tests_properties(core.package_consumer PROPERTIES LABELS "WS-004")
endif()
