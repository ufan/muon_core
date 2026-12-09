add_library(muon_track_fit_2d_plugin SHARED
  src/track_fit_2d_plugin.cc
)
set_target_properties(muon_track_fit_2d_plugin PROPERTIES
  OUTPUT_NAME muon_track_fit_2d_plugin
)

muon_apply_compile_options(muon_track_fit_2d_plugin)

target_link_libraries(muon_track_fit_2d_plugin
  PRIVATE
    Muon::Edm
    Muon::Conditions
    Muon::Pipeline
    Muon::Recon
)

install(TARGETS muon_track_fit_2d_plugin
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
