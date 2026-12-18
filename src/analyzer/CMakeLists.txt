add_executable(analyzer main.cpp)

if(WIN)
  target_sources(analyzer PRIVATE resource.rc)
endif()

sogen_assign_source_group(main.cpp)

target_link_libraries(analyzer PRIVATE windows-analyzer linux-analyzer macos-analyzer)

set_property(GLOBAL PROPERTY VS_STARTUP_PROJECT analyzer)

sogen_strip_target(analyzer)
set(SOGEN_FEX_TSO_PROFILE "" CACHE FILEPATH "macOS provisioning profile for an analyzer with hardware TSO")
if(SOGEN_FEX_TSO_PROFILE)
  if(NOT CMAKE_SYSTEM_NAME STREQUAL "Darwin" OR NOT SOGEN_ENABLE_FEX)
    message(FATAL_ERROR "SOGEN_FEX_TSO_PROFILE requires an Apple Silicon macOS build with FEX")
  endif()
  set(SOGEN_FEX_TSO_APP_ID "" CACHE STRING "Full application identifier authorized by the profile (prefix.bundle-id)")
  set(SOGEN_FEX_TSO_SIGN_IDENTITY "" CACHE STRING "Code-signing identity authorized by the profile")
  if(NOT SOGEN_FEX_TSO_APP_ID MATCHES "^[A-Za-z0-9]+\\.([A-Za-z0-9-]+(\\.[A-Za-z0-9-]+)+)$"
     OR NOT SOGEN_FEX_TSO_SIGN_IDENTITY OR SOGEN_FEX_TSO_SIGN_IDENTITY STREQUAL "-"
     OR NOT EXISTS "${SOGEN_FEX_TSO_PROFILE}" OR IS_DIRECTORY "${SOGEN_FEX_TSO_PROFILE}")
    message(FATAL_ERROR "Set SOGEN_FEX_TSO_APP_ID, a non-ad-hoc SOGEN_FEX_TSO_SIGN_IDENTITY, and a valid SOGEN_FEX_TSO_PROFILE path")
  endif()
  set_target_properties(analyzer PROPERTIES MACOSX_BUNDLE TRUE MACOSX_BUNDLE_GUI_IDENTIFIER "${CMAKE_MATCH_1}")
  set_property(TARGET analyzer APPEND PROPERTY BUILD_RPATH "@loader_path/../../..")
  set(entitlements "${CMAKE_CURRENT_BINARY_DIR}/fex-tso.entitlements")
  configure_file(fex-tso.entitlements.in "${entitlements}" @ONLY)
  set_property(TARGET analyzer APPEND PROPERTY LINK_DEPENDS "${entitlements}" "${SOGEN_FEX_TSO_PROFILE}")
  add_custom_command(TARGET analyzer POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E copy "${SOGEN_FEX_TSO_PROFILE}" "$<TARGET_BUNDLE_CONTENT_DIR:analyzer>/embedded.provisionprofile"
    COMMAND codesign --force --sign "${SOGEN_FEX_TSO_SIGN_IDENTITY}" --entitlements "${entitlements}" "$<TARGET_BUNDLE_DIR:analyzer>"
    COMMENT "Signing the provisioned analyzer bundle"
    VERBATIM
  )
else()
  sogen_enable_hypervisor_entitlement(analyzer)
endif()

add_test(NAME analyzer-test
         COMMAND "${PYTHON3_EXE}" "${CMAKE_CURRENT_LIST_DIR}/../windows-analyzer/test.py"
         WORKING_DIRECTORY "$<TARGET_FILE_DIR:analyzer>")
