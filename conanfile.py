# Managed by lilim — rewritten by `lilim add`, `lilim remove` and `lilim sync`.
# Installed automatically when CMake configures (cmake/conan_provider.cmake).
from conan import ConanFile

class JsonEncoderCppRecipe(ConanFile):
    settings = "os", "compiler", "build_type", "arch"
    generators = "CMakeConfigDeps"

    def requirements(self):
        self.requires("nlohmann_json/3.12.0", force=True)
        self.requires("simdjson/5.5.0", force=True)
        self.requires("zstd/1.6.0", force=True)
        self.requires("libdeflate/1.27", force=True)

    def build_requirements(self):
        self.test_requires("catch2/3.16.1")
