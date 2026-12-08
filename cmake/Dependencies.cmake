# Native C++ dependencies: prefer system/Homebrew packages, fall back to pinned FetchContent.

include(FetchContent)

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
      GIT_TAG main
      GIT_SHALLOW TRUE
      SOURCE_SUBDIR sdk
      FIND_PACKAGE_ARGS 0.6 CONFIG)
    FetchContent_MakeAvailable(svlang)
  endif()
endif()
foreach(_sv_tgt sv::base sv::syntax sv::sema sv::query sv::ir_rtl sv::ir_power sv::kdb)
  if(NOT TARGET ${_sv_tgt})
    message(FATAL_ERROR "svpp: required target ${_sv_tgt} was not provided by svlang/c++")
  endif()
endforeach()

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

# Helper: promote an imported target's public include dirs to SYSTEM so strict
# -Werror and clang-tidy never fail on warnings inside third-party headers.
function(_svpp_mark_target_system tgt)
  if(TARGET "${tgt}")
    get_target_property(_inc "${tgt}" INTERFACE_INCLUDE_DIRECTORIES)
    if(_inc)
      set_target_properties("${tgt}" PROPERTIES INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${_inc}")
    endif()
  endif()
endfunction()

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
    set(SVPP_HAS_CRAVE TRUE)
    foreach(_t crave::crave metaSMT::metaSMT Boost::filesystem Boost::headers SystemC::systemc)
      _svpp_mark_target_system("${_t}")
    endforeach()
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
    message(FATAL_ERROR "SVPP_ENABLE_CRAVE=ON requested, but Accellera CRAVE package was not found.")
  else()
    message(STATUS "svpp: Accellera CRAVE not found (SVPP_HAS_CRAVE=OFF; CRV disabled)")
  endif()
else()
  message(STATUS "svpp: Accellera CRAVE explicitly disabled (SVPP_ENABLE_CRAVE=OFF)")
endif()

# 6. Optional Accellera FC4SC (header-only IEEE 1800 §19 functional coverage) — leaf adapter svpp_fc4sc only.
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
  if(FC4SC_FOUND AND TARGET FC4SC::fc4sc)
    set(SVPP_HAS_FC4SC TRUE)
    _svpp_mark_target_system(FC4SC::fc4sc)
    message(STATUS "svpp: Found Accellera FC4SC at ${FC4SC_DIR} (SVPP_HAS_FC4SC=ON)")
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
