muon_provide_cli11()
muon_provide_nlohmann_json()
muon_provide_threads()
muon_provide_boost_histogram()

add_library(muon_core_monitoring SHARED
  src/metrics_registry.cc
  src/dqm_analyzer.cc
  src/telemetry_harvester.cc
  src/stages/dqm_monitor_stage.cc
  src/monitoring_stages.cc
)
add_library(Muon::Monitoring ALIAS muon_core_monitoring)
set_target_properties(muon_core_monitoring PROPERTIES EXPORT_NAME Monitoring)

muon_apply_compile_options(muon_core_monitoring)

target_include_directories(muon_core_monitoring
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(muon_core_monitoring
  PUBLIC
    Muon::Edm
    Muon::Conditions
    Muon::Pipeline
    Muon::Preprocess
  PRIVATE
    $<BUILD_INTERFACE:Muon::BoostHistogram>
    nlohmann_json::nlohmann_json
    Threads::Threads
)

add_executable(muon_dqm
  apps/muon_dqm_main.cc
)
muon_apply_compile_options(muon_dqm)
target_compile_definitions(muon_dqm
  PRIVATE
    MUON_DEFAULT_CONTRACTS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../contracts"
)
target_link_libraries(muon_dqm
  PRIVATE
    Muon::Monitoring
    CLI11::CLI11
    Threads::Threads
)

if(BUILD_TESTING)
  add_executable(muon_monitoring_dqm_test
    tests/monitoring_dqm_test.cc
  )
  muon_apply_compile_options(muon_monitoring_dqm_test)
  target_link_libraries(muon_monitoring_dqm_test
    PRIVATE
      Muon::Monitoring
      Threads::Threads
  )

  add_executable(muon_monitoring_dqm_service_e2e_test
    tests/dqm_service_e2e_test.cc
  )
  muon_apply_compile_options(muon_monitoring_dqm_service_e2e_test)
  target_compile_definitions(muon_monitoring_dqm_service_e2e_test
    PRIVATE
      MUON_CORE_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../tests/fixtures"
      MUON_LEGACY_SHENTIE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../../legacy/config/shentie"
  )
  target_link_libraries(muon_monitoring_dqm_service_e2e_test
    PRIVATE
      Muon::Monitoring
      nlohmann_json::nlohmann_json
      Threads::Threads
  )

  add_test(NAME monitoring.dqm_test COMMAND muon_monitoring_dqm_test)
  set_tests_properties(monitoring.dqm_test PROPERTIES LABELS "core:FR-009;core:FR-012")

  add_test(NAME monitoring.dqm_service_e2e_test COMMAND muon_monitoring_dqm_service_e2e_test)
  set_tests_properties(monitoring.dqm_service_e2e_test
    PROPERTIES LABELS "core:FR-007;core:FR-009;core:FR-011;core:FR-012"
  )
endif()

install(TARGETS muon_core_monitoring
  EXPORT MuonCoreTargets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
install(TARGETS muon_dqm
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
