add_subdirectory(umi-bridge)

file(GLOB_RECURSE SRC_FILES CONFIGURE_DEPENDS
  *.cpp
  *.hpp
  *.rc
)

list(SORT SRC_FILES)

if(SOGEN_BUILD_STATIC)
  add_library(umi-emulator STATIC ${SRC_FILES})
else()
  add_library(umi-emulator SHARED ${SRC_FILES})
endif()

target_include_directories(umi-emulator INTERFACE "${CMAKE_CURRENT_LIST_DIR}")

target_link_libraries(umi-emulator PUBLIC emulator)
target_link_libraries(umi-emulator PRIVATE emulator-common umi-bridge)

sogen_strip_target(umi-emulator)
