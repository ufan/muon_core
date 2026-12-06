muon_provide_cli11()
muon_provide_nlohmann_json()
muon_provide_threads()

add_executable(muon-pipe
  src/muon_pipe_main.cc
)
muon_apply_compile_options(muon-pipe)

target_link_libraries(muon-pipe
  PRIVATE
    Muon::Core
    CLI11::CLI11
    nlohmann_json::nlohmann_json
    Threads::Threads
)

install(TARGETS muon-pipe
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
