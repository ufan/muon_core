muon_provide_cli11()
muon_provide_tbb()
muon_provide_nlohmann_json()
muon_provide_threads()

add_library(muon_core_preprocess SHARED
  src/raw_chunk_source.cc
  src/fx3_board_frame_decoder.cc
  src/preprocess_runner.cc
  src/hit_calibrator.cc
  src/readout/fx3/fx3_packet_framer.cc
  src/readout/fx3/adas1128_decoder.cc
  src/stages/pedestal_calib_store.cc
  src/stages/pedestal_subtractor.cc
  src/stages/common_mode_filter.cc
  src/stages/gas_gain_normalizer.cc
  src/stages/zero_suppressor.cc
  src/planar/direct_channel_mapper.cc
  src/planar/mux_strip_resolver.cc
  src/planar/hit_combiner.cc
  src/preprocess_stages.cc
)
add_library(Muon::Preprocess ALIAS muon_core_preprocess)
set_target_properties(muon_core_preprocess PROPERTIES EXPORT_NAME Preprocess)

muon_apply_compile_options(muon_core_preprocess)

target_include_directories(muon_core_preprocess
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(muon_core_preprocess
  PUBLIC
    Muon::Edm
    Muon::Conditions
    Muon::Pipeline
  PRIVATE
    Muon::WireFx3
    TBB::tbb
    nlohmann_json::nlohmann_json
    Threads::Threads
)

add_executable(muon_preprocess
  apps/muon_preprocess_main.cc
)
muon_apply_compile_options(muon_preprocess)
target_link_libraries(muon_preprocess
  PRIVATE
    Muon::Preprocess
    CLI11::CLI11
    Threads::Threads
)

if(BUILD_TESTING)
  add_executable(muon_preprocess_fx3_decoder_test
    tests/fx3_decoder_test.cc
  )
  muon_apply_compile_options(muon_preprocess_fx3_decoder_test)
  target_compile_definitions(muon_preprocess_fx3_decoder_test
    PRIVATE
      MUON_CORE_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../tests/fixtures"
  )
  target_link_libraries(muon_preprocess_fx3_decoder_test
    PRIVATE
      Muon::Preprocess
      Muon::WireFx3
  )

  add_test(NAME preprocess.fx3_decoder_test COMMAND muon_preprocess_fx3_decoder_test)
  set_tests_properties(preprocess.fx3_decoder_test PROPERTIES LABELS "core:FR-004;core:FR-011")

  add_executable(muon_preprocess_parity_test
    tests/preprocess_parity_test.cc
  )
  muon_apply_compile_options(muon_preprocess_parity_test)
  target_compile_definitions(muon_preprocess_parity_test
    PRIVATE
      MUON_CORE_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../tests/fixtures"
  )
  target_link_libraries(muon_preprocess_parity_test
    PRIVATE
      Muon::Preprocess
      nlohmann_json::nlohmann_json
      Threads::Threads
  )

  add_test(NAME preprocess.parity_test COMMAND muon_preprocess_parity_test)
  set_tests_properties(preprocess.parity_test PROPERTIES LABELS "core:FR-005;core:FR-011;core:FR-012")

  add_executable(muon_preprocess_hit_calibrator_test
    tests/hit_calibrator_test.cc
  )
  muon_apply_compile_options(muon_preprocess_hit_calibrator_test)
  target_link_libraries(muon_preprocess_hit_calibrator_test
    PRIVATE
      Muon::Preprocess
  )

  add_test(NAME preprocess.hit_calibrator_test COMMAND muon_preprocess_hit_calibrator_test)
  set_tests_properties(preprocess.hit_calibrator_test PROPERTIES LABELS "core:FR-004;core:FR-009;core:FR-011")
endif()

install(TARGETS muon_core_preprocess
  EXPORT MuonCoreTargets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
install(TARGETS muon_preprocess
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
