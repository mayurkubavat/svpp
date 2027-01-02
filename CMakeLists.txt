cmake_minimum_required(VERSION 3.28)

project(
  svpp
  VERSION 1.15.0
  DESCRIPTION "Clean-room C++23 IEEE 1800-2023 SystemVerilog & IEEE 1666 SystemC simulator"
  HOMEPAGE_URL "https://github.com/mayurkubavat/svpp"
  LANGUAGES C CXX)

# Enforce out-of-source builds to keep the source tree pristine.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_BINARY_DIR)
  message(FATAL_ERROR "In-source builds are not permitted. Use `cmake --preset dev`.")
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Optional ccache acceleration when installed.
find_program(SVPP_CCACHE_BIN ccache)
if(SVPP_CCACHE_BIN)
  set(CMAKE_C_COMPILER_LAUNCHER "${SVPP_CCACHE_BIN}")
  set(CMAKE_CXX_COMPILER_LAUNCHER "${SVPP_CCACHE_BIN}")
endif()

option(SVPP_BUILD_TESTS "Build GoogleTest unit & integration suites" ON)
option(SVPP_ENABLE_FUZZERS "Build LibFuzzer targets with ASan+UBSan" OFF)
option(SVPP_ENABLE_ASAN_UBSAN "Enable AddressSanitizer + UndefinedBehaviorSanitizer" OFF)
option(SVPP_ENABLE_TSAN "Enable ThreadSanitizer (mutually exclusive with ASan)" OFF)
option(SVPP_ENABLE_WARNINGS_AS_ERRORS "Treat compiler warnings as errors (-Werror)" ON)
option(SVPP_REQUIRE_INSTALLED_SVLANG "Require svlang/c++ via find_package(svlang CONFIG) without source fallback" OFF)
option(SVPP_ENABLE_PARALLEL "Enable Taskflow multi-core execution backend" ON)
option(SVPP_ENABLE_LTO "Enable Link-Time Optimization (IPO/ThinLTO)" OFF)
option(SVPP_ENABLE_FST "Enable FST waveform support" OFF)
option(SVPP_ENABLE_SYSTEMC "Enable optional IEEE 1666 SystemC 3.0 / TLM-2.0 library" OFF)
set(SVPP_ENABLE_CRAVE "ON" CACHE STRING "Enable Accellera CRAVE CRV adapter (ON, AUTO, OFF)")
set(SVPP_ENABLE_FC4SC "ON" CACHE STRING "Enable Accellera FC4SC coverage adapter (ON, AUTO, OFF)")
set(SVPP_ENABLE_LP "AUTO" CACHE STRING "Enable optional Accellera systemc-lp UPF low-power adapter (AUTO, ON, OFF)")
set(SVPP_ENABLE_AMS "AUTO" CACHE STRING "Enable optional Accellera SystemC-AMS (IEEE 1666.1) analog/mixed-signal adapter (AUTO, ON, OFF)")
set(SVPP_ENABLE_TCL "AUTO" CACHE STRING "Enable optional embedded Tcl simulation-control leaf library (AUTO, ON, OFF)")
option(SVPP_MAS_SANDBOX "Build desktop workbench for Mac App Store App Sandbox" OFF)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(CompilerWarnings)
include(Sanitizers)
if(SVPP_ENABLE_LTO)
  include(CheckIPOSupported)
  check_ipo_supported(RESULT SVPP_IPO_SUPPORTED OUTPUT SVPP_IPO_OUTPUT)
  if(SVPP_IPO_SUPPORTED)
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION ON)
  else()
    message(WARNING "SVPP_ENABLE_LTO requested but IPO is not supported: ${SVPP_IPO_OUTPUT}")
  endif()
endif()
include(Dependencies)

# Acyclic library DAG (enforced by target_link_libraries + scripts/gate.sh):
#   sv::base -> sv::syntax -> sv::sema (from svlang/c++)
#   svpp_base -> svpp_cache
#   svpp_base -> svpp_ir -> svpp_frontend -> svpp_sim -> svpp_wavedb -> svpp_query -> svpp_mcp
#   svpp_sim + svpp_wavedb -> svpp_control -> [leaf] svpp_tcl (optional embedded Tcl 8.6/9.x)
#   svpp_base + svpp_wavedb -> svpp_ai (isolated loopback-only Ollama companion)
add_subdirectory(libs/svpp_base)
add_subdirectory(libs/svpp_cache)
add_subdirectory(libs/svpp_ir)
add_subdirectory(libs/svpp_frontend)
add_subdirectory(libs/svpp_sim)
add_subdirectory(libs/svpp_wavedb)
add_subdirectory(libs/svpp_control)
add_subdirectory(libs/svpp_query)
add_subdirectory(libs/svpp_mcp)
add_subdirectory(libs/svpp_dev_mcp)
add_subdirectory(libs/svpp_ai)
add_subdirectory(libs/svpp_sc)
add_subdirectory(libs/svpp_dpi)
add_subdirectory(libs/svpp_vpi)
add_subdirectory(libs/svpp_sdk)
if(SVPP_HAS_CRAVE)
  add_subdirectory(libs/svpp_crave)
endif()
if(SVPP_HAS_FC4SC)
  add_subdirectory(libs/svpp_fc4sc)
endif()
if(SVPP_HAS_LP)
  add_subdirectory(libs/svpp_lp)
endif()
if(SVPP_HAS_AMS)
  add_subdirectory(libs/svpp_ams)
endif()
if(SVPP_HAS_TCL)
  add_subdirectory(libs/svpp_tcl)
endif()
add_subdirectory(apps/svpp)
add_subdirectory(apps/svpp-studio/host)

if(SVPP_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()

if(SVPP_ENABLE_FUZZERS)
  add_subdirectory(tests/fuzz)
endif()

# Standard install layout (`cmake --install`) for frozen v1 CLI, SDK headers, DPI/VPI headers & UVM
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

install(TARGETS svpp RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
if(NOT WIN32)
  install(CODE "
    file(MAKE_DIRECTORY \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_BINDIR}\")
    execute_process(
      COMMAND \"${CMAKE_COMMAND}\" -E create_symlink svpp
              \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_BINDIR}/sv++\"
      RESULT_VARIABLE _svpp_rc
    )
    if(NOT _svpp_rc EQUAL 0)
      message(FATAL_ERROR \"Failed to create sv++ symlink (exit \${_svpp_rc})\")
    endif()
  ")
else()
  install(CODE "
    file(MAKE_DIRECTORY \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_BINDIR}\")
    execute_process(
      COMMAND \"${CMAKE_COMMAND}\" -E copy_if_different
              \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_BINDIR}/svpp.exe\"
              \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_BINDIR}/sv++.exe\"
      RESULT_VARIABLE _svpp_rc
    )
    if(NOT _svpp_rc EQUAL 0)
      message(FATAL_ERROR \"Failed to install sv++.exe alias (exit \${_svpp_rc})\")
    endif()
  ")
endif()
install(FILES libs/svpp_sdk/include/svpp/sdk.hpp
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/svpp")
install(FILES libs/svpp_dpi/include/svpp/dpi/svdpi.h
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/svpp/dpi")
install(FILES libs/svpp_vpi/include/svpp/vpi/vpi_user.h
              libs/svpp_vpi/include/svpp/vpi/sv_vpi_user.h
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/svpp/vpi")
install(DIRECTORY share/uvm
        DESTINATION "${CMAKE_INSTALL_DATADIR}/svpp")
install(DIRECTORY share/uvm2020
        DESTINATION "${CMAKE_INSTALL_DATADIR}/svpp")
install(DIRECTORY share/uvm-ms
        DESTINATION "${CMAKE_INSTALL_DATADIR}/svpp")
install(DIRECTORY share/vams
        DESTINATION "${CMAKE_INSTALL_DATADIR}/svpp")
install(DIRECTORY share/cocotb
        DESTINATION "${CMAKE_INSTALL_DATADIR}/svpp")

configure_package_config_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/cmake/svppConfig.cmake.in"
  "${CMAKE_CURRENT_BINARY_DIR}/svppConfig.cmake"
  INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/svpp"
  PATH_VARS CMAKE_INSTALL_INCLUDEDIR CMAKE_INSTALL_BINDIR CMAKE_INSTALL_DATADIR
)
write_basic_package_version_file(
  "${CMAKE_CURRENT_BINARY_DIR}/svppConfigVersion.cmake"
  VERSION "${PROJECT_VERSION}"
  COMPATIBILITY SameMajorVersion
)
install(FILES
  "${CMAKE_CURRENT_BINARY_DIR}/svppConfig.cmake"
  "${CMAKE_CURRENT_BINARY_DIR}/svppConfigVersion.cmake"
  DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/svpp"
)
