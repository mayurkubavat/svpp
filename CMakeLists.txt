cmake_minimum_required(VERSION 3.28)

project(
  svl
  VERSION 0.7.0
  DESCRIPTION "Clean-room C++23 IEEE 1800-2023 SystemVerilog & IEEE 1666 SystemC simulator"
  HOMEPAGE_URL "https://github.com/mayurkubavat/svl"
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
find_program(SVL_CCACHE_BIN ccache)
if(SVL_CCACHE_BIN)
  set(CMAKE_C_COMPILER_LAUNCHER "${SVL_CCACHE_BIN}")
  set(CMAKE_CXX_COMPILER_LAUNCHER "${SVL_CCACHE_BIN}")
endif()

option(SVL_BUILD_TESTS "Build GoogleTest unit & integration suites" ON)
option(SVL_ENABLE_ASAN_UBSAN "Enable AddressSanitizer + UndefinedBehaviorSanitizer" OFF)
option(SVL_ENABLE_TSAN "Enable ThreadSanitizer (mutually exclusive with ASan)" OFF)
option(SVL_ENABLE_WARNINGS_AS_ERRORS "Treat compiler warnings as errors (-Werror)" ON)
option(SVL_ENABLE_PARALLEL "Enable Taskflow multi-core execution backend" ON)
option(SVL_ENABLE_FST "Enable FST waveform support" OFF)
option(SVL_ENABLE_SYSTEMC "Enable optional IEEE 1666 SystemC 3.0 / TLM-2.0 library" OFF)
set(SVL_ENABLE_CRAVE "AUTO" CACHE STRING "Enable optional Accellera CRAVE CRV adapter (AUTO, ON, OFF)")
set(SVL_ENABLE_FC4SC "AUTO" CACHE STRING "Enable optional Accellera FC4SC coverage adapter (AUTO, ON, OFF)")
set(SVL_ENABLE_LP "AUTO" CACHE STRING "Enable optional Accellera systemc-lp UPF low-power adapter (AUTO, ON, OFF)")

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(CompilerWarnings)
include(Sanitizers)
include(Dependencies)

# Acyclic library DAG (enforced by target_link_libraries + scripts/gate.sh):
#   svl_base -> svl_lang -> svl_ir -> svl_frontend -> svl_sim -> svl_wavedb -> svl_query -> svl_mcp
#   svl_base + svl_wavedb -> svl_ai (isolated loopback-only Ollama companion)
add_subdirectory(libs/svl_base)
add_subdirectory(libs/svl_lang)
add_subdirectory(libs/svl_ir)
add_subdirectory(libs/svl_frontend)
add_subdirectory(libs/svl_sim)
add_subdirectory(libs/svl_wavedb)
add_subdirectory(libs/svl_query)
add_subdirectory(libs/svl_mcp)
add_subdirectory(libs/svl_ai)
add_subdirectory(libs/svl_sc)
add_subdirectory(libs/svl_dpi)
add_subdirectory(libs/svl_vpi)
if(SVL_HAS_CRAVE)
  add_subdirectory(libs/svl_crave)
endif()
if(SVL_HAS_FC4SC)
  add_subdirectory(libs/svl_fc4sc)
endif()
if(SVL_HAS_LP AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/libs/svl_lp/CMakeLists.txt")
  add_subdirectory(libs/svl_lp)
endif()
add_subdirectory(apps/svl)
add_subdirectory(apps/svl-studio/host)

if(SVL_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()
