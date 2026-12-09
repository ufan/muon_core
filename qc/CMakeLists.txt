muon_provide_threads()
muon_provide_nlohmann_json()
muon_provide_tomlplusplus()
muon_provide_boost_histogram()

add_library(muon_core_qc SHARED
  src/qc_types.cc
  src/qc_engine.cc
  src/builtin_qc_components.cc
)
add_library(Muon::Qc ALIAS muon_core_qc)
set_target_properties(muon_core_qc PROPERTIES EXPORT_NAME Qc)

muon_apply_compile_options(muon_core_qc)

target_include_directories(muon_core_qc
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

# ADR-021: Keep Boost.Histogram and tomlplusplus strictly PRIVATE BUILD_INTERFACE so
# MuonCoreTargets export stays clean on x86_64 and OK3568-C ARM64.
target_link_libraries(muon_core_qc
  PUBLIC
    Muon::Edm
    Muon::Conditions
    Muon::Pipeline
    Muon::Recon
  PRIVATE
    $<BUILD_INTERFACE:Muon::BoostHistogram>
    $<BUILD_INTERFACE:Muon::TomlPlusPlus>
    nlohmann_json::nlohmann_json
    Threads::Threads
)

if(BUILD_TESTING)
  add_executable(muon_qc_engine_test
    tests/qc_engine_test.cc
  )
  muon_apply_compile_options(muon_qc_engine_test)
  target_compile_definitions(muon_qc_engine_test
    PRIVATE
      MUON_QC_CONFIGS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../configs/qc"
  )
  target_link_libraries(muon_qc_engine_test
    PRIVATE
      Muon::Qc
      nlohmann_json::nlohmann_json
      Threads::Threads
  )
  add_test(NAME qc.engine_test COMMAND muon_qc_engine_test)
  set_tests_properties(qc.engine_test PROPERTIES LABELS "core:FR-012")
endif()

install(TARGETS muon_core_qc
  EXPORT MuonCoreTargets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
