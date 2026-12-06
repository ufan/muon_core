muon_provide_threads()

add_library(muon_core_recon SHARED
  src/recon_stages.cc
)
add_library(Muon::Recon ALIAS muon_core_recon)
set_target_properties(muon_core_recon PROPERTIES EXPORT_NAME Recon)

muon_apply_compile_options(muon_core_recon)

target_include_directories(muon_core_recon
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)

target_link_libraries(muon_core_recon
  PUBLIC
    Muon::Edm
    Muon::Conditions
    Muon::Pipeline
  PRIVATE
    Threads::Threads
)

install(TARGETS muon_core_recon
  EXPORT MuonCoreTargets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)

install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
