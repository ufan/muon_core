cmake_minimum_required(VERSION 3.20)
project(MuonCore VERSION 0.1.0 LANGUAGES C CXX)
find_package(Git QUIET)
set(MUON_CORE_GIT_SHA "dev0000")
if(Git_FOUND)
  execute_process(
    COMMAND ${GIT_EXECUTABLE} rev-parse --short=12 HEAD
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    OUTPUT_VARIABLE _muon_core_git_sha
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET
  )
  if(_muon_core_git_sha)
    set(MUON_CORE_GIT_SHA "${_muon_core_git_sha}")
  endif()
endif()
add_compile_definitions(MUON_CORE_GIT_SHA="${MUON_CORE_GIT_SHA}")
include(CTest)
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
option(MUON_BUILD_DAQ "Build the implemented DAQ prototype" ON)
option(MUON_BUILD_PREPROCESS "Build the implemented preprocess pipeline consumer" ON)
option(MUON_BUILD_CONDITIONS "Build the conditions store and schema validator" ON)
option(MUON_BUILD_CALIBRATION "Build the pedestal calibration and threshold builder" ON)
option(MUON_BUILD_MONITORING "Build the muon::mon telemetry and muon_dqm service" ON)
if(MUON_BUILD_DAQ)
  add_subdirectory(daq)
  if(MUON_BUILD_CONDITIONS)
    add_subdirectory(conditions)
  endif()
  if(MUON_BUILD_PREPROCESS)
    add_subdirectory(preprocess)
  endif()
  if(MUON_BUILD_CALIBRATION AND MUON_BUILD_CONDITIONS AND MUON_BUILD_PREPROCESS)
    add_subdirectory(calibration)
  endif()
  if(MUON_BUILD_MONITORING AND MUON_BUILD_CONDITIONS AND MUON_BUILD_PREPROCESS)
    add_subdirectory(monitoring)
  endif()
  install(EXPORT MuonCoreTargets NAMESPACE Muon:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/MuonCore)
  configure_package_config_file(cmake/MuonCoreConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/MuonCoreConfig.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/MuonCore)
  write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/MuonCoreConfigVersion.cmake
    VERSION ${PROJECT_VERSION} COMPATIBILITY ExactVersion)
  install(FILES ${CMAKE_CURRENT_BINARY_DIR}/MuonCoreConfig.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/MuonCoreConfigVersion.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/MuonCore)
  if(BUILD_TESTING)
    add_test(NAME core.package_consumer COMMAND ${CMAKE_COMMAND}
      -DCORE_BINARY_DIR=${CMAKE_BINARY_DIR} -DTEST_CONFIG=$<CONFIG>
      -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/package_consumer.cmake)
    set_tests_properties(core.package_consumer PROPERTIES LABELS "WS-004")
  endif()
endif()
