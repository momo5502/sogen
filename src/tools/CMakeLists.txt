if(WIN32)
  add_subdirectory(activation-context-dump)
endif()

if(CMAKE_SIZEOF_VOID_P EQUAL 8)
  add_subdirectory(sandbox)
endif()
