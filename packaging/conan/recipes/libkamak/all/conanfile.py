import os

from conan import ConanFile
from conan.tools.cmake import CMake, CMakeDeps, CMakeToolchain, cmake_layout
from conan.tools.files import copy, get, rm, rmdir

required_conan_version = ">=2.0.9"


class LibkamakConan(ConanFile):
    name = "libkamak"
    description = "C library for Model Context Protocol (MCP) servers and clients"
    license = "Apache-2.0 AND BSD-2-Clause"
    url = "https://github.com/conan-io/conan-center-index"
    homepage = "https://github.com/aoreshkov/libkamak"
    topics = ("mcp", "model-context-protocol", "json-rpc")
    package_type = "library"
    settings = "os", "arch", "compiler", "build_type"
    options = {
        "shared": [True, False],
        "fPIC": [True, False],
        "with_libcurl": [True, False],
    }
    default_options = {
        "shared": False,
        "fPIC": True,
        "with_libcurl": True,
    }
    implements = ["auto_shared_fpic"]
    languages = "C"

    def layout(self):
        cmake_layout(self, src_folder="src")

    def requirements(self):
        self.requires("yyjson/0.13.0")
        if self.options.with_libcurl:
            self.requires("libcurl/[>=7.78 <9]")

    def build_requirements(self):
        self.tool_requires("cmake/[>=3.25 <4]")

    def source(self):
        get(self, **self.conan_data["sources"][self.version], strip_root=True)

    def generate(self):
        tc = CMakeToolchain(self)
        tc.cache_variables["KAMAK_WITH_CURL"] = "ON" if self.options.with_libcurl else "OFF"
        tc.cache_variables["KAMAK_USE_SYSTEM_YYJSON"] = True
        tc.cache_variables["KAMAK_BUILD_TESTS"] = False
        tc.cache_variables["KAMAK_BUILD_EXAMPLES"] = False
        # The yyjson check compiles against the targets of CMakeDeps, which are empty
        # in any other configuration.
        tc.cache_variables["CMAKE_TRY_COMPILE_CONFIGURATION"] = str(self.settings.build_type)
        tc.generate()
        CMakeDeps(self).generate()

    def build(self):
        cmake = CMake(self)
        cmake.configure()
        cmake.build()

    def package(self):
        licenses = os.path.join(self.package_folder, "licenses")
        copy(self, "LICENSE", self.source_folder, licenses)
        copy(self, "NOTICE", self.source_folder, licenses)
        # Monocypher is built into the library, with its symbols renamed to kamak__crypto_*.
        copy(self, "LICENCE.md", os.path.join(self.source_folder, "third_party", "monocypher"),
             os.path.join(licenses, "monocypher"))
        cmake = CMake(self)
        cmake.install()
        rmdir(self, os.path.join(self.package_folder, "lib", "cmake"))
        rmdir(self, os.path.join(self.package_folder, "lib", "pkgconfig"))
        rmdir(self, os.path.join(self.package_folder, "share"))
        rm(self, "*.pdb", self.package_folder, recursive=True)

    def package_info(self):
        self.cpp_info.libs = ["kamak"]
        self.cpp_info.set_property("cmake_file_name", "kamak")
        self.cpp_info.set_property("cmake_target_name", "kamak::kamak")
        self.cpp_info.set_property("pkg_config_name", "kamak")
        if self.settings.os == "Windows":
            self.cpp_info.system_libs = ["bcrypt", "ws2_32", "shell32", "ole32"]
        elif self.settings.os in ["Linux", "FreeBSD"]:
            self.cpp_info.system_libs = ["m", "pthread"]
