find_package(Python 3.10 REQUIRED COMPONENTS Interpreter Development.Module OPTIONAL_COMPONENTS Development.SABIModule)

if(NOT TARGET Python::Module)
  add_library(Python::Module INTERFACE IMPORTED)
  if(TARGET Python::SABIModule)
    set_property(TARGET Python::Module PROPERTY INTERFACE_LINK_LIBRARIES Python::SABIModule)
  elseif(TARGET Python::Python)
    set_property(TARGET Python::Module PROPERTY INTERFACE_LINK_LIBRARIES Python::Python)
  endif()
endif()

file(GLOB_RECURSE SRC_FILES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/*.cpp")

if(SKBUILD)
  nanobind_add_module(sogen NB_SUPPRESS_WARNINGS BACKEND_MODULE nanobind_backend ${SRC_FILES})
else()
  nanobind_add_module(sogen NB_SUPPRESS_WARNINGS ${SRC_FILES})
endif()

if(SOGEN_DISABLE_NANOBIND_LEAK_WARNINGS)
  target_compile_definitions(sogen PRIVATE SOGEN_DISABLE_NANOBIND_LEAK_WARNINGS=1)
endif()

target_link_libraries(sogen PRIVATE windows-emulator linux-emulator disassembler backend-selection)

target_compile_features(sogen PRIVATE cxx_std_20)
if(MSVC)
  target_compile_options(sogen PRIVATE /wd4714)
  if(TARGET nanobind-static)
    target_compile_options(nanobind-static PRIVATE /wd4714)
  endif()
  # nanobind adds /MP unconditionally; it only has an effect under MSBuild and clang-tidy rejects it as unused.
  if(NOT CMAKE_GENERATOR MATCHES "Visual Studio")
    sogen_target_remove_compile_options(sogen /MP)
  endif()
elseif(UNIX AND NOT APPLE)
  # Override the global -z defs / --no-undefined for the Python extension.
  target_link_options(sogen PRIVATE -Wl,-z,undefs)
  # A static build is one ELF image carrying its own C++ runtime, which must not stand in for
  # another extension's in the same process, so it exports only the entry point. Shared builds keep
  # their exports: EMULATOR_INTERFACE types share their RTTI across the backend libraries.
  if(SOGEN_BUILD_STATIC)
    set(SOGEN_PYTHON_EXPORTS "${CMAKE_CURRENT_SOURCE_DIR}/sogen.def")
    target_link_options(sogen PRIVATE -Wl,--exclude-libs,ALL "-Wl,--version-script=${SOGEN_PYTHON_EXPORTS}")
    set_property(TARGET sogen APPEND PROPERTY LINK_DEPENDS "${SOGEN_PYTHON_EXPORTS}")
  endif()
endif()

# stubgen appends the module name to OUTPUT_PATH for recursive extension-module stubs,
# so OUTPUT_PATH sogen would put them in sogen/sogen.
nanobind_add_stub(
  sogen_stub
  MODULE sogen
  RECURSIVE
  OUTPUT_PATH stubs
  OUTPUT
    stubs/sogen/__init__.pyi
    stubs/sogen/arm64.pyi
    stubs/sogen/linux.pyi
    stubs/sogen/windows.pyi
  MARKER_FILE py.typed
  PATTERN_FILE "${CMAKE_CURRENT_SOURCE_DIR}/stub-patterns.nb"
  PYTHON_PATH $<TARGET_FILE_DIR:sogen>
  DEPENDS sogen
)

if(SKBUILD)
  set(SOGEN_PYTHON_INSTALL_DESTINATION "${SKBUILD_PLATLIB_DIR}")
else()
  set(SOGEN_PYTHON_INSTALL_DESTINATION ".")
endif()

install(TARGETS sogen LIBRARY DESTINATION "${SOGEN_PYTHON_INSTALL_DESTINATION}" RUNTIME DESTINATION "${SOGEN_PYTHON_INSTALL_DESTINATION}")
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/py.typed" DESTINATION "${SOGEN_PYTHON_INSTALL_DESTINATION}/sogen")
# The stub directory has no __init__.py, so the extension module next to it still wins on import.
install(DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/stubs/sogen" DESTINATION "${SOGEN_PYTHON_INSTALL_DESTINATION}" FILES_MATCHING PATTERN "*.pyi")

# fexcore (see deps/CMakeLists.txt) is built by an ExternalProject and never becomes a normal
# install()-able CMake target of its own; sogen only ever links it in as fex-emulator's transitive
# private dependency. The wheel/package only ships whatever gets install()ed here, so without this,
# `pip install`ing the wheel produces a package missing libFEXCore entirely - it's present in the
# build tree (copied alongside sogen for the in-tree/test case) but never travels into the package.
if(SOGEN_ENABLE_FEX)
  get_target_property(_fexcore_lib_path fexcore IMPORTED_LOCATION)
  get_filename_component(_fexcore_lib_name "${_fexcore_lib_path}" NAME)
  install(FILES "${CMAKE_LIBRARY_OUTPUT_DIRECTORY}/${_fexcore_lib_name}" DESTINATION "${SOGEN_PYTHON_INSTALL_DESTINATION}")
  unset(_fexcore_lib_path)
  unset(_fexcore_lib_name)
endif()

sogen_targets_set_folder("bindings" sogen sogen_stub)

if(NOT CMAKE_CROSSCOMPILING)
  add_test(NAME arm64-python-bindings
    COMMAND "${CMAKE_COMMAND}" -E env "PYTHONPATH=$<TARGET_FILE_DIR:sogen>"
      "${Python_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/test_arm64.py")
  set_tests_properties(arm64-python-bindings PROPERTIES TIMEOUT 30)
endif()
