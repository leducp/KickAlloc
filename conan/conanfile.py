from conan import ConanFile


class KickallocDev(ConanFile):
    """Local development conanfile -- installs dependencies based on build options.

    Mirrors the options in CMakeLists.txt; pass them via -o when calling
    `conan install`.
    """
    settings = "os", "compiler", "build_type", "arch"

    options = {
        "unit_tests": [True, False],
        "benchmarks": [True, False],
    }
    default_options = {
        "unit_tests": False,
        "benchmarks": False,
    }

    generators = "CMakeDeps", "CMakeToolchain"

    def requirements(self):
        if self.options.unit_tests:
            self.requires("gtest/1.15.0")
        if self.options.benchmarks:
            self.requires("benchmark/1.9.1")

    def configure(self):
        if self.options.unit_tests:
            self.options["gtest"].build_gmock = True
