add_library(muon_mva_recon_plugin SHARED
  src/mva_recon_plugin.cc
)
set_target_properties(muon_mva_recon_plugin PROPERTIES
  OUTPUT_NAME muon_mva_recon_plugin
)

muon_apply_compile_options(muon_mva_recon_plugin)

target_link_libraries(muon_mva_recon_plugin
  PRIVATE
    Muon::Edm
    Muon::Conditions
    Muon::Pipeline
    Muon::Recon
)

install(TARGETS muon_mva_recon_plugin
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
