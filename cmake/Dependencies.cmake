# Managed by lilim — rewritten by `lilim add`, `lilim remove` and `lilim sync`.
# Packages come from Conan (conanfile.py, installed during configure by cmake/conan_provider.cmake).

find_package(nlohmann_json CONFIG REQUIRED)
find_package(simdjson CONFIG REQUIRED)
find_package(zstd CONFIG REQUIRED)
find_package(libdeflate CONFIG REQUIRED)

# Libraries linked by the project's targets.
set(LILIM_DEPENDENCIES nlohmann_json::nlohmann_json simdjson::simdjson zstd::libzstd_static libdeflate::libdeflate_static)

if(BUILD_TESTING)
    find_package(Catch2 CONFIG REQUIRED)
    set(LILIM_TEST_DEPENDENCIES Catch2::Catch2WithMain)
endif()
