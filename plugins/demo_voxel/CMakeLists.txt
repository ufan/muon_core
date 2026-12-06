add_library(muon_demo_voxel_plugin SHARED
  src/demo_voxel_plugin.cc
)
set_target_properties(muon_demo_voxel_plugin PROPERTIES
  OUTPUT_NAME muon_demo_voxel_plugin
)

muon_apply_compile_options(muon_demo_voxel_plugin)

target_link_libraries(muon_demo_voxel_plugin
  PRIVATE
    Muon::Edm
    Muon::Conditions
    Muon::Pipeline
)

install(TARGETS muon_demo_voxel_plugin
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
