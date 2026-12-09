add_library(muon_clustering_plugins SHARED
  src/clustering_plugins.cc
)
set_target_properties(muon_clustering_plugins PROPERTIES
  OUTPUT_NAME muon_clustering_plugins
)

muon_apply_compile_options(muon_clustering_plugins)

target_link_libraries(muon_clustering_plugins
  PRIVATE
    Muon::Edm
    Muon::Conditions
    Muon::Pipeline
)

install(TARGETS muon_clustering_plugins
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
