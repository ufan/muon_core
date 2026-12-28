muon_provide_nlohmann_json()

add_library(muon_core_observables SHARED
  src/observables.cc
)
add_library(Muon::Observables ALIAS muon_core_observables)
set_target_properties(muon_core_observables PROPERTIES EXPORT_NAME Observables)

muon_apply_compile_options(muon_core_observables)

target_include_directories(muon_core_observables
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)

# Keep nlohmann_json strictly PRIVATE so public MuonCore headers stay third-party-free.
target_link_libraries(muon_core_observables
  PUBLIC
    Muon::Component
    Muon::Edm
    Muon::Conditions
    Muon::Pipeline
  PRIVATE
    nlohmann_json::nlohmann_json
)

install(TARGETS muon_core_observables
  EXPORT MuonCoreTargets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)

install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

if(BUILD_TESTING)
  add_executable(muon_core_observables_test
    tests/observables_test.cc
  )
  muon_apply_compile_options(muon_core_observables_test)
  target_compile_definitions(muon_core_observables_test
    PRIVATE
      MUON_CORE_CONDITIONS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../configs/conditions"
      MUON_CORE_TOPOLOGIES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../configs/topologies"
  )
  target_link_libraries(muon_core_observables_test
    PRIVATE
      Muon::Observables
      Muon::Recon
      Muon::Preprocess
      nlohmann_json::nlohmann_json
      Catch2::Catch2WithMain
  )
  add_test(NAME core.observables_test COMMAND muon_core_observables_test)
  set_tests_properties(core.observables_test PROPERTIES LABELS "core:observables")
endif()
