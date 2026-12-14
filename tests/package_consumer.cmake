# WS-004: install into relocated DESTDIR and build an external hardware-free R&D fusion app
# using find_package(MuonCore REQUIRED), rejecting unsupported components and zero build leaks
# and zero ZMQ/Protobuf/libusb/libhv linkage.

function(run)
  execute_process(COMMAND ${ARGV} RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
  if(NOT rc EQUAL 0)
    message(FATAL_ERROR "${ARGV} failed (${rc}):\n${out}\n${err}")
  endif()
endfunction()

set(area "${CORE_BINARY_DIR}/package-test")
file(REMOVE_RECURSE "${area}")
run("${CMAKE_COMMAND}" --install "${CORE_BINARY_DIR}" --prefix "${area}/original")
file(RENAME "${area}/original" "${area}/relocated")
file(MAKE_DIRECTORY "${area}/consumer")

file(WRITE "${area}/consumer/main.cc" [=[
#include <iostream>
#include "muon/component/component_registry.hh"
#include "muon/edm/batch_frame.hh"
#include "muon/edm/column_schema.hh"
#include "muon/pipeline/pipeline_compiler.hh"
#include "muon/pipeline/stage_registry.hh"
#include "muon/preprocess/preprocess_stages.hh"
#include "muon/recon/recon_stages.hh"
#include "muon/io/data_sources.hh"

#if defined(JSONCONS_JSON_HPP) || defined(TOML_HPP) || defined(NLOHMANN_JSON_VERSION_MAJOR)
#error "Public MuonCore headers leaked internal jsoncons/toml/nlohmann_json headers!"
#endif

int main() {
  muon::edm::RegisterBuiltinEdmColumns();
  muon::preprocess::RegisterPreprocessStages();
  muon::recon::RegisterReconStages();
  if (!muon::pipeline::StageRegistry::Instance().HasStage("LinearTrackFitter")) {
    std::cerr << "Missing LinearTrackFitter\n";
    return 1;
  }
  muon::edm::BatchSchema schema;
  std::string err;
  auto s = schema.DeclareColumn("tracks", "muon.edm.Track", "consumer", &err);
  return (s == muon::edm::kInvalidSlotId) ? 1 : 0;
}
]=])

file(WRITE "${area}/consumer/CMakeLists.txt" [=[
cmake_minimum_required(VERSION 3.20)
project(rnd_fusion_consumer LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
find_package(MuonCore REQUIRED COMPONENTS Component Edm Conditions Pipeline Preprocess Recon Io Core)
if(NOT TARGET TBB::tbb)
  message(FATAL_ERROR "WS-004: TBB::tbb target missing after find_package(MuonCore)")
endif()
if(NOT TARGET Muon::WireFx3)
  message(FATAL_ERROR "WS-004: Muon::WireFx3 target missing after find_package(MuonCore)")
endif()
if(NOT TARGET SQLite3::SQLite3 AND NOT TARGET SQLite::SQLite3)
  message(FATAL_ERROR "WS-004: SQLite3 target missing after find_package(MuonCore)")
endif()
if(NOT TARGET zstd::libzstd_shared AND NOT TARGET zstd::libzstd_static AND NOT TARGET PkgConfig::MUON_ZSTD)
  message(FATAL_ERROR "WS-004: zstd target missing after find_package(MuonCore)")
endif()
add_executable(rnd_fusion_consumer main.cc)
target_link_libraries(rnd_fusion_consumer PRIVATE Muon::Core)
enable_testing()
add_test(NAME run COMMAND rnd_fusion_consumer)
]=])

set(_extra_prefix "${area}/relocated")
if(DEFINED MUON_CONTRACTS_ROOT AND NOT "${MUON_CONTRACTS_ROOT}" STREQUAL "")
  list(APPEND _extra_prefix "${MUON_CONTRACTS_ROOT}")
endif()
string(REPLACE ";" "\\;" _prefix_arg "${_extra_prefix}")

set(_cfg_args
  -S "${area}/consumer"
  -B "${area}/build"
  "-DCMAKE_PREFIX_PATH=${_extra_prefix}"
)
if(DEFINED MUON_CONTRACTS_DIR_HINT AND NOT "${MUON_CONTRACTS_DIR_HINT}" STREQUAL "")
  list(APPEND _cfg_args "-DMuonContracts_DIR=${MUON_CONTRACTS_DIR_HINT}")
endif()

run("${CMAKE_COMMAND}" ${_cfg_args})
run("${CMAKE_COMMAND}" --build "${area}/build")
run("${CMAKE_CTEST_COMMAND}" --test-dir "${area}/build" --output-on-failure --no-tests=error)

# Verify zero forbidden hardware/network shared library dependencies on installed consumer & libs!
execute_process(COMMAND ldd "${area}/build/rnd_fusion_consumer" OUTPUT_VARIABLE ldd_out ERROR_QUIET)
foreach(forbidden libzmq libprotobuf libusb libhv)
  if(ldd_out MATCHES "${forbidden}")
    message(FATAL_ERROR "WS-004 purity violation: '${forbidden}' linked into consumer:\n${ldd_out}")
  endif()
endforeach()

# Reject unknown component discovery cleanly.
file(WRITE "${area}/consumer/CMakeLists.txt" [=[
cmake_minimum_required(VERSION 3.20)
project(unavailable LANGUAGES CXX)
find_package(MuonCore REQUIRED COMPONENTS UnknownDaqHardware)
]=])
set(_missing_args
  -S "${area}/consumer"
  -B "${area}/missing"
  "-DCMAKE_PREFIX_PATH=${_extra_prefix}"
)
if(DEFINED MUON_CONTRACTS_DIR_HINT AND NOT "${MUON_CONTRACTS_DIR_HINT}" STREQUAL "")
  list(APPEND _missing_args "-DMuonContracts_DIR=${MUON_CONTRACTS_DIR_HINT}")
endif()
execute_process(
  COMMAND "${CMAKE_COMMAND}" ${_missing_args}
  RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err
)
if(rc EQUAL 0 OR NOT "${out}${err}" MATCHES "Unavailable MuonCore component: UnknownDaqHardware")
  message(FATAL_ERROR "Missing component was not correctly rejected: ${out}${err}")
endif()

# Verify no build directory leaked into installed export files.
file(GLOB_RECURSE exports "${area}/relocated/*Targets*.cmake")
foreach(export IN LISTS exports)
  file(READ "${export}" content)
  string(FIND "${content}" "${CORE_BINARY_DIR}" leak)
  if(NOT leak EQUAL -1)
    message(FATAL_ERROR "Build directory leaked into ${export}")
  endif()
endforeach()
