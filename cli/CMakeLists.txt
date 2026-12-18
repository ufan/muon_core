muon_provide_cli11()
muon_provide_nlohmann_json()
muon_provide_boost_histogram()
muon_provide_nanoarrow()
muon_provide_threads()

add_executable(muon-pipe
  src/muon_pipe_main.cc
  src/calib_commands.cc
)
muon_apply_compile_options(muon-pipe)
target_compile_definitions(muon-pipe
  PRIVATE
    MUON_DEFAULT_CONTRACTS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../contracts"
    MUON_DEFAULT_TOPOLOGIES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../configs/topologies"
    MUON_DEFAULT_QC_CONFIGS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../configs/qc"
)

target_link_libraries(muon-pipe
  PRIVATE
    Muon::Core
    CLI11::CLI11
    nlohmann_json::nlohmann_json
    $<BUILD_INTERFACE:Muon::BoostHistogram>
    Muon::Nanoarrow
    Threads::Threads
)

install(TARGETS muon-pipe
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
