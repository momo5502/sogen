file(GLOB_RECURSE SRC_FILES CONFIGURE_DEPENDS
  *.cpp
  *.hpp
  *.rc
)

list(SORT SRC_FILES)

add_library(backend-selection ${SRC_FILES})

if(SOGEN_ENABLE_SECCOMP)
  target_compile_definitions(backend-selection PRIVATE SOGEN_ENABLE_SECCOMP=1)
  target_link_libraries(backend-selection PRIVATE seccomp-emulator)
endif()

sogen_assign_source_group(${SRC_FILES})

target_include_directories(backend-selection INTERFACE "${CMAKE_CURRENT_LIST_DIR}")

if(SOGEN_ENABLE_UNICORN)
  target_link_libraries(backend-selection PRIVATE unicorn-emulator)
endif()

if (SOGEN_ENABLE_RUST)
  target_link_libraries(backend-selection PRIVATE
    icicle-emulator
  )
endif()

if (SOGEN_ENABLE_UMI)
  target_compile_definitions(backend-selection PRIVATE SOGEN_ENABLE_UMI=1)
  target_link_libraries(backend-selection PRIVATE umi-emulator)
endif()

if (NOT MINGW AND MSVC AND CMAKE_SIZEOF_VOID_P EQUAL 8)
  if(CMAKE_CXX_COMPILER_ARCHITECTURE_ID STREQUAL "ARM64")
    target_link_libraries(backend-selection PRIVATE whp-arm64-emulator)
  else()
    target_link_libraries(backend-selection PRIVATE whp-emulator)
  endif()
endif()

if (CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT ANDROID AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|amd64|AMD64")
  target_link_libraries(backend-selection PRIVATE
    kvm-emulator
  )
endif()

if (SOGEN_ENABLE_FEX)
  target_compile_definitions(backend-selection PRIVATE SOGEN_ENABLE_FEX=1)
  target_link_libraries(backend-selection PRIVATE
    fex-emulator
  )
endif()

if (SOGEN_ENABLE_HVF)
  target_compile_definitions(backend-selection PRIVATE SOGEN_ENABLE_HVF=1)
  if (CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64")
    target_link_libraries(backend-selection PRIVATE hvf-x86-64-emulator)
  else()
    target_link_libraries(backend-selection PRIVATE hvf-arm64-emulator)
  endif()
endif()
