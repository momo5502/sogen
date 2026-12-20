file(GLOB_RECURSE SRC_FILES CONFIGURE_DEPENDS
  *.cpp
  *.hpp
  *.rc
)

list(SORT SRC_FILES)

if(SOGEN_ENABLE_SDL3 AND SOGEN_USE_SYSTEM_SDL3 AND NOT EMSCRIPTEN AND NOT ANDROID AND NOT TARGET SDL3::SDL3)
  find_package(SDL3 CONFIG REQUIRED)
endif()

if(NOT SOGEN_ENABLE_SDL3 OR NOT TARGET SDL3::SDL3)
  list(REMOVE_ITEM SRC_FILES "${CMAKE_CURRENT_LIST_DIR}/ui_backends/sdl_ui_backend.cpp")
  list(REMOVE_ITEM SRC_FILES "${CMAKE_CURRENT_LIST_DIR}/audio_backends/sdl_audio_backend.cpp")
  if(SOGEN_ENABLE_SDL3 AND NOT EMSCRIPTEN AND NOT ANDROID)
    message(FATAL_ERROR "The SDL3 submodule (deps/SDL) is required for the host UI backend on this platform")
  endif()
endif()

if(NOT ANDROID OR NOT SOGEN_ENABLE_AAUDIO)
  list(REMOVE_ITEM SRC_FILES "${CMAKE_CURRENT_LIST_DIR}/audio_backends/aaudio_audio_backend.cpp")
endif()

if(NOT CMAKE_SYSTEM_NAME MATCHES "^(Linux|Android)$")
  list(REMOVE_ITEM SRC_FILES
    "${CMAKE_CURRENT_LIST_DIR}/filesystem/document_broker.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/filesystem/document_broker.hpp"
  )
endif()

add_library(windows-emulator ${SRC_FILES})

sogen_assign_source_group(${SRC_FILES})

# These exceed the COFF section limit in Debug builds without the large-object format.
if(MSVC)
  set_source_files_properties(devices/vulkan_host.cpp process_context.cpp windows_emulator.cpp PROPERTIES COMPILE_OPTIONS /bigobj)
elseif(MINGW)
  set_source_files_properties(devices/vulkan_host.cpp process_context.cpp windows_emulator.cpp PROPERTIES COMPILE_OPTIONS -Wa,-mbig-obj)
endif()

if(NOT SOGEN_ENABLE_CLANG_TIDY)
  target_precompile_headers(windows-emulator PRIVATE std_include.hpp)
endif()

target_link_libraries(windows-emulator PUBLIC emulator minidump process-manager)
target_link_libraries(windows-emulator PRIVATE Freetype::Freetype gpu-bridge-protocol vulkan-headers steam-bridge-protocol sogen_mbedtls sogen-version)
target_link_libraries(windows-emulator PRIVATE ${CMAKE_DL_LIBS})
if(WIN32)
  target_link_libraries(windows-emulator PRIVATE crypt32)
endif()
if(ANDROID AND SOGEN_ENABLE_AAUDIO)
  target_link_libraries(windows-emulator PRIVATE aaudio)
  target_compile_definitions(windows-emulator PRIVATE SOGEN_HAS_AAUDIO=1)
endif()

# When the Steamworks SDK was provided, link the real Steam host backend (owns the SDK headers + the
# real steamclient64.dll connection behind a clean C ABI) and let the device use it.
if(TARGET steam-host-backend)
  target_link_libraries(windows-emulator PRIVATE steam-host-backend)
  target_compile_definitions(windows-emulator PRIVATE SOGEN_STEAM_REAL_BACKEND=1)
endif()

if(SOGEN_ENABLE_SDL3 AND TARGET SDL3::SDL3)
  target_link_libraries(windows-emulator PRIVATE SDL3::SDL3)
  target_compile_definitions(windows-emulator PRIVATE SOGEN_HAS_SDL3=1)
endif()

target_include_directories(windows-emulator INTERFACE "${CMAKE_CURRENT_LIST_DIR}")

sogen_strip_target(windows-emulator)
