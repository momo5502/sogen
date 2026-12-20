if(SOGEN_ENABLE_SECCOMP)
  add_subdirectory(seccomp-emulator)
endif()

if(SOGEN_ENABLE_UNICORN)
  add_subdirectory(unicorn-emulator)
endif()

if (SOGEN_ENABLE_RUST)
  add_subdirectory(icicle-emulator)
endif()

if (SOGEN_ENABLE_UMI)
  add_subdirectory(umi-emulator)
endif()

if (NOT MINGW AND MSVC AND CMAKE_SIZEOF_VOID_P EQUAL 8)
  if(CMAKE_CXX_COMPILER_ARCHITECTURE_ID STREQUAL "ARM64")
    add_subdirectory(whp-arm64-emulator)
  else()
    add_subdirectory(whp-emulator)
  endif()
endif()

if (CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT ANDROID AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|amd64|AMD64")
  add_subdirectory(kvm-emulator)
endif()

# SOGEN_ENABLE_FEX is resolved at the top level (ARM64 Linux/Darwin/Android/iOS + Clang + FEXCore available).
if (SOGEN_ENABLE_FEX)
  add_subdirectory(fex-emulator)
endif()

if (SOGEN_ENABLE_HVF)
  if (CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64")
    add_subdirectory(hvf-x86-64-emulator)
  else()
    add_subdirectory(hvf-arm64-emulator)
  endif()
endif()
