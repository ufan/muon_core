muon_provide_mcap()
muon_provide_zstd()
muon_provide_nlohmann_json()
muon_provide_nanoarrow()
muon_provide_threads()

option(MUON_WITH_ROOT "Enable optional ROOT RDataFrame/TTree export hook" OFF)
option(MUON_WITH_ARROW "Enable optional Apache Arrow/Parquet export hook" OFF)

if(MUON_WITH_ROOT)
  find_package(ROOT CONFIG REQUIRED COMPONENTS Core RIO Hist Tree)
endif()
if(MUON_WITH_ARROW)
  find_package(Arrow CONFIG REQUIRED)
  find_package(Parquet CONFIG REQUIRED)
endif()

add_library(muon_core_io SHARED
  src/raw_stream_framer.cc
  src/data_sources.cc
  src/mcap_io.cc
  src/edm_io.cc
  src/data_sinks.cc
  src/arrow_export.cc
  src/dataset_export.cc
)
add_library(Muon::Io ALIAS muon_core_io)
set_target_properties(muon_core_io PROPERTIES EXPORT_NAME Io)

muon_apply_compile_options(muon_core_io)

if(MUON_WITH_ROOT)
  target_compile_definitions(muon_core_io PUBLIC MUON_WITH_ROOT=1)
endif()
if(MUON_WITH_ARROW)
  target_compile_definitions(muon_core_io PUBLIC MUON_WITH_ARROW=1)
endif()
if(UNIX AND NOT APPLE AND (MUON_WITH_ROOT OR MUON_WITH_ARROW))
  set_target_properties(muon_core_io PROPERTIES INSTALL_RPATH_USE_LINK_PATH TRUE)
endif()
target_compile_definitions(muon_core_io PRIVATE MCAP_COMPRESSION_NO_LZ4=1)

target_include_directories(muon_core_io
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)

# Muon::Mcap, zstd, WireFx3, and nlohmann_json remain strictly PRIVATE behind pImpl.
target_link_libraries(muon_core_io
  PUBLIC
    Muon::Edm
    Muon::Conditions
    Muon::Pipeline
    Muon::Preprocess
    Muon::Recon
    Muon::Observables
    Muon::Calibration
    Muon::Monitoring
  PRIVATE
    Muon::Mcap
    Muon::WireFx3
    Muon::Zstd
    Muon::Nanoarrow
    nlohmann_json::nlohmann_json
    Threads::Threads
    $<$<BOOL:${MUON_WITH_ROOT}>:ROOT::Core ROOT::RIO ROOT::Hist ROOT::Tree>
    $<$<BOOL:${MUON_WITH_ARROW}>:Parquet::parquet_shared Arrow::arrow_shared>
)

install(TARGETS muon_core_io
  EXPORT MuonCoreTargets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)

install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
