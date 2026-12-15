file(GLOB_RECURSE SRC_FILES CONFIGURE_DEPENDS
  *.cpp
  *.hpp
)
list(SORT SRC_FILES)

add_library(platform-shared STATIC ${SRC_FILES})
sogen_assign_source_group(${SRC_FILES})
target_include_directories(platform-shared PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")

target_link_libraries(platform-shared PRIVATE
  gdb-stub
)

sogen_strip_target(platform-shared)
