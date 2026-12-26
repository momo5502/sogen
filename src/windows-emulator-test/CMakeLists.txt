file(GLOB_RECURSE SRC_FILES CONFIGURE_DEPENDS
  *.cpp
  *.hpp
  *.rc
)

list(SORT SRC_FILES)
list(REMOVE_ITEM SRC_FILES
  "${CMAKE_CURRENT_SOURCE_DIR}/windows_architecture_test.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/arm64_backend_test.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/x86_64_backend_test.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/fex_hvf_spike_test.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/kvm_exception_context_test.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/wow64_emulation_test.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/whp_guest_page_slabs_test.cpp"
)

add_executable(wow64-emulation-test wow64_emulation_test.cpp)
target_link_libraries(wow64-emulation-test PRIVATE windows-emulator backend-selection gtest gtest_main)
add_test(NAME wow64-emulation-test COMMAND wow64-emulation-test)
set_tests_properties(wow64-emulation-test PROPERTIES TIMEOUT 60)
sogen_targets_set_folder("tests" wow64-emulation-test)
sogen_enable_hypervisor_entitlement(wow64-emulation-test)

if(TARGET whp-emulator)
  add_executable(whp-guest-page-slabs-test whp_guest_page_slabs_test.cpp)
  target_include_directories(whp-guest-page-slabs-test PRIVATE "${PROJECT_SOURCE_DIR}/src/backends/whp-emulator")
  target_link_libraries(whp-guest-page-slabs-test PRIVATE gtest gtest_main)
  add_test(NAME whp-guest-page-slabs-test COMMAND whp-guest-page-slabs-test)
  set_tests_properties(whp-guest-page-slabs-test PROPERTIES TIMEOUT 30)
  sogen_targets_set_folder("tests" whp-guest-page-slabs-test)
endif()

if(TARGET kvm-emulator)
  add_executable(kvm-exception-context-test kvm_exception_context_test.cpp)
  target_include_directories(kvm-exception-context-test PRIVATE "${PROJECT_SOURCE_DIR}/src/backends/kvm-emulator")
  target_link_libraries(kvm-exception-context-test PRIVATE gtest gtest_main)
  add_test(NAME kvm-exception-context-test COMMAND kvm-exception-context-test)
  set_tests_properties(kvm-exception-context-test PROPERTIES TIMEOUT 30)
  sogen_targets_set_folder("tests" kvm-exception-context-test)
endif()

if(SOGEN_ENABLE_FEX AND SOGEN_ENABLE_HVF)
  add_executable(fex-hvf-spike-test fex_hvf_spike_test.cpp)
  target_link_libraries(fex-hvf-spike-test PRIVATE windows-emulator hvf-arm64-emulator fexcore gtest gtest_main)
  add_dependencies(fex-hvf-spike-test fex_external)
  add_test(NAME fex-hvf-spike-test COMMAND fex-hvf-spike-test)
  set_tests_properties(fex-hvf-spike-test PROPERTIES TIMEOUT 30)
  sogen_targets_set_folder("tests" fex-hvf-spike-test)
  sogen_enable_hypervisor_entitlement(fex-hvf-spike-test)
  sogen_target_skip_clang_tidy(fex-hvf-spike-test)
endif()

add_executable(x86-64-backend-test x86_64_backend_test.cpp)
target_link_libraries(x86-64-backend-test PRIVATE windows-emulator backend-selection gtest gtest_main)
add_test(NAME x86-64-backend-test COMMAND x86-64-backend-test)
set_tests_properties(x86-64-backend-test PROPERTIES TIMEOUT 30)
sogen_targets_set_folder("tests" x86-64-backend-test)
sogen_enable_hypervisor_entitlement(x86-64-backend-test)
sogen_target_skip_clang_tidy(x86-64-backend-test)

add_executable(arm64-backend-test arm64_backend_test.cpp)
target_link_libraries(arm64-backend-test PRIVATE windows-emulator backend-selection gtest gtest_main)
add_test(NAME arm64-backend-test COMMAND arm64-backend-test)
set_tests_properties(arm64-backend-test PROPERTIES TIMEOUT 30)
sogen_targets_set_folder("tests" arm64-backend-test)
sogen_enable_hypervisor_entitlement(arm64-backend-test)
sogen_target_skip_clang_tidy(arm64-backend-test)

add_executable(windows-architecture-test windows_architecture_test.cpp)
target_link_libraries(windows-architecture-test PRIVATE windows-emulator backend-selection gtest gtest_main)
if(WIN32 AND CMAKE_SIZEOF_VOID_P EQUAL 8 AND NOT MINGW)
  if(MSVC AND CMAKE_CXX_COMPILER_ARCHITECTURE_ID STREQUAL "ARM64")
    set(NATIVE_TEST_SAMPLE arm64-hello-world)
  else()
    set(NATIVE_TEST_SAMPLE test-sample)
  endif()
  add_dependencies(windows-architecture-test ${NATIVE_TEST_SAMPLE})
  target_compile_definitions(windows-architecture-test PRIVATE
    SOGEN_NATIVE_SAMPLE_PATH="$<TARGET_FILE:${NATIVE_TEST_SAMPLE}>")
endif()
add_test(NAME windows-architecture-test COMMAND windows-architecture-test)
set_tests_properties(windows-architecture-test PROPERTIES TIMEOUT 30)
sogen_targets_set_folder("tests" windows-architecture-test)
sogen_enable_hypervisor_entitlement(windows-architecture-test)
sogen_target_skip_clang_tidy(windows-architecture-test)

add_executable(windows-emulator-test ${SRC_FILES})

sogen_assign_source_group(${SRC_FILES})

target_link_libraries(windows-emulator-test PRIVATE
  gtest
  gtest_main
  flatbuffers
  windows-emulator
  windows-gdb-stub
  backend-selection
  gpu-bridge-protocol
  vulkan-bridge-marshal
  debugger
  sogen-version
)

if (SOGEN_ENABLE_FEX)
  target_compile_definitions(windows-emulator-test PRIVATE SOGEN_ENABLE_FEX=1)
  target_link_libraries(windows-emulator-test PRIVATE fex-emulator)
endif()

if(SOGEN_ENABLE_SECCOMP)
  target_compile_definitions(windows-emulator-test PRIVATE SOGEN_ENABLE_SECCOMP=1)
endif()

if(EMSCRIPTEN)
  target_link_options(windows-emulator-test PRIVATE -sASYNCIFY_EXPORTS=main -sASYNCIFY_STACK_SIZE=65536)
endif()

if(WIN32 AND CMAKE_SIZEOF_VOID_P EQUAL 8)
  add_dependencies(windows-emulator-test test-sample)
endif()

if(MSVC AND CMAKE_CXX_COMPILER_ARCHITECTURE_ID STREQUAL "ARM64")
  # ARM64 hosts have no x86-64 backend, so LTCG proves the code after x86-64 emulator creation unreachable.
  target_compile_options(windows-emulator-test PRIVATE /wd4702)
endif()

add_test(NAME windows-emulator-test
         COMMAND "${PYTHON3_EXE}" "${PROJECT_SOURCE_DIR}/deps/gtest-parallel/gtest_parallel.py" ./windows-emulator-test
         WORKING_DIRECTORY "$<TARGET_FILE_DIR:windows-emulator-test>")

sogen_targets_set_folder("tests" windows-emulator-test)

sogen_strip_target(windows-emulator-test)
sogen_enable_hypervisor_entitlement(windows-emulator-test)
sogen_target_skip_clang_tidy(windows-emulator-test)

if(SOGEN_ENABLE_CLANG_TIDY)
  set_property(TARGET windows-emulator-test PROPERTY EXCLUDE_FROM_ALL ON)
endif()

# CMake supplies this PCH-only flag on most Clang toolchains, but not AppleClang
# or clang++ targeting the MSVC ABI. The clang-cl frontend already enables it.
if(NOT CMAKE_CXX_COMPILE_OPTIONS_INSTANTIATE_TEMPLATES_PCH
   AND CMAKE_CXX_COMPILER_ID MATCHES "^(Clang|AppleClang)$"
   AND CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "GNU")
  check_cxx_compiler_flag("-fpch-instantiate-templates" SOGEN_CLANG_PCH_INSTANTIATION_SUPPORTED)
  if(SOGEN_CLANG_PCH_INSTANTIATION_SUPPORTED)
    set(CMAKE_CXX_COMPILE_OPTIONS_INSTANTIATE_TEMPLATES_PCH "-fpch-instantiate-templates")
  endif()
endif()

target_precompile_headers(windows-emulator-test PRIVATE std_include.hpp)
