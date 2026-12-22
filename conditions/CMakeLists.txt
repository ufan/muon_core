muon_provide_threads()
muon_provide_sqlite3()
muon_provide_sqlitecpp()
muon_provide_zstd()
muon_provide_nlohmann_json()
muon_provide_jsoncons()
muon_provide_rapidcsv()
muon_provide_tomlplusplus()
muon_provide_nanoarrow()

# Locate contracts/system/conditions for build-time embedded schemas and v3 DDL.
set(_muon_cond_schemas_dir "")
if(DEFINED MUON_CONTRACTS_SYSTEM_CONDITIONS_DIR AND EXISTS "${MUON_CONTRACTS_SYSTEM_CONDITIONS_DIR}")
  get_filename_component(_muon_cond_schemas_dir "${MUON_CONTRACTS_SYSTEM_CONDITIONS_DIR}" REALPATH)
elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../contracts/system/conditions")
  get_filename_component(_muon_cond_schemas_dir "${CMAKE_CURRENT_SOURCE_DIR}/../../contracts/system/conditions" REALPATH)
elseif(DEFINED MuonContracts_DIR AND EXISTS "${MuonContracts_DIR}/../../../share/muon_contracts/system/conditions")
  get_filename_component(_muon_cond_schemas_dir "${MuonContracts_DIR}/../../../share/muon_contracts/system/conditions" REALPATH)
elseif(EXISTS "${CMAKE_BINARY_DIR}/_deps/contracts_stage/share/muon_contracts/system/conditions")
  get_filename_component(_muon_cond_schemas_dir "${CMAKE_BINARY_DIR}/_deps/contracts_stage/share/muon_contracts/system/conditions" REALPATH)
else()
  foreach(_pfx IN LISTS CMAKE_PREFIX_PATH)
    if(EXISTS "${_pfx}/share/muon_contracts/system/conditions")
      get_filename_component(_muon_cond_schemas_dir "${_pfx}/share/muon_contracts/system/conditions" REALPATH)
      break()
    endif()
  endforeach()
endif()
if(NOT _muon_cond_schemas_dir)
  message(FATAL_ERROR "MuonConditions: unable to locate contracts/system/conditions (set -DMUON_CONTRACTS_SYSTEM_CONDITIONS_DIR=...)")
endif()

find_package(Python3 COMPONENTS Interpreter REQUIRED)
set(_muon_embedded_schemas_hh "${CMAKE_CURRENT_BINARY_DIR}/generated/embedded_conditions_schemas.hh")
file(GLOB_RECURSE _muon_cond_embed_inputs CONFIGURE_DEPENDS
  "${_muon_cond_schemas_dir}/*.schema.json"
  "${_muon_cond_schemas_dir}/conditions_db_v3_schema.sql"
)
add_custom_command(
  OUTPUT "${_muon_embedded_schemas_hh}"
  COMMAND "${Python3_EXECUTABLE}"
          "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_schemas.py"
          --root "${_muon_cond_schemas_dir}"
          --output "${_muon_embedded_schemas_hh}"
  DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_schemas.py"
    ${_muon_cond_embed_inputs}
  COMMENT "Embedding conditions Draft 2020-12 JSON Schemas and v3 DDL into embedded_conditions_schemas.hh"
  VERBATIM
)
add_custom_target(muon_conditions_embedded_schemas DEPENDS "${_muon_embedded_schemas_hh}")

set(_muon_conditions_sources
  src/schema_validator.cc
  src/tabular_csv.cc
  src/campaign_config.cc
  src/channel_map.cc
  src/detector_alignment.cc
  src/detector_geometry.cc
  src/layer_tuning_profile.cc
  src/conditions_store.cc
)

# Guarded S1-W1..W3 v3 implementation sources (enabled automatically as workers land them).
set(_muon_conditions_v3_candidate_sources
  # S1-W1
  src/v3/store.cc
  src/v3/lamport_resolver.cc
  src/v3/sqlite_helpers.cc
  # S1-W2
  src/v3/document.cc
  src/v3/jcs.cc
  src/v3/ecsv_arrow.cc
  src/v3/registry.cc
  src/v3/builtin_codecs.cc
  src/v3/derivations.cc
  src/v3/provider.cc
  src/v3/stream_gate.cc
  src/v3/exposure.cc
  # S1-W3
  src/v3/baseline_generator.cc
  src/v3/inspector.cc
  src/v3/editor.cc
)
foreach(_v3_src IN LISTS _muon_conditions_v3_candidate_sources)
  if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${_v3_src}")
    list(APPEND _muon_conditions_sources "${_v3_src}")
  endif()
endforeach()

add_library(muon_core_conditions SHARED ${_muon_conditions_sources})
add_library(Muon::Conditions ALIAS muon_core_conditions)
set_target_properties(muon_core_conditions PROPERTIES EXPORT_NAME Conditions)
add_dependencies(muon_core_conditions muon_conditions_embedded_schemas)

muon_apply_compile_options(muon_core_conditions)

target_include_directories(muon_core_conditions
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
  PRIVATE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/generated>
)

# SQLiteCpp, nanoarrow, jsoncons, rapidcsv, toml++ remain strictly PRIVATE so MuonCoreTargets export stays clean.
if(TARGET SQLite3::SQLite3)
  set(_muon_sqlite3_target SQLite3::SQLite3)
else()
  set(_muon_sqlite3_target SQLite::SQLite3)
endif()
target_link_libraries(muon_core_conditions
  PUBLIC
    Muon::Component
    Muon::Edm
  PRIVATE
    $<BUILD_INTERFACE:SQLiteCpp>
    $<BUILD_INTERFACE:Muon::Nanoarrow>
    ${_muon_sqlite3_target}
    Muon::Zstd
    nlohmann_json::nlohmann_json
    Muon::Jsoncons
    Muon::Rapidcsv
    Muon::TomlPlusPlus
    Threads::Threads
)
if(UNIX AND NOT APPLE)
  target_link_options(muon_core_conditions PRIVATE
    "LINKER:--exclude-libs,libSQLiteCpp.a"
    "LINKER:--exclude-libs,libmuon_dep_nanoarrow.a"
  )
endif()

install(TARGETS muon_core_conditions
  EXPORT MuonCoreTargets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)

install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

if(BUILD_TESTING)
  add_executable(muon_conditions_store_test
    tests/conditions_store_test.cc
  )
  muon_apply_compile_options(muon_conditions_store_test)
  target_compile_definitions(muon_conditions_store_test
    PRIVATE
      MUON_CONTRACTS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../contracts"
      MUON_LEGACY_SHENTIE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../../legacy/config/shentie"
      MUON_LEGACY_NANKEDA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../../legacy/config/nankeda"
  )
  target_link_libraries(muon_conditions_store_test
    PRIVATE
      Muon::Conditions
      nlohmann_json::nlohmann_json
      Threads::Threads
  )

  add_test(NAME conditions.store_test COMMAND muon_conditions_store_test)
  set_tests_properties(conditions.store_test PROPERTIES LABELS "daq:FR-004;daq:FR-009")

  # Guarded S1-W1..W3 CTest targets (enabled automatically as workers add test files).
  set(_muon_v3_test_specs
    "tests/v3_lamport_oracle_test.cc|muon_v3_lamport_oracle_test|conditions.lamport_oracle_test|core:v3:w1"
    "tests/v3_sqlite_fault_test.cc|muon_v3_sqlite_fault_test|conditions.sqlite_concurrency_fault_test|core:v3:w1"
    "tests/v3_resource_sla_test.cc|muon_v3_resource_sla_test|conditions.resource_sla_benchmark|core:v3:w1"
    "tests/v3_codec_bijection_test.cc|muon_v3_codec_bijection_test|conditions.canonical_codec_bijection_test|core:v3:w2"
    "tests/v3_frame_chain_test.cc|muon_v3_frame_chain_test|conditions.frame_chain_derivation_test|core:v3:w2"
    "tests/v3_provider_tbb_test.cc|muon_v3_provider_tbb_test|conditions.provider_tbb_race_test|core:v3:w2"
    "tests/v3_stream_gate_test.cc|muon_v3_stream_gate_test|conditions.stream_gate_test|core:v3:w2"
    "tests/v3_legacy_convert_parity_test.cc|muon_v3_legacy_convert_parity_test|core.legacy_convert_parity_test|core:v3:w3"
    "tests/v3_editor_roundtrip_test.cc|muon_v3_editor_roundtrip_test|core.conditions_editor_roundtrip_test|core:v3:w3"
    "tests/v3_fleet_backup_replay_test.cc|muon_v3_fleet_backup_replay_test|core.fleet_backup_replay_test|core:v3:w3"
  )
  foreach(_spec IN LISTS _muon_v3_test_specs)
    string(REPLACE "|" ";" _spec_parts "${_spec}")
    list(GET _spec_parts 0 _src_rel)
    list(GET _spec_parts 1 _exe_name)
    list(GET _spec_parts 2 _ctest_name)
    list(GET _spec_parts 3 _ctest_label)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${_src_rel}")
      add_executable(${_exe_name} "${_src_rel}")
      muon_apply_compile_options(${_exe_name} PEDANTIC)
      target_compile_definitions(${_exe_name}
        PRIVATE
          MUON_CONTRACTS_SYSTEM_CONDITIONS_DIR="${_muon_cond_schemas_dir}"
          MUON_CORE_CONFIGS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../configs"
          MUON_LEGACY_SHENTIE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../../legacy/config/shentie"
          MUON_LEGACY_NANKEDA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../../legacy/config/nankeda"
          MUON_WORKSPACE_ROOT="${CMAKE_CURRENT_SOURCE_DIR}/../.."
      )
      target_link_libraries(${_exe_name}
        PRIVATE
          Muon::Conditions
          Catch2::Catch2WithMain
          nlohmann_json::nlohmann_json
          Threads::Threads
      )
      if(_exe_name STREQUAL "muon_v3_provider_tbb_test")
        muon_provide_tbb()
        target_link_libraries(${_exe_name} PRIVATE TBB::tbb)
      endif()
      if(_exe_name STREQUAL "muon_v3_resource_sla_test" OR
         _exe_name STREQUAL "muon_v3_sqlite_fault_test")
        target_link_libraries(${_exe_name} PRIVATE ${_muon_sqlite3_target})
      endif()
      if(_exe_name STREQUAL "muon_v3_legacy_convert_parity_test" AND
         EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../tools/legacy_convert/CMakeLists.txt")
        add_dependencies(${_exe_name} muon-legacy-convert)
        target_compile_definitions(${_exe_name}
          PRIVATE MUON_LEGACY_CONVERT_BIN="$<TARGET_FILE:muon-legacy-convert>"
        )
      endif()
      add_test(NAME "${_ctest_name}" COMMAND ${_exe_name})
      set_tests_properties("${_ctest_name}" PROPERTIES LABELS "${_ctest_label}")
    endif()
  endforeach()
endif()
