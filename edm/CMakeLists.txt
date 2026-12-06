muon_provide_threads()

add_library(muon_core_edm SHARED
  src/time.cc
  src/sha256.cc
  src/column_schema.cc
  src/batch_frame.cc
)
add_library(Muon::Edm ALIAS muon_core_edm)
set_target_properties(muon_core_edm PROPERTIES EXPORT_NAME Edm)

muon_apply_compile_options(muon_core_edm)

target_include_directories(muon_core_edm
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)

target_link_libraries(muon_core_edm
  PRIVATE
    Muon::WireFx3
    Threads::Threads
)

install(TARGETS muon_core_edm
  EXPORT MuonCoreTargets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)

install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

if(BUILD_TESTING)
  add_executable(muon_edm_test
    tests/edm_test.cc
  )
  muon_apply_compile_options(muon_edm_test)
  target_link_libraries(muon_edm_test PRIVATE Muon::Edm Catch2::Catch2WithMain)
  add_test(NAME edm.test COMMAND muon_edm_test)
  set_tests_properties(edm.test PROPERTIES LABELS "core:ADR-001")
endif()
