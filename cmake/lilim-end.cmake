# Managed by lilim — rewritten by `lilim add`, `lilim remove` and `lilim sync`.
# Included by CMakeLists.txt after the project's targets.
if(BUILD_TESTING)
    add_subdirectory(${PROJECT_SOURCE_DIR}/tests ${PROJECT_BINARY_DIR}/tests)
endif()
