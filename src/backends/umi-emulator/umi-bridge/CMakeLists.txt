include(ExternalProject)

set(UMI_BUILD_DIR ${CMAKE_CURRENT_BINARY_DIR}/cargo-build)
set(UMI_ARTIFACT_DIR ${UMI_BUILD_DIR}/$<IF:$<CONFIG:Debug>,debug,release>)
set(UMI_RUST_LIB ${UMI_ARTIFACT_DIR}/umi_bridge.lib)

ExternalProject_Add(
    umi-rust-project
    PREFIX ${CMAKE_CURRENT_BINARY_DIR}
    SOURCE_DIR ${CMAKE_CURRENT_LIST_DIR}
    BINARY_DIR ${CMAKE_CURRENT_LIST_DIR}
    CONFIGURE_COMMAND ""
    BUILD_COMMAND ${CMAKE_COMMAND}
        -DCARGO_TARGET_DIR=${UMI_BUILD_DIR}
        -DCARGO_MANIFEST_DIR=${CMAKE_CURRENT_LIST_DIR}
        -DCARGO_PROFILE=$<IF:$<CONFIG:Debug>,dev,release>
        -DCARGO_COMPONENT=umi
        -P ${CMAKE_CURRENT_LIST_DIR}/../../icicle-emulator/icicle-bridge/cargo_build_with_retry.cmake
    INSTALL_COMMAND ""
    USES_TERMINAL_CONFIGURE 1
    USES_TERMINAL_BUILD 1
    BUILD_ALWAYS 1
    BUILD_BYPRODUCTS ${UMI_RUST_LIB}
)

add_library(umi-bridge INTERFACE)
add_dependencies(umi-bridge umi-rust-project)
target_link_libraries(umi-bridge INTERFACE ${UMI_RUST_LIB} ntdll.lib Userenv.lib ws2_32.lib Bcrypt.lib)
