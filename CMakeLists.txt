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

if(UNIX AND NOT APPLE AND CMAKE_BUILD_RPATH)
  set(_muon_core_build_rpaths "")
  foreach(_core_sub IN ITEMS
      io monitoring calibration qc observables recon preprocess pipeline conditions component edm)
    list(APPEND _muon_core_build_rpaths "${CMAKE_CURRENT_BINARY_DIR}/${_core_sub}")
  endforeach()
  list(PREPEND CMAKE_BUILD_RPATH ${_muon_core_build_rpaths})
  unset(_core_sub)
  unset(_muon_core_build_rpaths)
endif()

if(NOT TARGET Muon::WireFx3)
  find_package(MuonContracts CONFIG REQUIRED COMPONENTS WireFx3)
endif()

muon_provide_catch2()
muon_provide_nlohmann_json()

add_subdirectory(edm)
add_subdirectory(component)
add_subdirectory(conditions)
add_subdirectory(pipeline)
add_subdirectory(preprocess)
add_subdirectory(recon)
add_subdirectory(observables)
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
    muon_core_observables
    muon_core_qc
    muon_core_calibration
    muon_core_monitoring
    muon_core_io
    muon-pipe
  FORBIDDEN
    Muon::Backbone
    Muon::Daq
    Muon::Gateway
    Muon::ContractsEnvelope
    muon_contracts_envelope
    Muon::ContractsProto
    muon_contracts_proto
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
    muon_core_observables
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
    Muon::Observables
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
  if(MUON_WITH_ROOT)
    find_package(ROOT CONFIG REQUIRED COMPONENTS Core RIO Hist Tree)
  endif()
  if(MUON_WITH_ARROW)
    find_package(Arrow CONFIG REQUIRED)
    find_package(Parquet CONFIG REQUIRED)
  endif()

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
      $<$<BOOL:${MUON_WITH_ROOT}>:ROOT::Core ROOT::RIO ROOT::Hist ROOT::Tree>
      $<$<BOOL:${MUON_WITH_ARROW}>:Parquet::parquet_shared Arrow::arrow_shared>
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

  add_executable(muon_core_wave1_qual_remediations_test
    tests/wave1_qual_remediations_test.cc
  )
  muon_apply_compile_options(muon_core_wave1_qual_remediations_test)
  target_compile_definitions(muon_core_wave1_qual_remediations_test
    PRIVATE
      MUON_CORE_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures"
      MUON_CORE_TOPOLOGIES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/configs/topologies"
      MUON_CORE_CONDITIONS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/configs/conditions"
      MUON_PIPE_BIN="$<TARGET_FILE:muon-pipe>"
      MCAP_COMPRESSION_NO_LZ4=1
  )
  target_link_libraries(muon_core_wave1_qual_remediations_test
    PRIVATE
      Muon::Core
      Muon::Mcap
      nlohmann_json::nlohmann_json
      Catch2::Catch2WithMain
  )
  foreach(_tid TD-QUAL-14 TD-QUAL-21 TD-QUAL-19 TD-QUAL-09 TD-QUAL-16 TD-QUAL-20 TD-QUAL-23 TD-QUAL-24 TD-QUAL-26 TD-QUAL-27)
    add_test(NAME "core.${_tid}"
      COMMAND muon_core_wave1_qual_remediations_test "[${_tid}]"
    )
    set_tests_properties("core.${_tid}" PROPERTIES LABELS "${_tid};core:wave1")
  endforeach()

  set(_core_upstream_contracts_bdir "")
  if(NOT MuonContracts_DIR AND TARGET muon_wire_fx3)
    get_target_property(_core_c_bdir muon_wire_fx3 BINARY_DIR)
    if(_core_c_bdir)
      set(_core_upstream_contracts_bdir "${_core_c_bdir}")
    endif()
  endif()

  string(REPLACE ";" "|" _core_extra_prefix_pipe "${CMAKE_PREFIX_PATH}")

  add_test(NAME core.package_consumer
    COMMAND ${CMAKE_COMMAND}
      -DCORE_BINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}
      -DMUON_CONTRACTS_DIR_HINT=${MuonContracts_DIR}
      -DUPSTREAM_CONTRACTS_BINARY_DIR=${_core_upstream_contracts_bdir}
      "-DEXTRA_PREFIX_PATHS_PIPE=${_core_extra_prefix_pipe}"
      "-DCONSUMER_CXX_FLAGS=${CMAKE_CXX_FLAGS}"
      -DTEST_CONFIG=$<CONFIG>
      -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/package_consumer.cmake
  )
  set_tests_properties(core.package_consumer PROPERTIES LABELS "WS-004")
endif()
