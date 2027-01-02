# Native C++ dependencies: prefer system/Homebrew packages, fall back to pinned FetchContent.

include(FetchContent)
include(CheckCXXSourceCompiles)
include(CMakePushCheckState)

if(APPLE AND EXISTS "/opt/homebrew")
  list(PREPEND CMAKE_PREFIX_PATH "/opt/homebrew")
endif()

# 0. svlang/sdk (`sv::base`, `sv::syntax`, `sv::sema`, ...) — shared pure-C++23 Hardware/EDA SDK.
#    Release packages resolve via `find_package(svlang 0.6 CONFIG)`.
#    Local multi-repo development and sanitizer builds fall back to `SVLANG_SDK_DIR` /
#    `SVLANG_CPP_DIR`, sibling `../svlang/sdk`, or `FetchContent(... SOURCE_SUBDIR sdk)`.
set(SVLANG_SDK_DIR "" CACHE PATH "Optional path to local svlang/sdk source directory")
set(SVLANG_CPP_DIR "" CACHE PATH "Legacy alias for SVLANG_SDK_DIR")
if(NOT SVLANG_SDK_DIR AND NOT SVLANG_CPP_DIR AND DEFINED ENV{SVLANG_SDK_DIR} AND NOT "$ENV{SVLANG_SDK_DIR}" STREQUAL "")
  set(SVLANG_SDK_DIR "$ENV{SVLANG_SDK_DIR}")
endif()
if(SVPP_REQUIRE_INSTALLED_SVLANG)
  find_package(svlang 0.6 CONFIG REQUIRED)
  message(STATUS "svpp: Using installed svlang ${svlang_VERSION} from ${svlang_DIR}")
elseif(SVLANG_SDK_DIR OR SVLANG_CPP_DIR)
  set(_svlang_explicit_dir "${SVLANG_SDK_DIR}")
  if(NOT _svlang_explicit_dir)
    set(_svlang_explicit_dir "${SVLANG_CPP_DIR}")
  endif()
  set(SVLANG_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(SVLANG_BUILD_CLI OFF CACHE BOOL "" FORCE)
  set(SVLANG_INSTALL OFF CACHE BOOL "" FORCE)
  set(SVLANG_VERIFY_INTERFACE_HEADER_SETS OFF CACHE BOOL "" FORCE)
  add_subdirectory("${_svlang_explicit_dir}" "${CMAKE_CURRENT_BINARY_DIR}/_deps/svlang-build" EXCLUDE_FROM_ALL)
  message(STATUS "svpp: Using svlang/sdk from ${_svlang_explicit_dir}")
else()
  if(NOT SVPP_ENABLE_ASAN_UBSAN AND NOT SVPP_ENABLE_TSAN AND NOT SVPP_ENABLE_FUZZERS)
    find_package(svlang 0.6 CONFIG QUIET)
  endif()
  if(svlang_FOUND)
    message(STATUS "svpp: Using installed svlang ${svlang_VERSION} from ${svlang_DIR}")
  elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../svlang/sdk/CMakeLists.txt")
    set(SVLANG_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(SVLANG_BUILD_CLI OFF CACHE BOOL "" FORCE)
    set(SVLANG_INSTALL OFF CACHE BOOL "" FORCE)
    set(SVLANG_VERIFY_INTERFACE_HEADER_SETS OFF CACHE BOOL "" FORCE)
    add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../svlang/sdk"
                     "${CMAKE_CURRENT_BINARY_DIR}/_deps/svlang-build" EXCLUDE_FROM_ALL)
    message(STATUS "svpp: Using sibling svlang/sdk at ${CMAKE_CURRENT_SOURCE_DIR}/../svlang/sdk")
  elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../svlang/c++/CMakeLists.txt")
    set(SVLANG_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(SVLANG_BUILD_CLI OFF CACHE BOOL "" FORCE)
    set(SVLANG_INSTALL OFF CACHE BOOL "" FORCE)
    set(SVLANG_VERIFY_INTERFACE_HEADER_SETS OFF CACHE BOOL "" FORCE)
    add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../svlang/c++"
                     "${CMAKE_CURRENT_BINARY_DIR}/_deps/svlang-build" EXCLUDE_FROM_ALL)
    message(STATUS "svpp: Using legacy sibling svlang/c++ at ${CMAKE_CURRENT_SOURCE_DIR}/../svlang/c++")
  else()
    set(SVLANG_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(SVLANG_BUILD_CLI OFF CACHE BOOL "" FORCE)
    set(SVLANG_INSTALL OFF CACHE BOOL "" FORCE)
    set(SVLANG_VERIFY_INTERFACE_HEADER_SETS OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(
      svlang
      GIT_REPOSITORY https://github.com/mayurkubavat/svlang.git
      GIT_TAG ab201d19e9fb8c8f110db18ad589b97453775da8
      GIT_SHALLOW FALSE
      SOURCE_SUBDIR sdk
      FIND_PACKAGE_ARGS 0.6 CONFIG)
    FetchContent_MakeAvailable(svlang)
  endif()
endif()
foreach(_sv_tgt sv::base sv::syntax sv::sema sv::query sv::ir_rtl sv::ir_power sv::kdb sv::db)
  if(NOT TARGET ${_sv_tgt})
    message(FATAL_ERROR "svpp: required target ${_sv_tgt} was not provided by svlang/c++")
  endif()
endforeach()

# Helper: promote a target's public include dirs to SYSTEM so strict
# -Werror and clang-tidy never fail on warnings inside third-party headers.
function(_svpp_mark_target_system tgt)
  if(TARGET "${tgt}")
    get_target_property(_aliased "${tgt}" ALIASED_TARGET)
    if(_aliased)
      set(_real_tgt "${_aliased}")
    else()
      set(_real_tgt "${tgt}")
    endif()
    get_target_property(_inc "${_real_tgt}" INTERFACE_INCLUDE_DIRECTORIES)
    if(_inc)
      set_target_properties("${_real_tgt}" PROPERTIES INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${_inc}")
    endif()
  endif()
endfunction()

# 1. {fmt} — fast, type-safe text formatting.
option(SVPP_USE_STATIC_FMT
       "Build and statically link {fmt} (avoids host dylib minos mismatches in macOS releases)" OFF)
if(NOT SVPP_USE_STATIC_FMT)
  find_package(fmt CONFIG QUIET)
endif()
if(NOT fmt_FOUND)
  set(FMT_TEST OFF CACHE BOOL "" FORCE)
  set(FMT_DOC OFF CACHE BOOL "" FORCE)
  set(FMT_INSTALL OFF CACHE BOOL "" FORCE)
  FetchContent_Declare(
    fmt
    GIT_REPOSITORY https://github.com/fmtlib/fmt.git
    GIT_TAG 11.1.4
    GIT_SHALLOW TRUE)
  FetchContent_MakeAvailable(fmt)
endif()
foreach(_fmt_tgt fmt::fmt fmt fmt::fmt-header-only)
  _svpp_mark_target_system("${_fmt_tgt}")
endforeach()

# 2. yyjson — zero-exception C99 DOM JSON parser/serializer.
find_package(yyjson CONFIG QUIET)
if(NOT yyjson_FOUND)
  FetchContent_Declare(
    yyjson
    GIT_REPOSITORY https://github.com/ibireme/yyjson.git
    GIT_TAG 0.10.0
    GIT_SHALLOW TRUE)
  set(YYJSON_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(yyjson)
endif()
if(TARGET yyjson AND NOT TARGET yyjson::yyjson)
  add_library(yyjson::yyjson ALIAS yyjson)
endif()
if(TARGET yyjson)
  get_target_property(_yy_inc yyjson INTERFACE_INCLUDE_DIRECTORIES)
  if(_yy_inc)
    set_target_properties(yyjson PROPERTIES INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${_yy_inc}")
  endif()
endif()

# 2.5. zlib — FST waveform compression (prefer system zlib, fall back to static FetchContent).
find_package(ZLIB QUIET)
if(NOT ZLIB_FOUND)
  if(NOT DEFINED CMAKE_POLICY_VERSION_MINIMUM)
    set(CMAKE_POLICY_VERSION_MINIMUM "3.5" CACHE STRING "" FORCE)
  endif()
  set(ZLIB_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
  set(SKIP_INSTALL_ALL ON CACHE BOOL "" FORCE)
  FetchContent_Declare(
    zlib
    GIT_REPOSITORY https://github.com/madler/zlib.git
    GIT_TAG v1.3.1
    GIT_SHALLOW TRUE)
  FetchContent_MakeAvailable(zlib)
  if(TARGET zlibstatic AND NOT TARGET ZLIB::ZLIB)
    target_include_directories(zlibstatic
      PUBLIC
        $<BUILD_INTERFACE:${zlib_SOURCE_DIR}>
        $<BUILD_INTERFACE:${zlib_BINARY_DIR}>)
    set_target_properties(zlibstatic PROPERTIES
      INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${zlib_SOURCE_DIR};${zlib_BINARY_DIR}")
    add_library(ZLIB::ZLIB ALIAS zlibstatic)
  endif()
endif()

# 2.6. FlatBuffers — header-only zero-copy binary serialization runtime (Apache-2.0).
#      Generated `*_generated.h` headers are committed in-tree so normal builds never
#      require `flatc`.
find_package(flatbuffers 26.12.11 EXACT CONFIG QUIET)
add_library(svpp_flatbuffers INTERFACE)
if(flatbuffers_FOUND)
  set(_svpp_fb_inc "")
  foreach(_fb_tgt flatbuffers::flatbuffers flatbuffers::flatbuffers_shared flatbuffers)
    if(TARGET "${_fb_tgt}")
      _svpp_mark_target_system("${_fb_tgt}")
      if(NOT _svpp_fb_inc)
        get_target_property(_svpp_fb_inc "${_fb_tgt}" INTERFACE_INCLUDE_DIRECTORIES)
      endif()
    endif()
  endforeach()
  if(_svpp_fb_inc)
    target_include_directories(svpp_flatbuffers SYSTEM INTERFACE "${_svpp_fb_inc}")
  elseif(TARGET flatbuffers::flatbuffers)
    target_link_libraries(svpp_flatbuffers INTERFACE flatbuffers::flatbuffers)
  endif()
else()
  set(FLATBUFFERS_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(FLATBUFFERS_BUILD_FLATC OFF CACHE BOOL "" FORCE)
  set(FLATBUFFERS_BUILD_FLATHASH OFF CACHE BOOL "" FORCE)
  set(FLATBUFFERS_BUILD_FLATLIB OFF CACHE BOOL "" FORCE)
  set(FLATBUFFERS_INSTALL OFF CACHE BOOL "" FORCE)
  FetchContent_Declare(
    flatbuffers
    GIT_REPOSITORY https://github.com/google/flatbuffers.git
    GIT_TAG v26.12.11
    GIT_SHALLOW TRUE)
  FetchContent_MakeAvailable(flatbuffers)
  target_include_directories(
    svpp_flatbuffers SYSTEM
    INTERFACE $<BUILD_INTERFACE:${flatbuffers_SOURCE_DIR}/include>)
  foreach(_fb_tgt flatbuffers flatbuffers::flatbuffers)
    _svpp_mark_target_system("${_fb_tgt}")
  endforeach()
endif()
target_compile_definitions(svpp_flatbuffers INTERFACE FLATBUFFERS_USE_STD_SPAN=1)
_svpp_mark_target_system(svpp_flatbuffers)

# 2.7. BLAKE3 — cryptographic content hashing for cache keys (Apache-2.0 / CC0).
find_package(blake3 CONFIG QUIET)
add_library(svpp_blake3 INTERFACE)
if(blake3_FOUND AND TARGET BLAKE3::blake3)
  _svpp_mark_target_system(BLAKE3::blake3)
  target_link_libraries(svpp_blake3 INTERFACE BLAKE3::blake3)
else()
  find_library(BLAKE3_LIBRARY NAMES blake3)
  find_path(BLAKE3_INCLUDE_DIR NAMES blake3.h)
  if(BLAKE3_LIBRARY AND BLAKE3_INCLUDE_DIR)
    target_include_directories(svpp_blake3 SYSTEM INTERFACE "${BLAKE3_INCLUDE_DIR}")
    target_link_libraries(svpp_blake3 INTERFACE "${BLAKE3_LIBRARY}")
  else()
    set(BLAKE3_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(BLAKE3_USE_TBB OFF CACHE BOOL "" FORCE)
    set(BLAKE3_FETCH_TBB OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(
      blake3
      GIT_REPOSITORY https://github.com/BLAKE3-team/BLAKE3.git
      GIT_TAG 1.8.7
      GIT_SHALLOW TRUE
      SOURCE_SUBDIR c)
    FetchContent_MakeAvailable(blake3)
    foreach(_b3_tgt BLAKE3::blake3 blake3)
      _svpp_mark_target_system("${_b3_tgt}")
    endforeach()
    if(TARGET BLAKE3::blake3)
      target_link_libraries(svpp_blake3 INTERFACE BLAKE3::blake3)
    elseif(TARGET blake3)
      target_link_libraries(svpp_blake3 INTERFACE blake3)
    endif()
  endif()
endif()
_svpp_mark_target_system(svpp_blake3)

# 2.8. Zstd — fast lossless compression for CAS blobs (BSD-3).
find_package(zstd CONFIG QUIET)
add_library(svpp_zstd INTERFACE)
if(zstd_FOUND AND TARGET zstd::libzstd_static)
  _svpp_mark_target_system(zstd::libzstd_static)
  target_link_libraries(svpp_zstd INTERFACE zstd::libzstd_static)
  if(TARGET Threads::Threads)
    target_link_libraries(svpp_zstd INTERFACE Threads::Threads)
  endif()
elseif(zstd_FOUND AND TARGET zstd::libzstd_shared)
  _svpp_mark_target_system(zstd::libzstd_shared)
  target_link_libraries(svpp_zstd INTERFACE zstd::libzstd_shared)
elseif(zstd_FOUND AND TARGET zstd::libzstd)
  foreach(_z_tgt zstd::libzstd zstd::libzstd_shared zstd::libzstd_static)
    _svpp_mark_target_system("${_z_tgt}")
  endforeach()
  target_link_libraries(svpp_zstd INTERFACE zstd::libzstd)
else()
  find_library(ZSTD_LIBRARY NAMES zstd)
  find_path(ZSTD_INCLUDE_DIR NAMES zstd.h)
  if(ZSTD_LIBRARY AND ZSTD_INCLUDE_DIR)
    target_include_directories(svpp_zstd SYSTEM INTERFACE "${ZSTD_INCLUDE_DIR}")
    target_link_libraries(svpp_zstd INTERFACE "${ZSTD_LIBRARY}")
  else()
    set(ZSTD_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
    set(ZSTD_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(ZSTD_BUILD_SHARED OFF CACHE BOOL "" FORCE)
    set(ZSTD_BUILD_STATIC ON CACHE BOOL "" FORCE)
    set(ZSTD_BUILD_CONTRIB OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(
      zstd
      GIT_REPOSITORY https://github.com/facebook/zstd.git
      GIT_TAG v1.5.7
      GIT_SHALLOW TRUE
      SOURCE_SUBDIR build/cmake)
    FetchContent_MakeAvailable(zstd)
    set(_svpp_zstd_tgt "")
    if(TARGET zstd::libzstd_static)
      set(_svpp_zstd_tgt zstd::libzstd_static)
    elseif(TARGET libzstd_static)
      set(_svpp_zstd_tgt libzstd_static)
    endif()
    if(_svpp_zstd_tgt)
      target_include_directories(
        svpp_zstd SYSTEM
        INTERFACE $<BUILD_INTERFACE:${zstd_SOURCE_DIR}/lib>)
      _svpp_mark_target_system("${_svpp_zstd_tgt}")
      target_link_libraries(svpp_zstd INTERFACE "${_svpp_zstd_tgt}")
    endif()
  endif()
endif()
_svpp_mark_target_system(svpp_zstd)

# 3. Taskflow — header-only C++20 DAG task-parallel scheduler.
if(SVPP_ENABLE_PARALLEL)
  find_package(Taskflow CONFIG QUIET)
  if(NOT Taskflow_FOUND)
    FetchContent_Declare(
      Taskflow
      GIT_REPOSITORY https://github.com/taskflow/taskflow.git
      GIT_TAG v3.9.0
      GIT_SHALLOW TRUE)
    set(TF_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(TF_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(TF_BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(Taskflow)
  endif()
  if(TARGET Taskflow AND NOT TARGET Taskflow::Taskflow)
    add_library(Taskflow::Taskflow ALIAS Taskflow)
  endif()
  if(TARGET Taskflow)
    get_target_property(_tf_inc Taskflow INTERFACE_INCLUDE_DIRECTORIES)
    if(_tf_inc)
      set_target_properties(Taskflow PROPERTIES INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${_tf_inc}")
    endif()
  endif()
endif()

# 4. GoogleTest — always build statically from source so ASan/UBSan/TSan
#    presets instrument GTest cleanly and never pick up stale Conda dylibs.
if(SVPP_BUILD_TESTS)
  FetchContent_Declare(
    googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG v1.15.2
    GIT_SHALLOW TRUE)
  set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
  set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
  set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(googletest)
endif()

# 5. Optional Accellera CRAVE (Z3 + CUDD via metaSMT) — leaf adapter svpp_crave only.
set(SVPP_HAS_CRAVE FALSE)
set(SVPP_CRAVE_RPATH_DIRS "")
string(TOUPPER "${SVPP_ENABLE_CRAVE}" _svpp_crave_mode)
if(NOT _svpp_crave_mode MATCHES "^(OFF|0|FALSE|NO)$")
  set(_crave_prefixes "")
  foreach(_p
      "$ENV{CRAVE_HOME}"
      "$ENV{HOME}/.local/opt/accellera/crave"
      "$ENV{SYSTEMC_HOME}"
      "$ENV{HOME}/.local/opt/accellera/systemc"
      "/opt/homebrew/opt/boost")
    if(_p AND EXISTS "${_p}")
      list(APPEND _crave_prefixes "${_p}")
    endif()
  endforeach()
  set(_saved_prefix_path "${CMAKE_PREFIX_PATH}")
  list(PREPEND CMAKE_PREFIX_PATH ${_crave_prefixes})
  find_package(crave CONFIG QUIET)
  set(CMAKE_PREFIX_PATH "${_saved_prefix_path}")
  if(crave_FOUND AND TARGET crave::crave)
    foreach(_t crave::crave metaSMT::metaSMT Boost::filesystem Boost::headers SystemC::systemc)
      _svpp_mark_target_system("${_t}")
    endforeach()
    file(REAL_PATH "${crave_DIR}" _svpp_crave_real_dir)
    if(NOT DEFINED _SVPP_CRAVE_PROBED_DIR OR NOT "${_SVPP_CRAVE_PROBED_DIR}" STREQUAL "${_svpp_crave_real_dir}")
      unset(SVPP_CRAVE_HAS_REQUIRED_APIS CACHE)
      set(_SVPP_CRAVE_PROBED_DIR "${_svpp_crave_real_dir}" CACHE INTERNAL "Last probed CRAVE directory")
    endif()
    cmake_push_check_state(RESET)
    set(CMAKE_REQUIRED_LIBRARIES crave::crave)
    if(TARGET Boost::headers)
      list(APPEND CMAKE_REQUIRED_LIBRARIES Boost::headers)
    elseif(TARGET Boost::filesystem)
      list(APPEND CMAKE_REQUIRED_LIBRARIES Boost::filesystem)
    endif()
    if(MSVC)
      if(CMAKE_BUILD_TYPE)
        set(CMAKE_TRY_COMPILE_CONFIGURATION "${CMAKE_BUILD_TYPE}")
      endif()
      set(CMAKE_REQUIRED_DEFINITIONS -DNOMINMAX -D_CRT_SECURE_NO_WARNINGS)
      set(CMAKE_REQUIRED_FLAGS "/std:c++20 /EHsc /Zc:__cplusplus /bigobj")
    else()
      set(CMAKE_REQUIRED_FLAGS "-std=c++23")
    endif()
    check_cxx_source_compiles("
      #include <crave/ConstrainedRandom.hpp>
      #include <crave/RandomSeedManager.hpp>
      #include <crave/backend/FactoryMetaSMT.hpp>
      #include <crave/backend/Randc.hpp>
      #include <random>
      int main() {
        crave::ScopedSolverBackendGuard bg(crave::Z3);
        (void)bg;
        std::mt19937 rng(1u);
        crave::ScopedRngGuard rg(&rng);
        (void)rg;
        crave::set_sv_signedness(true);
        crave::RandcState st;
        const bool active = crave::snapshot_randc_state(0, st);
        crave::restore_randc_state(0, active, st);
        return 0;
      }
    " SVPP_CRAVE_HAS_REQUIRED_APIS)
    cmake_pop_check_state()
    if(SVPP_CRAVE_HAS_REQUIRED_APIS)
      set(SVPP_HAS_CRAVE TRUE)
      foreach(_rdir
          "$ENV{CRAVE_HOME}/lib"
          "$ENV{HOME}/.local/opt/accellera/crave/lib"
          "$ENV{SYSTEMC_HOME}/lib"
          "$ENV{HOME}/.local/opt/accellera/systemc/lib")
        if(EXISTS "${_rdir}")
          list(APPEND SVPP_CRAVE_RPATH_DIRS "${_rdir}")
        endif()
      endforeach()
      list(REMOVE_DUPLICATES SVPP_CRAVE_RPATH_DIRS)
      message(STATUS "svpp: Found Accellera CRAVE at ${crave_DIR} (SVPP_HAS_CRAVE=ON)")
    elseif(_svpp_crave_mode MATCHES "^(ON|1|TRUE|YES)$")
      message(FATAL_ERROR
        "SVPP_ENABLE_CRAVE=ON requested, but Accellera CRAVE at ${crave_DIR} is missing required "
        "extensions (ScopedSolverBackendGuard, ScopedRngGuard, set_sv_signedness, RandcState, "
        "snapshot_randc_state/restore_randc_state). Update your CRAVE installation or configure "
        "with -DSVPP_ENABLE_CRAVE=OFF.")
    else()
      message(WARNING
        "svpp: Accellera CRAVE at ${crave_DIR} is missing required extensions "
        "(ScopedSolverBackendGuard, ScopedRngGuard, set_sv_signedness, RandcState, "
        "snapshot_randc_state/restore_randc_state); disabling CRAVE (SVPP_HAS_CRAVE=OFF). "
        "Update CRAVE or pass -DSVPP_ENABLE_CRAVE=OFF to silence this warning.")
      set(SVPP_HAS_CRAVE FALSE)
    endif()
  elseif(_svpp_crave_mode MATCHES "^(ON|1|TRUE|YES)$")
    message(FATAL_ERROR "SVPP_ENABLE_CRAVE=ON requested, but Accellera CRAVE package was not found.")
  else()
    message(STATUS "svpp: Accellera CRAVE not found (SVPP_HAS_CRAVE=OFF; CRV disabled)")
  endif()
else()
  message(STATUS "svpp: Accellera CRAVE explicitly disabled (SVPP_ENABLE_CRAVE=OFF)")
endif()

# 6. Accellera FC4SC (header-only IEEE 1800 §19 functional coverage) — leaf adapter svpp_fc4sc only.
set(SVPP_HAS_FC4SC FALSE)
string(TOUPPER "${SVPP_ENABLE_FC4SC}" _svpp_fc4sc_mode)
if(NOT _svpp_fc4sc_mode MATCHES "^(OFF|0|FALSE|NO)$")
  set(_fc4sc_prefixes "")
  foreach(_p "$ENV{FC4SC_HOME}" "$ENV{HOME}/.local/opt/accellera/fc4sc")
    if(_p AND EXISTS "${_p}")
      list(APPEND _fc4sc_prefixes "${_p}")
    endif()
  endforeach()
  set(_saved_prefix_path "${CMAKE_PREFIX_PATH}")
  list(PREPEND CMAKE_PREFIX_PATH ${_fc4sc_prefixes})
  find_package(FC4SC CONFIG QUIET)
  set(CMAKE_PREFIX_PATH "${_saved_prefix_path}")
  set(_svpp_fc4sc_origin "")
  set(_svpp_fc4sc_from_find_package FALSE)
  if(FC4SC_FOUND AND TARGET FC4SC::fc4sc)
    set(_svpp_fc4sc_origin "${FC4SC_DIR}")
    set(_svpp_fc4sc_from_find_package TRUE)
  else()
    set(FC4SC_INSTALL OFF CACHE BOOL "" FORCE)
    set(FC4SC_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(FC4SC_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(
      fc4sc
      GIT_REPOSITORY https://github.com/mayurkubavat/fc4sc.git
      GIT_TAG 67fd1f1c3b58e042cbad69b0151098d7e02b078c
      GIT_SHALLOW FALSE)
    FetchContent_MakeAvailable(fc4sc)
    if(TARGET FC4SC::fc4sc)
      set(FC4SC_FOUND TRUE)
      set(_svpp_fc4sc_origin "${fc4sc_SOURCE_DIR}")
    endif()
  endif()
  if(FC4SC_FOUND AND TARGET FC4SC::fc4sc)
    _svpp_mark_target_system(FC4SC::fc4sc)
    file(REAL_PATH "${_svpp_fc4sc_origin}" _svpp_fc4sc_real_dir)
    if(NOT DEFINED _SVPP_FC4SC_PROBED_DIR OR NOT "${_SVPP_FC4SC_PROBED_DIR}" STREQUAL "${_svpp_fc4sc_real_dir}")
      unset(SVPP_FC4SC_HAS_REQUIRED_APIS CACHE)
      set(_SVPP_FC4SC_PROBED_DIR "${_svpp_fc4sc_real_dir}" CACHE INTERNAL "Last probed FC4SC directory")
    endif()
    cmake_push_check_state(RESET)
    if(_svpp_fc4sc_from_find_package)
      set(CMAKE_REQUIRED_LIBRARIES FC4SC::fc4sc)
    else()
      set(CMAKE_REQUIRED_INCLUDES "${fc4sc_SOURCE_DIR}/includes")
    endif()
    set(CMAKE_REQUIRED_DEFINITIONS -DFC4SC_NO_GLOBAL_USING)
    if(MSVC)
      if(CMAKE_BUILD_TYPE)
        set(CMAKE_TRY_COMPILE_CONFIGURATION "${CMAKE_BUILD_TYPE}")
      endif()
      set(CMAKE_REQUIRED_FLAGS "/std:c++20 /EHsc /Zc:__cplusplus")
    else()
      set(CMAKE_REQUIRED_FLAGS "-std=c++23")
    endif()
    check_cxx_source_compiles("
      #include <cstdint>
      #include <fc4sc.hpp>
      #include <string>
      #include <vector>
      int main() {
        using snap_t = fc4sc::coverpoint<int64_t>::trans_state_snapshot;
        fc4sc::coverpoint<int64_t>* cp = nullptr;
        if (cp != nullptr) {
          snap_t s = cp->snapshot_trans_state();
          cp->restore_trans_state(s);
          std::vector<fc4sc::trans<int64_t>> ts;
          fc4sc::transition_bin<int64_t> tb(\"t\", ts);
          tb.add_to_cvp(*cp);
        }
        fc4sc::covergroup* cg = nullptr;
        if (cg != nullptr) {
          std::vector<fc4sc::illegal_bin_sample_exception> excs;
          cg->sample_collect_illegal(excs);
          if (!excs.empty()) {
            const std::string& cvp = excs.front().get_cvp_name();
            (void)cvp;
          }
        }
        return 0;
      }
    " SVPP_FC4SC_HAS_REQUIRED_APIS)
    cmake_pop_check_state()
    if(SVPP_FC4SC_HAS_REQUIRED_APIS)
      set(SVPP_HAS_FC4SC TRUE)
      message(STATUS "svpp: Found Accellera FC4SC at ${_svpp_fc4sc_origin} (SVPP_HAS_FC4SC=ON)")
    elseif(_svpp_fc4sc_mode MATCHES "^(ON|1|TRUE|YES)$")
      message(FATAL_ERROR
        "SVPP_ENABLE_FC4SC=ON requested, but Accellera FC4SC at ${_svpp_fc4sc_origin} is missing required "
        "extensions (coverpoint::trans_state_snapshot/snapshot_trans_state/restore_trans_state, "
        "illegal_bin_sample_exception::get_cvp_name, covergroup::sample_collect_illegal, vector "
        "transition_bin). Update your FC4SC installation or configure with -DSVPP_ENABLE_FC4SC=OFF.")
    else()
      message(WARNING
        "svpp: Accellera FC4SC at ${_svpp_fc4sc_origin} is missing required extensions "
        "(coverpoint::trans_state_snapshot/snapshot_trans_state/restore_trans_state, "
        "illegal_bin_sample_exception::get_cvp_name, covergroup::sample_collect_illegal, vector "
        "transition_bin); disabling FC4SC (SVPP_HAS_FC4SC=OFF). Update FC4SC or pass "
        "-DSVPP_ENABLE_FC4SC=OFF to silence this warning.")
      set(SVPP_HAS_FC4SC FALSE)
    endif()
  elseif(_svpp_fc4sc_mode MATCHES "^(ON|1|TRUE|YES)$")
    message(FATAL_ERROR "SVPP_ENABLE_FC4SC=ON requested, but Accellera FC4SC package was not found.")
  else()
    message(STATUS "svpp: Accellera FC4SC not found (SVPP_HAS_FC4SC=OFF; functional coverage disabled)")
  endif()
else()
  message(STATUS "svpp: Accellera FC4SC explicitly disabled (SVPP_ENABLE_FC4SC=OFF)")
endif()

# 7. Optional Accellera systemc-lp (IEEE 1801 UPF 3.1) — leaf adapter svpp_lp only.
set(SVPP_HAS_LP FALSE)
set(SVPP_LP_RPATH_DIRS "")
set(SVPP_HAS_UVM_SYSTEMC FALSE)
set(SVPP_UVM_RPATH_DIRS "")
string(TOUPPER "${SVPP_ENABLE_LP}" _svpp_lp_mode)
if(NOT _svpp_lp_mode MATCHES "^(OFF|0|FALSE|NO)$")
  set(_lp_prefixes "")
  foreach(_p
      "$ENV{SYSTEMC_LP_HOME}"
      "$ENV{HOME}/.local/opt/accellera/systemc-lp"
      "$ENV{SYSTEMC_HOME}"
      "$ENV{HOME}/.local/opt/accellera/systemc")
    if(_p AND EXISTS "${_p}")
      list(APPEND _lp_prefixes "${_p}")
    endif()
  endforeach()
  set(_saved_prefix_path "${CMAKE_PREFIX_PATH}")
  list(PREPEND CMAKE_PREFIX_PATH ${_lp_prefixes})
  find_package(SystemCLP CONFIG QUIET)
  set(CMAKE_PREFIX_PATH "${_saved_prefix_path}")
  if(SystemCLP_FOUND AND TARGET SystemCLP::systemc-lp)
    set(SVPP_HAS_LP TRUE)
    foreach(_t SystemCLP::systemc-lp SystemC::systemc)
      _svpp_mark_target_system("${_t}")
    endforeach()
    foreach(_rdir
        "$ENV{SYSTEMC_LP_HOME}/lib"
        "$ENV{HOME}/.local/opt/accellera/systemc-lp/lib"
        "$ENV{SYSTEMC_HOME}/lib"
        "$ENV{HOME}/.local/opt/accellera/systemc/lib")
      if(EXISTS "${_rdir}")
        list(APPEND SVPP_LP_RPATH_DIRS "${_rdir}")
      endif()
    endforeach()
    list(REMOVE_DUPLICATES SVPP_LP_RPATH_DIRS)
    message(STATUS "svpp: Found Accellera systemc-lp at ${SystemCLP_DIR} (SVPP_HAS_LP=ON)")

    # Optional UVM-SystemC discovery (for SV + SystemC + UVM-SystemC + systemc-lp co-sim testbed).
    set(_uvm_prefixes "")
    foreach(_p
        "$ENV{UVM_SYSTEMC_HOME}"
        "$ENV{HOME}/.local/opt/accellera/uvm-systemc"
        "$ENV{SYSTEMC_HOME}"
        "$ENV{HOME}/.local/opt/accellera/systemc")
      if(_p AND EXISTS "${_p}")
        list(APPEND _uvm_prefixes "${_p}")
      endif()
    endforeach()
    set(_saved_prefix_path "${CMAKE_PREFIX_PATH}")
    list(PREPEND CMAKE_PREFIX_PATH ${_uvm_prefixes})
    find_package(UVMSystemC CONFIG QUIET)
    set(CMAKE_PREFIX_PATH "${_saved_prefix_path}")
    if(UVMSystemC_FOUND AND TARGET UVMSystemC::uvm-systemc)
      set(SVPP_HAS_UVM_SYSTEMC TRUE)
      _svpp_mark_target_system(UVMSystemC::uvm-systemc)
      foreach(_rdir
          "$ENV{UVM_SYSTEMC_HOME}/lib"
          "$ENV{HOME}/.local/opt/accellera/uvm-systemc/lib"
          ${SVPP_LP_RPATH_DIRS})
        if(EXISTS "${_rdir}")
          list(APPEND SVPP_UVM_RPATH_DIRS "${_rdir}")
        endif()
      endforeach()
      list(REMOVE_DUPLICATES SVPP_UVM_RPATH_DIRS)
      message(STATUS "svpp: Found Accellera UVM-SystemC at ${UVMSystemC_DIR} (SVPP_HAS_UVM_SYSTEMC=ON)")
    endif()
  elseif(_svpp_lp_mode MATCHES "^(ON|1|TRUE|YES)$")
    message(FATAL_ERROR "SVPP_ENABLE_LP=ON requested, but Accellera systemc-lp package was not found.")
  else()
    message(STATUS "svpp: Accellera systemc-lp not found (SVPP_HAS_LP=OFF; UPF low-power disabled)")
  endif()
else()
  message(STATUS "svpp: Accellera systemc-lp explicitly disabled (SVPP_ENABLE_LP=OFF)")
endif()

# 8. Optional Accellera SystemC-AMS (IEEE 1666.1 TDF/LSF/ELN) — leaf adapter svpp_ams only.
set(SVPP_HAS_AMS OFF)
string(TOUPPER "${SVPP_ENABLE_AMS}" _svpp_ams_mode)
if(NOT _svpp_ams_mode MATCHES "^(OFF|0|FALSE|NO)$")
  set(_ams_prefixes "")
  foreach(_p
      "$ENV{SYSTEMCAMS_HOME}"
      "$ENV{HOME}/.local/opt/accellera/systemc-ams"
      "$ENV{SYSTEMC_HOME}"
      "$ENV{HOME}/.local/opt/accellera/systemc")
    if(_p AND EXISTS "${_p}")
      list(APPEND _ams_prefixes "${_p}")
    endif()
  endforeach()
  set(_saved_prefix_path "${CMAKE_PREFIX_PATH}")
  list(PREPEND CMAKE_PREFIX_PATH ${_ams_prefixes})
  find_package(SystemCLanguage CONFIG QUIET)
  find_package(SystemCAMS CONFIG QUIET)
  set(CMAKE_PREFIX_PATH "${_saved_prefix_path}")
  if(SystemCAMS_FOUND AND TARGET SystemC::systemc-ams AND TARGET SystemC::systemc)
    set(SVPP_HAS_AMS ON)
    foreach(_t SystemC::systemc-ams SystemC::systemc)
      _svpp_mark_target_system(${_t})
    endforeach()
    set(_ams_rpaths "")
    foreach(_rp
        "$ENV{SYSTEMCAMS_HOME}/lib"
        "$ENV{HOME}/.local/opt/accellera/systemc-ams/lib"
        "$ENV{SYSTEMC_HOME}/lib"
        "$ENV{HOME}/.local/opt/accellera/systemc/lib")
      if(EXISTS "${_rp}")
        list(APPEND _ams_rpaths "${_rp}")
      endif()
    endforeach()
    if(_ams_rpaths)
      list(APPEND CMAKE_BUILD_RPATH ${_ams_rpaths})
      list(APPEND CMAKE_INSTALL_RPATH ${_ams_rpaths})
    endif()
    message(STATUS "svpp: Found Accellera SystemC-AMS at ${SystemCAMS_DIR} (SVPP_HAS_AMS=ON)")
  elseif(_svpp_ams_mode MATCHES "^(ON|1|TRUE|YES)$")
    message(FATAL_ERROR "SVPP_ENABLE_AMS=ON requested, but Accellera SystemC-AMS package was not found.")
  else()
    message(STATUS "svpp: Accellera SystemC-AMS not found (SVPP_HAS_AMS=OFF; AMS adapter disabled)")
  endif()
else()
  message(STATUS "svpp: Accellera SystemC-AMS explicitly disabled (SVPP_ENABLE_AMS=OFF)")
endif()

# 9. Optional embedded libtcl (Tcl 8.6+ / 9.x) — leaf adapter svpp_tcl only.
#    Strictly disabled in Mac App Store sandbox builds (`SVPP_MAS_SANDBOX=ON`) and
#    rejects deprecated Apple SDK Tcl.framework 8.5.9 as well as header/library
#    major-version mismatches.
set(SVPP_HAS_TCL FALSE)
set(SVPP_TCL_INCLUDE_DIRS "")
set(SVPP_TCL_LIBRARIES "")
set(SVPP_TCL_RPATH_DIRS "")

function(_svpp_parse_tcl_header_version hdr out_major out_minor)
  set(_maj "")
  set(_min "")
  if(EXISTS "${hdr}")
    file(STRINGS "${hdr}" _maj_lines REGEX "^[ \t]*#[ \t]*define[ \t]+TCL_MAJOR_VERSION[ \t]+[0-9]+")
    file(STRINGS "${hdr}" _min_lines REGEX "^[ \t]*#[ \t]*define[ \t]+TCL_MINOR_VERSION[ \t]+[0-9]+")
    if(_maj_lines)
      list(GET _maj_lines 0 _maj_line)
      string(REGEX REPLACE "^.*TCL_MAJOR_VERSION[ \t]+([0-9]+).*$" "\\1" _maj "${_maj_line}")
    endif()
    if(_min_lines)
      list(GET _min_lines 0 _min_line)
      string(REGEX REPLACE "^.*TCL_MINOR_VERSION[ \t]+([0-9]+).*$" "\\1" _min "${_min_line}")
    endif()
  endif()
  set(${out_major} "${_maj}" PARENT_SCOPE)
  set(${out_minor} "${_min}" PARENT_SCOPE)
endfunction()

function(_svpp_validate_tcl_pair inc_dir lib_path out_ok out_major out_minor)
  set(_ok FALSE)
  set(_maj "")
  set(_min "")
  if(inc_dir AND lib_path AND EXISTS "${inc_dir}/tcl.h" AND EXISTS "${lib_path}" AND
     NOT IS_DIRECTORY "${lib_path}" AND
     NOT "${lib_path}" MATCHES "(^/System/Library/|Tcl\\.framework)")
    _svpp_parse_tcl_header_version("${inc_dir}/tcl.h" _maj _min)
    if(NOT "${_maj}" STREQUAL "" AND NOT "${_min}" STREQUAL "")
      if(_maj GREATER 8 OR (_maj EQUAL 8 AND _min GREATER_EQUAL 6))
        set(_real_lib "${lib_path}")
        file(REAL_PATH "${lib_path}" _real_lib)
        if(NOT IS_DIRECTORY "${_real_lib}" AND
           NOT "${_real_lib}" MATCHES "(^/System/Library/|Tcl\\.framework)")
          get_filename_component(_lib_name "${_real_lib}" NAME)
          string(TOLOWER "${_lib_name}" _lib_name_low)
          set(_ver_match TRUE)
          if(_maj EQUAL 9)
            if(_lib_name_low MATCHES "tcl8")
              set(_ver_match FALSE)
            endif()
          elseif(_maj EQUAL 8)
            if(_lib_name_low MATCHES "tcl9")
              set(_ver_match FALSE)
            endif()
          endif()
          if(_ver_match)
            set(_ok TRUE)
          endif()
        endif()
      endif()
    endif()
  endif()
  set(${out_ok} "${_ok}" PARENT_SCOPE)
  set(${out_major} "${_maj}" PARENT_SCOPE)
  set(${out_minor} "${_min}" PARENT_SCOPE)
endfunction()

string(TOUPPER "${SVPP_ENABLE_TCL}" _svpp_tcl_mode)
if(SVPP_MAS_SANDBOX)
  if(_svpp_tcl_mode MATCHES "^(ON|1|TRUE|YES)$")
    message(FATAL_ERROR
      "SVPP_ENABLE_TCL=ON is incompatible with SVPP_MAS_SANDBOX=ON "
      "(Mac App Store builds must not link Tcl.framework or Homebrew libtcl).")
  endif()
  message(STATUS "svpp: Embedded Tcl control disabled for Mac App Store sandbox (SVPP_MAS_SANDBOX=ON)")
elseif(NOT _svpp_tcl_mode MATCHES "^(OFF|0|FALSE|NO)$")
  set(_svpp_tcl_inc "")
  set(_svpp_tcl_lib "")
  set(_svpp_tcl_maj "")
  set(_svpp_tcl_min "")

  if(APPLE)
    set(_svpp_had_find_framework FALSE)
    if(DEFINED CMAKE_FIND_FRAMEWORK)
      set(_svpp_had_find_framework TRUE)
      set(_svpp_saved_find_framework "${CMAKE_FIND_FRAMEWORK}")
    endif()
    set(CMAKE_FIND_FRAMEWORK NEVER)
  endif()

  # First honor explicit user-supplied cache paths if they form a valid Tcl >= 8.6 pair.
  if(TCL_INCLUDE_PATH AND TCL_LIBRARY)
    _svpp_validate_tcl_pair("${TCL_INCLUDE_PATH}" "${TCL_LIBRARY}" _pair_ok _maj _min)
    if(_pair_ok)
      set(_svpp_tcl_inc "${TCL_INCLUDE_PATH}")
      set(_svpp_tcl_lib "${TCL_LIBRARY}")
      set(_svpp_tcl_maj "${_maj}")
      set(_svpp_tcl_min "${_min}")
    endif()
  endif()

  # Search modern Tcl 8.6 / 9.x prefixes in preference order (matching header & library per prefix).
  if(NOT _svpp_tcl_inc OR NOT _svpp_tcl_lib)
    set(_svpp_tcl_hints "")
    foreach(_p
        "$ENV{TCL_HOME}"
        "/opt/homebrew/opt/tcl-tk@8"
        "/opt/homebrew/opt/tcl-tk"
        "/usr/local/opt/tcl-tk@8"
        "/usr/local/opt/tcl-tk"
        "/opt/homebrew"
        "/usr/local"
        "/usr")
      if(_p AND EXISTS "${_p}")
        list(APPEND _svpp_tcl_hints "${_p}")
      endif()
    endforeach()
    list(REMOVE_DUPLICATES _svpp_tcl_hints)

    foreach(_hint IN LISTS _svpp_tcl_hints)
      foreach(_inc_sfx include/tcl-tk include/tcl9.1 include/tcl9.0 include/tcl8.6 include)
        if(EXISTS "${_hint}/${_inc_sfx}/tcl.h")
          _svpp_parse_tcl_header_version("${_hint}/${_inc_sfx}/tcl.h" _cmaj _cmin)
          if(NOT "${_cmaj}" STREQUAL "" AND NOT "${_cmin}" STREQUAL "" AND
             (_cmaj GREATER 8 OR (_cmaj EQUAL 8 AND _cmin GREATER_EQUAL 6)))
            if(_cmaj EQUAL 9)
              set(_cand_lib_names tcl9.1 tcl9.0 tcl91 tcl91t tcl90 tcl90t tcl)
            else()
              set(_cand_lib_names tcl8.6 tcl86 tcl86t tcl)
            endif()

            unset(_cand_lib CACHE)
            find_library(_cand_lib
              NAMES ${_cand_lib_names}
              PATHS "${_hint}"
              PATH_SUFFIXES lib lib64 lib/x86_64-linux-gnu lib/aarch64-linux-gnu
              NO_DEFAULT_PATH)
            if(_cand_lib)
              _svpp_validate_tcl_pair("${_hint}/${_inc_sfx}" "${_cand_lib}" _pair_ok _maj _min)
              if(_pair_ok)
                set(_svpp_tcl_inc "${_hint}/${_inc_sfx}")
                set(_svpp_tcl_lib "${_cand_lib}")
                set(_svpp_tcl_maj "${_maj}")
                set(_svpp_tcl_min "${_min}")
                unset(_cand_lib CACHE)
                break()
              endif()
            endif()
            unset(_cand_lib CACHE)
          endif()
        endif()
      endforeach()
      if(_svpp_tcl_inc AND _svpp_tcl_lib)
        break()
      endif()
    endforeach()
  endif()

  # Standard system fallback (still enforcing Tcl >= 8.6 and header/library major match).
  if(NOT _svpp_tcl_inc OR NOT _svpp_tcl_lib)
    unset(_fb_inc CACHE)
    unset(_fb_lib CACHE)
    find_path(_fb_inc NAMES tcl.h
      PATH_SUFFIXES include/tcl-tk include/tcl9.1 include/tcl9.0 include/tcl8.6 tcl-tk tcl9.1 tcl9.0 tcl8.6 tcl include)
    if(_fb_inc)
      _svpp_parse_tcl_header_version("${_fb_inc}/tcl.h" _fmaj _fmin)
      if(NOT "${_fmaj}" STREQUAL "" AND NOT "${_fmin}" STREQUAL "" AND
         (_fmaj GREATER 8 OR (_fmaj EQUAL 8 AND _fmin GREATER_EQUAL 6)))
        if(_fmaj EQUAL 9)
          set(_fb_names tcl9.1 tcl9.0 tcl91 tcl91t tcl90 tcl90t tcl)
        else()
          set(_fb_names tcl8.6 tcl86 tcl86t tcl)
        endif()
        find_library(_fb_lib NAMES ${_fb_names})
        if(_fb_lib)
          _svpp_validate_tcl_pair("${_fb_inc}" "${_fb_lib}" _pair_ok _maj _min)
          if(_pair_ok)
            set(_svpp_tcl_inc "${_fb_inc}")
            set(_svpp_tcl_lib "${_fb_lib}")
            set(_svpp_tcl_maj "${_maj}")
            set(_svpp_tcl_min "${_min}")
          endif()
        endif()
      endif()
    endif()
    unset(_fb_inc CACHE)
    unset(_fb_lib CACHE)
  endif()

  if(APPLE)
    if(_svpp_had_find_framework)
      set(CMAKE_FIND_FRAMEWORK "${_svpp_saved_find_framework}")
    else()
      unset(CMAKE_FIND_FRAMEWORK)
    endif()
  endif()

  if(_svpp_tcl_inc AND _svpp_tcl_lib)
    set(SVPP_HAS_TCL TRUE)
    set(SVPP_TCL_INCLUDE_DIRS "${_svpp_tcl_inc}")
    set(SVPP_TCL_LIBRARIES "${_svpp_tcl_lib}")
    get_filename_component(_svpp_tcl_lib_dir "${_svpp_tcl_lib}" DIRECTORY)
    if(_svpp_tcl_lib_dir AND EXISTS "${_svpp_tcl_lib_dir}" AND
       NOT _svpp_tcl_lib_dir MATCHES "^(/usr/lib|/System/Library)")
      set(SVPP_TCL_RPATH_DIRS "${_svpp_tcl_lib_dir}")
    endif()
    message(STATUS
      "svpp: Found Tcl ${_svpp_tcl_maj}.${_svpp_tcl_min} at ${_svpp_tcl_lib} "
      "(headers: ${_svpp_tcl_inc}, SVPP_HAS_TCL=ON)")
  elseif(_svpp_tcl_mode MATCHES "^(ON|1|TRUE|YES)$")
    message(FATAL_ERROR
      "SVPP_ENABLE_TCL=ON requested, but a matching Tcl >= 8.6 libtcl + tcl.h pair was not found "
      "(deprecated Tcl 8.5.x is unsupported).")
  else()
    message(STATUS "svpp: Tcl >= 8.6 not found (SVPP_HAS_TCL=OFF; embedded Tcl control disabled)")
  endif()
else()
  message(STATUS "svpp: Embedded Tcl control explicitly disabled (SVPP_ENABLE_TCL=OFF)")
endif()
