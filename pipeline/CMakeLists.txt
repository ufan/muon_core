muon_provide_tbb()
muon_provide_tomlplusplus()
muon_provide_boost_histogram()
muon_provide_threads()

add_library(muon_core_pipeline SHARED
  src/stage_registry.cc
  src/node_metrics.cc
  src/node_tap.cc
  src/pipeline_compiler.cc
)
add_library(Muon::Pipeline ALIAS muon_core_pipeline)
set_target_properties(muon_core_pipeline PROPERTIES EXPORT_NAME Pipeline)

muon_apply_compile_options(muon_core_pipeline)

target_include_directories(muon_core_pipeline
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)

# oneTBB, TomlPlusPlus, and dlopen stay PRIVATE behind pImpl so Muon::Pipeline has clean exports.
target_link_libraries(muon_core_pipeline
  PUBLIC
    Muon::Edm
    Muon::Conditions
  PRIVATE
    TBB::tbb
    Muon::TomlPlusPlus
    $<BUILD_INTERFACE:Muon::BoostHistogram>
    ${CMAKE_DL_LIBS}
    Threads::Threads
)

install(TARGETS muon_core_pipeline
  EXPORT MuonCoreTargets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)

install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
