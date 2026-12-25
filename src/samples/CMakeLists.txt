sogen_get_all_targets(EXISTING_TARGETS)

##########################################

if(NOT SOGEN_BUILD_GUEST_SAMPLES_ONLY)
  add_subdirectory(bad-sample)
  if(WIN32 AND CMAKE_SIZEOF_VOID_P EQUAL 4)
    add_subdirectory(wow64-test-sample)
  endif()
  add_subdirectory(vulkan-shim)
  add_subdirectory(vulkan-shim-test)
  add_subdirectory(vulkan-snapshot-test)
  add_subdirectory(steam-shim)
endif()
add_subdirectory(test-sample)
# Python wheels run the x86-64 hook guest on every host.
if(NOT SOGEN_BUILD_GUEST_SAMPLES_ONLY OR CMAKE_CXX_COMPILER_ARCHITECTURE_ID STREQUAL "x64")
  add_subdirectory(hook-sample)
endif()
if(MSVC AND CMAKE_CXX_COMPILER_ARCHITECTURE_ID STREQUAL "ARM64")
  add_subdirectory(arm64-hello-world)
endif()

##########################################

sogen_get_all_targets(ALL_TARGETS)
sogen_list_difference("${ALL_TARGETS}" "${EXISTING_TARGETS}" SAMPLE_TARGETS)
sogen_targets_remove_compile_options("${SAMPLE_TARGETS}" /arch:AVX2 -mavx2)
