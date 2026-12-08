include(ExternalProject)

set(UMI_EXTERNAL_PROJECT_DIR "${CMAKE_BINARY_DIR}/external/umi")
set(UMI_BUILD_DIR "${CMAKE_BINARY_DIR}/cargo/umi")
set(UMI_ARTIFACT_DIR "${UMI_BUILD_DIR}/$<IF:$<CONFIG:Debug>,debug,release>")
if(MSVC)
  set(UMI_RUST_LIB ${UMI_ARTIFACT_DIR}/umi_bridge.lib)
else()
  set(UMI_RUST_LIB ${UMI_ARTIFACT_DIR}/libumi_bridge.a)
endif()

ExternalProject_Add(
    umi-rust-project
    PREFIX ${UMI_EXTERNAL_PROJECT_DIR}
    SOURCE_DIR ${CMAKE_CURRENT_LIST_DIR}
    BINARY_DIR ${CMAKE_CURRENT_LIST_DIR}
    CONFIGURE_COMMAND ""
    BUILD_COMMAND ${CMAKE_COMMAND}
        -DCARGO_TARGET_DIR=${UMI_BUILD_DIR}
        -DCARGO_MANIFEST_DIR=${CMAKE_CURRENT_LIST_DIR}
        -DCARGO_PROFILE=$<IF:$<CONFIG:Debug>,dev,release>
        -DCARGO_COMPONENT=umi
        -P ${PROJECT_SOURCE_DIR}/cmake/cargo_build_with_retry.cmake
    INSTALL_COMMAND ""
    USES_TERMINAL_CONFIGURE 1
    USES_TERMINAL_BUILD 1
    BUILD_ALWAYS 1
    BUILD_BYPRODUCTS ${UMI_RUST_LIB}
)

add_library(umi-bridge INTERFACE)
add_dependencies(umi-bridge umi-rust-project)
target_link_libraries(umi-bridge INTERFACE ${UMI_RUST_LIB})

if(MSVC)
  target_link_libraries(umi-bridge INTERFACE ntdll.lib Userenv.lib ws2_32.lib Bcrypt.lib)
else()
  target_link_libraries(umi-bridge INTERFACE pthread dl m)
endif()
