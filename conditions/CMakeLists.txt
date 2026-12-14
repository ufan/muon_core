muon_provide_threads()
muon_provide_sqlite3()
muon_provide_sqlitecpp()
muon_provide_zstd()
muon_provide_nlohmann_json()
muon_provide_jsoncons()
muon_provide_rapidcsv()
muon_provide_tomlplusplus()

add_library(muon_core_conditions SHARED
  src/schema_validator.cc
  src/tabular_csv.cc
  src/campaign_config.cc
  src/channel_map.cc
  src/detector_alignment.cc
  src/detector_geometry.cc
  src/layer_tuning_profile.cc
  src/conditions_store.cc
)
add_library(Muon::Conditions ALIAS muon_core_conditions)
set_target_properties(muon_core_conditions PROPERTIES EXPORT_NAME Conditions)

muon_apply_compile_options(muon_core_conditions)

target_include_directories(muon_core_conditions
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)

# SQLiteCpp, jsoncons, rapidcsv remain strictly PRIVATE so MuonCoreTargets export stays clean.
if(TARGET SQLite3::SQLite3)
  set(_muon_sqlite3_target SQLite3::SQLite3)
else()
  set(_muon_sqlite3_target SQLite::SQLite3)
endif()
target_link_libraries(muon_core_conditions
  PUBLIC
    Muon::Edm
  PRIVATE
    $<BUILD_INTERFACE:SQLiteCpp>
    ${_muon_sqlite3_target}
    Muon::Zstd
    nlohmann_json::nlohmann_json
    Muon::Jsoncons
    Muon::Rapidcsv
    Muon::TomlPlusPlus
    Threads::Threads
)
if(UNIX AND NOT APPLE)
  target_link_options(muon_core_conditions PRIVATE "LINKER:--exclude-libs,libSQLiteCpp.a")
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
endif()
