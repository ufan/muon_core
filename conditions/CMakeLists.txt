cmake_minimum_required(VERSION 3.20)
project(muon_conditions LANGUAGES CXX)
include(CTest)
include(GNUInstallDirs)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(SQLite3 REQUIRED)
find_package(zstd REQUIRED)
find_package(nlohmann_json REQUIRED)
find_package(Threads REQUIRED)

if(TARGET SQLite3::SQLite3)
  set(MUON_SQLITE3_TARGET SQLite3::SQLite3)
else()
  set(MUON_SQLITE3_TARGET SQLite::SQLite3)
endif()

# Private internal static wrapper compiling vendored SQLiteCpp against system SQLite3.
# Headers stay strictly BUILD_INTERFACE so WS-004 package installs never leak third_party/ paths.
add_library(muon_sqlitecpp_static STATIC
  ../third_party/sqlitecpp/src/Backup.cpp
  ../third_party/sqlitecpp/src/Column.cpp
  ../third_party/sqlitecpp/src/Database.cpp
  ../third_party/sqlitecpp/src/Exception.cpp
  ../third_party/sqlitecpp/src/Savepoint.cpp
  ../third_party/sqlitecpp/src/Statement.cpp
  ../third_party/sqlitecpp/src/Transaction.cpp
)
target_compile_features(muon_sqlitecpp_static PUBLIC cxx_std_17)
target_compile_definitions(muon_sqlitecpp_static
  PUBLIC
    $<BUILD_INTERFACE:SQLITECPP_DISABLE_STD_FILESYSTEM>
)
target_include_directories(muon_sqlitecpp_static
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../third_party/sqlitecpp/include>
)
target_link_libraries(muon_sqlitecpp_static
  PUBLIC
    ${MUON_SQLITE3_TARGET}
)

add_library(muon_conditions_core STATIC
  src/schema_validator.cc
  src/tabular_csv.cc
  src/campaign_config.cc
  src/channel_map.cc
  src/conditions_store.cc
)
add_library(Muon::Conditions ALIAS muon_conditions_core)
set_target_properties(muon_conditions_core PROPERTIES EXPORT_NAME Conditions)
target_compile_features(muon_conditions_core PUBLIC cxx_std_17)
target_compile_options(muon_conditions_core
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
)
target_include_directories(muon_conditions_core
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)
target_include_directories(muon_conditions_core
  SYSTEM PRIVATE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../third_party/jsoncons/include>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../third_party/rapidcsv>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../third_party/tomlplusplus>
)
target_link_libraries(muon_conditions_core
  PUBLIC
    muon_daq_core
  PRIVATE
    muon_sqlitecpp_static
    ${MUON_SQLITE3_TARGET}
    zstd::libzstd_shared
    nlohmann_json::nlohmann_json
    Threads::Threads
)

if(BUILD_TESTING)
  add_executable(muon_conditions_store_test
    tests/conditions_store_test.cc
  )
  target_compile_options(muon_conditions_store_test
    PRIVATE
      -Wall
      -Wextra
      -Wpedantic
  )
  target_compile_definitions(muon_conditions_store_test
    PRIVATE
      MUON_CONTRACTS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../contracts"
      MUON_LEGACY_SHENTIE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../../legacy/config/shentie"
  )
  target_link_libraries(muon_conditions_store_test
    PRIVATE
      muon_conditions_core
      nlohmann_json::nlohmann_json
      Threads::Threads
  )

  add_test(NAME conditions.store_test COMMAND muon_conditions_store_test)
  set_tests_properties(conditions.store_test PROPERTIES LABELS "daq:FR-004;daq:FR-009")
endif()

install(TARGETS muon_conditions_core muon_sqlitecpp_static
  EXPORT MuonCoreTargets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
install(FILES
  include/muon/conditions/schema_validator.hh
  include/muon/conditions/tabular_csv.hh
  include/muon/conditions/campaign_config.hh
  include/muon/conditions/channel_map.hh
  include/muon/conditions/conditions_store.hh
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/muon/conditions
)
