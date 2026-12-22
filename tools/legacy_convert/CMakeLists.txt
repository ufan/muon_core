muon_provide_cli11()
muon_provide_nlohmann_json()
muon_provide_tomlplusplus()
muon_provide_threads()

add_library(muon_legacy_convert_lib STATIC
  legacy_converter.cc
)
muon_apply_compile_options(muon_legacy_convert_lib PEDANTIC)
target_include_directories(muon_legacy_convert_lib
  PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
)
target_link_libraries(muon_legacy_convert_lib
  PUBLIC
    Muon::Edm
    nlohmann_json::nlohmann_json
  PRIVATE
    Muon::TomlPlusPlus
    Threads::Threads
)

add_executable(muon-legacy-convert
  muon_legacy_convert_main.cc
)
muon_apply_compile_options(muon-legacy-convert PEDANTIC)
target_link_libraries(muon-legacy-convert
  PRIVATE
    muon_legacy_convert_lib
    CLI11::CLI11
    nlohmann_json::nlohmann_json
    Threads::Threads
)

install(TARGETS muon-legacy-convert
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
