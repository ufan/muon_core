muon_provide_jsoncons()
muon_provide_tomlplusplus()
muon_provide_threads()

add_library(muon_core_component SHARED
  src/param_schema_validator.cc
  src/component_plugin_loader.cc
)
add_library(Muon::Component ALIAS muon_core_component)
set_target_properties(muon_core_component PROPERTIES
  EXPORT_NAME Component
)

muon_apply_compile_options(muon_core_component)

target_include_directories(muon_core_component
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)

# Keep Jsoncons, TomlPlusPlus, and dlopen strictly PRIVATE so Muon::Component headers remain pure C++17.
target_link_libraries(muon_core_component
  PRIVATE
    $<BUILD_INTERFACE:Muon::Jsoncons>
    Muon::TomlPlusPlus
    ${CMAKE_DL_LIBS}
    Threads::Threads
)

install(TARGETS muon_core_component
  EXPORT MuonCoreTargets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)

install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

if(BUILD_TESTING)
  add_library(muon_component_good_plugin SHARED
    tests/good_component_plugin.cc
  )
  muon_apply_compile_options(muon_component_good_plugin)
  target_link_libraries(muon_component_good_plugin PRIVATE Muon::Component)

  add_library(muon_component_bad_abi_plugin SHARED
    tests/bad_abi_component_plugin.cc
  )
  muon_apply_compile_options(muon_component_bad_abi_plugin)
  target_link_libraries(muon_component_bad_abi_plugin PRIVATE Muon::Component)

  add_executable(muon_core_component_test
    tests/component_registry_test.cc
  )
  muon_apply_compile_options(muon_core_component_test)
  target_compile_definitions(muon_core_component_test
    PRIVATE
      MUON_GOOD_COMPONENT_PLUGIN_PATH="$<TARGET_FILE:muon_component_good_plugin>"
      MUON_BAD_ABI_COMPONENT_PLUGIN_PATH="$<TARGET_FILE:muon_component_bad_abi_plugin>"
  )
  target_link_libraries(muon_core_component_test
    PRIVATE
      Muon::Component
      Catch2::Catch2WithMain
  )
  add_test(NAME core.component_registry_test
    COMMAND muon_core_component_test
  )
  set_tests_properties(core.component_registry_test PROPERTIES LABELS "core:component")
endif()
