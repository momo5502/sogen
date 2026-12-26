cmake_minimum_required(VERSION 3.26.4)

##########################################

option(SOGEN_ENABLE_AVX2 "Enable AVX2 support" ON)
option(SOGEN_ENABLE_SANITIZER "Enable sanitizer" OFF)
option(SOGEN_ENABLE_FUZZING "Build the host-side handler fuzzers (libFuzzer); instruments all code with coverage. Pair with SOGEN_ENABLE_SANITIZER=On. Requires clang." OFF)
option(SOGEN_ENABLE_CLANG_TIDY "Enable clang-tidy checks" OFF)
option(SOGEN_BUILD_GUEST_SAMPLES_ONLY "Configure only the Windows guest test samples" OFF)
option(SOGEN_ENABLE_LTO "Enable interprocedural optimization (LTO/IPO)" OFF)
option(SOGEN_ENABLE_RUST_CODE "Enable code parts written in rust" ON)
option(SOGEN_ENABLE_UMI_BACKEND "Build the umi backend where it can run (x86-64 Windows, MSVC, Rust)" ON)
option(SOGEN_ENABLE_SYMBOLS "Enable PDB and MAP symbol support" ON)
option(SOGEN_ENABLE_REFLECTION "Enable reflection using the reflect library" ON)
option(SOGEN_ENABLE_SCCACHE "Cache compilations with sccache when it is installed" ON)
option(SOGEN_ENABLE_SDL3 "Enable SDL3 host UI and audio backends" ON)
option(SOGEN_ENABLE_AAUDIO "Enable Android AAudio backend" ON)
# When ON, a system-installed SDL3 (find_package, e.g. libsdl3-dev on Ubuntu 25.04+,
# Homebrew, vcpkg) is used if present, falling back to the vendored deps/SDL submodule.
# Set OFF to always build the pinned submodule.
option(SOGEN_USE_SYSTEM_SDL3 "Prefer a system-installed SDL3 over the vendored deps/SDL submodule" ON)
option(SOGEN_EMSCRIPTEN_MEMORY64 "Enable memory 64 support for emscripten builds" OFF)
option(SOGEN_EMSCRIPTEN_SUPPORT_NODEJS "Enable Node.js filesystem for emscripten compilation" OFF)

set(SOGEN_REFLECTION_LEVEL "0" CACHE STRING "Reflection level for the build")

##########################################

set(CMAKE_DISABLE_IN_SOURCE_BUILD ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# The project has no C++20 modules, but CMake+Ninja+Clang auto-enable module dependency scanning
# once CMAKE_CXX_STANDARD is 20 regardless. Some toolchains (e.g. the Android NDK's bundled clang)
# don't ship a matching clang-scan-deps binary, so find_program silently resolves the scan command
# to *-NOTFOUND and every scanned translation unit fails to build.
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "iOS")
  set(CMAKE_OSX_DEPLOYMENT_TARGET 11.0)
endif()

# Prevent unicorn from generating universal binaries on macOS
# It doesn't support it, even if it thinks it does...
set(ENV{ARCHFLAGS} "nope")

##########################################

project(sogen LANGUAGES C CXX)

set(SOGEN_SECCOMP_SUPPORTED OFF)
if(CMAKE_SYSTEM_NAME MATCHES "^(Linux|Android)$" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
  set(SOGEN_SECCOMP_SUPPORTED ON)
endif()
option(SOGEN_ENABLE_SECCOMP "Enable the ARM64 Linux/Android seccomp backend" ${SOGEN_SECCOMP_SUPPORTED})
if(SOGEN_ENABLE_SECCOMP)
  if(NOT SOGEN_SECCOMP_SUPPORTED)
    message(FATAL_ERROR "The seccomp backend requires an ARM64 Linux or Android host")
  endif()
  enable_language(ASM)
endif()

enable_testing()

include(cmake/reflection-check.cmake)
sogen_check_reflection_support()

message(STATUS "Reflection level is set to: ${SOGEN_REFLECTION_LEVEL}")
add_compile_definitions(SOGEN_REFLECTION_LEVEL=${SOGEN_REFLECTION_LEVEL})

if(SOGEN_ENABLE_REFLECTION)
  add_compile_definitions(SOGEN_ENABLE_REFLECTION=1)
endif()

##########################################

# FEX-Emu backend (x86/x86-64 -> AArch64). FEX only JITs to ARM64, so the backend is restricted to
# ARM64 hosts. See docs/fex-backend.md, including its security/address-space model - FEX shares the
# guest and host address space, unlike this project's other backends.
# FEX is vendored as a submodule (deps/FEX, pointed at github.com/JackTYM/FEX, a fork with Darwin
# portability patches) and built in-tree. It requires Clang, an ARM64 host, and a supported POSIX
# platform. Enabled automatically when those hold and the submodule is checked out.
if((CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64|ARM64") AND (CMAKE_CXX_COMPILER_ID MATCHES "Clang")
   AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/deps/FEX/CMakeLists.txt"
   AND CMAKE_SYSTEM_NAME MATCHES "^(Linux|Darwin|Android|iOS)$")
  set(SOGEN_ENABLE_FEX ON)
  message(STATUS "FEX backend: enabled (ARM64 ${CMAKE_SYSTEM_NAME} + Clang, deps/FEX present)")
else()
  set(SOGEN_ENABLE_FEX OFF)
endif()

# Hypervisor.framework backends: ARM64 guests on Apple Silicon Macs, x86-64 guests on Intel Macs.
if(CMAKE_SYSTEM_NAME STREQUAL "Darwin" AND CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64|x86_64")
  set(SOGEN_ENABLE_HVF ON)
else()
  set(SOGEN_ENABLE_HVF OFF)
endif()

##########################################

if(PROJECT_IS_TOP_LEVEL)
  set(SOGEN_IS_SUBPROJECT OFF)
else()
  set(SOGEN_IS_SUBPROJECT ON)
endif()

##########################################

if(SKBUILD OR CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
  set(SOGEN_BUILD_STATIC_DEFAULT ON)
else()
  set(SOGEN_BUILD_STATIC_DEFAULT ${SOGEN_IS_SUBPROJECT})
endif()
option(SOGEN_BUILD_STATIC "Build sogen as static libraries for embedding (e.g., IDA plugins)" ${SOGEN_BUILD_STATIC_DEFAULT})
option(SOGEN_DISABLE_NANOBIND_LEAK_WARNINGS "Disable nanobind leak warnings in the Python module" OFF)
if(SOGEN_IS_SUBPROJECT OR SKBUILD)
  set(SOGEN_BUILD_TOOLS_DEFAULT OFF)
else()
  set(SOGEN_BUILD_TOOLS_DEFAULT ON)
endif()
if(SKBUILD)
  set(SOGEN_ENABLE_PYTHON_BINDINGS_DEFAULT ON)
else()
  set(SOGEN_ENABLE_PYTHON_BINDINGS_DEFAULT OFF)
endif()
option(SOGEN_BUILD_TOOLS "Build Sogen standalone tools (analyzer, debugger, fuzzer, etc.)" ${SOGEN_BUILD_TOOLS_DEFAULT})
option(SOGEN_ENABLE_PYTHON_BINDINGS "Configure nanobind-based Python bindings" ${SOGEN_ENABLE_PYTHON_BINDINGS_DEFAULT})

##########################################

set_property(GLOBAL PROPERTY USE_FOLDERS ON)

##########################################

include(cmake/utils.cmake)
include(cmake/compiler-env.cmake)

##########################################

sogen_enable_sccache()
sogen_set_new_artifact_directory()

if(SOGEN_BUILD_GUEST_SAMPLES_ONLY)
  if(NOT WIN32)
    message(FATAL_ERROR "Windows guest samples need a Windows toolchain")
  endif()
  sogen_add_subdirectory_and_get_targets("src/samples" SAMPLE_TARGETS)
  sogen_targets_set_warnings_as_errors(${SAMPLE_TARGETS})
  return()
endif()

##########################################

# The Steam bridge generator (in src/) runs under the interpreter find_package(Python3) resolves, and it
# needs the libclang module. Resolve the active interpreter on PATH -- the one `python -m pip install
# libclang` targets -- instead of the highest version CMake can discover (LOCATION) and prefer PATH over
# registered installs (REGISTRY LAST), so the pip target and the generator are the same Python. Must be set
# before any subdirectory: a dependency below resolves Python3 first and would otherwise cache it.
if(NOT DEFINED Python3_FIND_STRATEGY)
  set(Python3_FIND_STRATEGY LOCATION)
endif()
if(WIN32 AND NOT DEFINED Python3_FIND_REGISTRY)
  set(Python3_FIND_REGISTRY LAST)
endif()

sogen_add_subdirectory_and_get_targets("deps" EXTERNAL_TARGETS)
sogen_add_subdirectory_and_get_targets("src" OWN_TARGETS)

##########################################

sogen_targets_set_folder("dependencies" ${EXTERNAL_TARGETS})

sogen_targets_exclude_from_all(${EXTERNAL_TARGETS})
# Mbed TLS sets warning flags in its own CMAKE_C_FLAGS.
sogen_targets_disable_warnings(${EXTERNAL_TARGETS} EXCEPT
  sogen_mbedcrypto sogen_mbedx509 sogen_mbedtls sogen_everest sogen_p256m)

sogen_targets_expose_includes(${OWN_TARGETS})

if(SOGEN_ENABLE_PYTHON_BINDINGS)
  foreach(_nanobind_target
    nanobind
    nanobind-static
    nanobind-abi3
    nanobind-ft
    nanobind-abi3-ft
  )
    if(TARGET ${_nanobind_target})
      sogen_target_disable_warnings(${_nanobind_target})
      sogen_target_skip_clang_tidy(${_nanobind_target})
    endif()
  endforeach()
endif()

sogen_targets_set_warnings_as_errors(${OWN_TARGETS})
sogen_targets_enable_clang_tidy(${OWN_TARGETS})
