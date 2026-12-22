muon_provide_tbb()
muon_provide_tomlplusplus()
muon_provide_nlohmann_json()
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

target_compile_definitions(muon_core_pipeline
  PRIVATE
    MUON_CORE_CONDITIONS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../configs/conditions"
)

# oneTBB and TomlPlusPlus stay PRIVATE behind pImpl so Muon::Pipeline has clean exports.
target_link_libraries(muon_core_pipeline
  PUBLIC
    Muon::Component
    Muon::Edm
    Muon::Conditions
  PRIVATE
    TBB::tbb
    Muon::TomlPlusPlus
    nlohmann_json::nlohmann_json
    $<BUILD_INTERFACE:Muon::BoostHistogram>
    Threads::Threads
)

install(TARGETS muon_core_pipeline
  EXPORT MuonCoreTargets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)

install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
