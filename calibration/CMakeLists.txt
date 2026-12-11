muon_provide_cli11()
muon_provide_nlohmann_json()
muon_provide_threads()

add_library(muon_core_calibration SHARED
  src/pedestal_fitter.cc
  src/baseline_extractor.cc
  src/threshold_builder.cc
  src/alignment_calibrator.cc
  src/layer_parameter_tuner.cc
  src/auto_recalibrator.cc
  src/stages/pedestal_calibrator.cc
  src/calibration_stages.cc
)
add_library(Muon::Calibration ALIAS muon_core_calibration)
set_target_properties(muon_core_calibration PROPERTIES EXPORT_NAME Calibration)

muon_apply_compile_options(muon_core_calibration)

target_include_directories(muon_core_calibration
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(muon_core_calibration
  PUBLIC
    Muon::Edm
    Muon::Conditions
    Muon::Pipeline
    Muon::Preprocess
    Muon::Recon
    Muon::Qc
  PRIVATE
    Muon::WireFx3
    nlohmann_json::nlohmann_json
    Threads::Threads
)

add_executable(muon_calib
  apps/muon_calib_main.cc
)
muon_apply_compile_options(muon_calib)
target_compile_definitions(muon_calib
  PRIVATE
    MUON_DEFAULT_CONTRACTS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../contracts"
    MUON_DEFAULT_TOPOLOGIES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../configs/topologies"
)
target_link_libraries(muon_calib
  PRIVATE
    Muon::Calibration
    CLI11::CLI11
    nlohmann_json::nlohmann_json
    Threads::Threads
)

if(BUILD_TESTING)
  add_executable(muon_calibration_test
    tests/calibration_test.cc
  )
  muon_apply_compile_options(muon_calibration_test)
  target_compile_definitions(muon_calibration_test
    PRIVATE
      MUON_CONTRACTS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../contracts"
      MUON_LEGACY_SHENTIE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../../legacy/config/shentie"
      MUON_CORE_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../tests/fixtures"
  )
  target_link_libraries(muon_calibration_test
    PRIVATE
      Muon::Calibration
      Muon::WireFx3
      nlohmann_json::nlohmann_json
      Threads::Threads
  )

  add_test(NAME calibration.pedestal_test COMMAND muon_calibration_test)
  set_tests_properties(calibration.pedestal_test PROPERTIES LABELS "core:FR-003;core:FR-004;core:FR-009")
endif()

install(TARGETS muon_core_calibration
  EXPORT MuonCoreTargets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
install(TARGETS muon_calib
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
