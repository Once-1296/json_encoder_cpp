cmake_minimum_required(VERSION 3.25)

project(json_encoder_cpp
    VERSION 0.1.0
    DESCRIPTION "encode json into binary for fast reads"
    LANGUAGES CXX)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
include(cmake/lilim-begin.cmake)   # managed by lilim: C++ standard, warnings, dependencies

add_library(json_encoder_cpp SHARED
    src/chunk.cpp
    src/encoder.cpp
    src/segment.cpp
    src/tables.cpp
    src/util.cpp)
add_library(json_encoder_cpp::json_encoder_cpp ALIAS json_encoder_cpp)

# simdjson On-Demand picks its SIMD kernel at *compile* time: without -march it
# falls back to the scalar "fallback" kernel. Turn this off for portable binaries.
option(JSON_ENCODER_CPP_NATIVE "Build with -march=native (On-Demand SIMD kernels)" ON)
if(JSON_ENCODER_CPP_NATIVE AND NOT MSVC)
    target_compile_options(json_encoder_cpp PRIVATE -march=native)
endif()
target_include_directories(json_encoder_cpp PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(json_encoder_cpp PUBLIC ${LILIM_DEPENDENCIES})
target_compile_features(json_encoder_cpp PUBLIC cxx_std_${LILIM_CXX_STANDARD})
set_target_properties(json_encoder_cpp PROPERTIES
    VERSION ${PROJECT_VERSION}
    SOVERSION ${PROJECT_VERSION_MAJOR}
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON)
lilim_set_warnings(json_encoder_cpp)

# JSON_ENCODER_CPP_EXPORT for symbols of the library (needed for shared builds)
include(GenerateExportHeader)
generate_export_header(json_encoder_cpp
    BASE_NAME json_encoder_cpp
    EXPORT_FILE_NAME ${CMAKE_CURRENT_BINARY_DIR}/include/json_encoder_cpp/export.hpp)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/include/json_encoder_cpp/export.hpp
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/json_encoder_cpp)

# Install + package config: find_package(json_encoder_cpp) works for consumers
install(TARGETS json_encoder_cpp EXPORT json_encoder_cppTargets
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(EXPORT json_encoder_cppTargets
    NAMESPACE json_encoder_cpp::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/json_encoder_cpp)
configure_package_config_file(cmake/Config.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/json_encoder_cppConfig.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/json_encoder_cpp)
write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/json_encoder_cppConfigVersion.cmake
    COMPATIBILITY SameMajorVersion)
install(FILES
    ${CMAKE_CURRENT_BINARY_DIR}/json_encoder_cppConfig.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/json_encoder_cppConfigVersion.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/json_encoder_cpp)

# The pipeline's encoder (same CLI as orchestrator_py/polyglot/pyencoder.py)
add_executable(json_encoder_cli apps/json_encoder_cli.cpp)
target_link_libraries(json_encoder_cli PRIVATE json_encoder_cpp::json_encoder_cpp)
lilim_set_warnings(json_encoder_cli)

# Example program using the library
add_executable(json_encoder_cpp-example examples/main.cpp)
target_link_libraries(json_encoder_cpp-example PRIVATE json_encoder_cpp::json_encoder_cpp)

include(cmake/lilim-end.cmake)     # managed by lilim: tests, benchmarks, docs, packaging
