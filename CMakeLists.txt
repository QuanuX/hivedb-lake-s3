# Copyright (c) 2026 QuanuX
# SPDX-License-Identifier: AGPL-3.0-only
cmake_minimum_required(VERSION 3.31)
project(HiveDBLakeS3 VERSION 0.2.0 LANGUAGES C CXX)
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
if(MSVC)
    set(CMAKE_CXX_STANDARD 20)
else()
    set(CMAKE_CXX_STANDARD 26)
endif()
set(CMAKE_CXX_STANDARD_REQUIRED YES)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
if(NOT UNIX)
    message(FATAL_ERROR "HiveDBLakeS3 requires POSIX")
endif()
find_package(HiveDBLake 0.2.0 EXACT CONFIG REQUIRED)

get_target_property(defs HiveDB::hivedb INTERFACE_COMPILE_DEFINITIONS)
set(reader_only OFF)
if("HIVEDB_READER_ONLY=1" IN_LIST defs)
    set(reader_only ON)
endif()
if(DEFINED HIVEDB_READER_ONLY AND ((HIVEDB_READER_ONLY AND NOT reader_only)
                                  OR (reader_only AND NOT HIVEDB_READER_ONLY)))
    message(FATAL_ERROR "Selected HiveDB core mode conflicts with HIVEDB_READER_ONLY")
endif()

# Copyright (c) 2026 QuanuX
# SPDX-License-Identifier: AGPL-3.0-only
find_package(Threads REQUIRED)
find_package(CURL 8.5 REQUIRED)
find_package(OpenSSL 3 REQUIRED COMPONENTS Crypto)
find_package(LibXml2 REQUIRED)
add_library(hivedb_lake_s3 STATIC plugins/lake_s3.cpp plugins/s3_http.cpp)
add_library(HiveDB::lake_s3 ALIAS hivedb_lake_s3)
set_target_properties(hivedb_lake_s3 PROPERTIES EXPORT_NAME lake_s3 POSITION_INDEPENDENT_CODE ON)
target_include_directories(hivedb_lake_s3 PRIVATE third_party/blake3)
target_link_libraries(hivedb_lake_s3 PUBLIC HiveDB::lake
    PRIVATE Threads::Threads CURL::libcurl OpenSSL::Crypto LibXml2::LibXml2)

add_executable(hive-lake-s3 tools/lake_s3.cpp)
target_link_libraries(hive-lake-s3 PRIVATE HiveDB::lake_s3)
set_target_properties(hive-lake-s3 PROPERTIES INSTALL_RPATH_USE_LINK_PATH TRUE)
if(APPLE)
    set_property(TARGET hive-lake-s3 APPEND PROPERTY INSTALL_RPATH "@loader_path/../${CMAKE_INSTALL_LIBDIR}")
endif()

install(TARGETS hivedb_lake_s3 EXPORT HiveDBLakeS3Targets ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}")
install(TARGETS hive-lake-s3 RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
install(FILES plugins/include/hivedb/lake_s3.hpp DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/hivedb")

# The local service fixture is a separate executable. The exported library
# and installed CLI always use the production HTTPS transport.
option(HIVEDB_S3_BUILD_LOOPBACK_TEST "Build the non-installed S3 loopback fixture CLI" OFF)
if(HIVEDB_S3_BUILD_LOOPBACK_TEST)
    add_library(hivedb_lake_s3_loopback STATIC plugins/lake_s3.cpp plugins/s3_http.cpp)
    target_compile_definitions(hivedb_lake_s3_loopback PRIVATE HIVEDB_S3_LOOPBACK_TEST_ONLY)
    target_include_directories(hivedb_lake_s3_loopback PUBLIC plugins/include PRIVATE third_party/blake3)
    target_link_libraries(hivedb_lake_s3_loopback PUBLIC HiveDB::lake
        PRIVATE Threads::Threads CURL::libcurl OpenSSL::Crypto LibXml2::LibXml2)
    add_executable(hive-lake-s3-loopback tools/lake_s3.cpp)
    target_link_libraries(hive-lake-s3-loopback PRIVATE hivedb_lake_s3_loopback)
    set_target_properties(hive-lake-s3-loopback PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/loopback" OUTPUT_NAME hive-lake-s3)
    enable_testing()
    add_executable(loopback-policy tests/loopback.cpp)
    target_link_libraries(loopback-policy PRIVATE hivedb_lake_s3_loopback)
    add_test(NAME s3_loopback_policy COMMAND loopback-policy)
endif()

target_include_directories(hivedb_lake_s3 PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/plugins/include>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")

set(package_dir "${CMAKE_INSTALL_LIBDIR}/cmake/${PROJECT_NAME}")
install(EXPORT ${PROJECT_NAME}Targets NAMESPACE HiveDB:: DESTINATION "${package_dir}")
configure_package_config_file(Config.cmake.in
    "${CMAKE_CURRENT_BINARY_DIR}/${PROJECT_NAME}Config.cmake" INSTALL_DESTINATION "${package_dir}")
write_basic_package_version_file("${CMAKE_CURRENT_BINARY_DIR}/${PROJECT_NAME}ConfigVersion.cmake"
    COMPATIBILITY ExactVersion)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/${PROJECT_NAME}Config.cmake"
              "${CMAKE_CURRENT_BINARY_DIR}/${PROJECT_NAME}ConfigVersion.cmake" DESTINATION "${package_dir}")
install(FILES LICENSE NOTICE DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/${PROJECT_NAME}")
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/blake3/LICENSE_A2")
    install(DIRECTORY third_party/blake3 DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/${PROJECT_NAME}"
        FILES_MATCHING PATTERN "LICENSE*")
endif()
