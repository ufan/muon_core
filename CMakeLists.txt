cmake_minimum_required(VERSION 3.20)
project(MuonCore VERSION 0.1.0 LANGUAGES C CXX)
include(CTest)
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
option(MUON_BUILD_DAQ "Build the implemented DAQ prototype" ON)
option(MUON_BUILD_PREPROCESS "Build the implemented preprocess pipeline consumer" ON)
if(MUON_BUILD_DAQ)
  add_subdirectory(daq)
  if(MUON_BUILD_PREPROCESS)
    add_subdirectory(preprocess)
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
