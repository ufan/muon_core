muon_provide_threads()
muon_provide_eigen3()
muon_provide_nlohmann_json()

add_library(muon_core_recon SHARED
  src/planar/strip_cluster_finder.cc
  src/planar/cluster_centroid_fitter.cc
  src/planar/planar_space_point_builder.cc
  src/tpc/tpc_drift_hit_builder.cc
  src/cosmic_track_aligner.cc
  src/track_quality_scorer.cc
  src/stages/track_fit_math.cc
  src/stages/space_point_merger.cc
  src/stages/trigger_event_builder.cc
  src/stages/linear_track_fitter.cc
  src/stages/ransac_weighted_track_fitter.cc
  src/stages/site_frame_transformer.cc
  src/stages/multi_source_synchronizer.cc
  src/recon_stages.cc
)
add_library(Muon::Recon ALIAS muon_core_recon)
set_target_properties(muon_core_recon PROPERTIES EXPORT_NAME Recon)

muon_apply_compile_options(muon_core_recon)

target_include_directories(muon_core_recon
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(muon_core_recon
  PUBLIC
    Muon::Edm
    Muon::Conditions
    Muon::Pipeline
  PRIVATE
    $<BUILD_INTERFACE:Muon::Eigen3>
    nlohmann_json::nlohmann_json
    Threads::Threads
)

install(TARGETS muon_core_recon
  EXPORT MuonCoreTargets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)

install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
