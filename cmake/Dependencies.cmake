# Native C++ dependencies: prefer system/Homebrew packages, fall back to pinned FetchContent.

include(FetchContent)

if(APPLE AND EXISTS "/opt/homebrew")
  list(PREPEND CMAKE_PREFIX_PATH "/opt/homebrew")
endif()

# 1. {fmt} — fast, type-safe text formatting.
find_package(fmt CONFIG QUIET)
if(NOT fmt_FOUND)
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

# 3. Taskflow — header-only C++20 DAG task-parallel scheduler.
if(SVL_ENABLE_PARALLEL)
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
if(SVL_BUILD_TESTS)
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
function(_svl_mark_target_system tgt)
  if(TARGET "${tgt}")
    get_target_property(_inc "${tgt}" INTERFACE_INCLUDE_DIRECTORIES)
    if(_inc)
      set_target_properties("${tgt}" PROPERTIES INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${_inc}")
    endif()
  endif()
endfunction()

# 5. Optional Accellera CRAVE (Z3 + CUDD via metaSMT) — leaf adapter svl_crave only.
set(SVL_HAS_CRAVE FALSE)
set(SVL_CRAVE_RPATH_DIRS "")
string(TOUPPER "${SVL_ENABLE_CRAVE}" _svl_crave_mode)
if(NOT _svl_crave_mode MATCHES "^(OFF|0|FALSE|NO)$")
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
    set(SVL_HAS_CRAVE TRUE)
    foreach(_t crave::crave metaSMT::metaSMT Boost::filesystem Boost::headers SystemC::systemc)
      _svl_mark_target_system("${_t}")
    endforeach()
    foreach(_rdir
        "$ENV{CRAVE_HOME}/lib"
        "$ENV{HOME}/.local/opt/accellera/crave/lib"
        "$ENV{SYSTEMC_HOME}/lib"
        "$ENV{HOME}/.local/opt/accellera/systemc/lib")
      if(EXISTS "${_rdir}")
        list(APPEND SVL_CRAVE_RPATH_DIRS "${_rdir}")
      endif()
    endforeach()
    list(REMOVE_DUPLICATES SVL_CRAVE_RPATH_DIRS)
    message(STATUS "svl: Found Accellera CRAVE at ${crave_DIR} (SVL_HAS_CRAVE=ON)")
  elseif(_svl_crave_mode MATCHES "^(ON|1|TRUE|YES)$")
    message(FATAL_ERROR "SVL_ENABLE_CRAVE=ON requested, but Accellera CRAVE package was not found.")
  else()
    message(STATUS "svl: Accellera CRAVE not found (SVL_HAS_CRAVE=OFF; CRV disabled)")
  endif()
else()
  message(STATUS "svl: Accellera CRAVE explicitly disabled (SVL_ENABLE_CRAVE=OFF)")
endif()

# 6. Optional Accellera FC4SC (header-only IEEE 1800 §19 functional coverage) — leaf adapter svl_fc4sc only.
set(SVL_HAS_FC4SC FALSE)
string(TOUPPER "${SVL_ENABLE_FC4SC}" _svl_fc4sc_mode)
if(NOT _svl_fc4sc_mode MATCHES "^(OFF|0|FALSE|NO)$")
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
    set(SVL_HAS_FC4SC TRUE)
    _svl_mark_target_system(FC4SC::fc4sc)
    message(STATUS "svl: Found Accellera FC4SC at ${FC4SC_DIR} (SVL_HAS_FC4SC=ON)")
  elseif(_svl_fc4sc_mode MATCHES "^(ON|1|TRUE|YES)$")
    message(FATAL_ERROR "SVL_ENABLE_FC4SC=ON requested, but Accellera FC4SC package was not found.")
  else()
    message(STATUS "svl: Accellera FC4SC not found (SVL_HAS_FC4SC=OFF; functional coverage disabled)")
  endif()
else()
  message(STATUS "svl: Accellera FC4SC explicitly disabled (SVL_ENABLE_FC4SC=OFF)")
endif()

# 7. Optional Accellera systemc-lp (IEEE 1801 UPF 3.1) — leaf adapter svl_lp only.
set(SVL_HAS_LP FALSE)
set(SVL_LP_RPATH_DIRS "")
set(SVL_HAS_UVM_SYSTEMC FALSE)
set(SVL_UVM_RPATH_DIRS "")
string(TOUPPER "${SVL_ENABLE_LP}" _svl_lp_mode)
if(NOT _svl_lp_mode MATCHES "^(OFF|0|FALSE|NO)$")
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
    set(SVL_HAS_LP TRUE)
    foreach(_t SystemCLP::systemc-lp SystemC::systemc)
      _svl_mark_target_system("${_t}")
    endforeach()
    foreach(_rdir
        "$ENV{SYSTEMC_LP_HOME}/lib"
        "$ENV{HOME}/.local/opt/accellera/systemc-lp/lib"
        "$ENV{SYSTEMC_HOME}/lib"
        "$ENV{HOME}/.local/opt/accellera/systemc/lib")
      if(EXISTS "${_rdir}")
        list(APPEND SVL_LP_RPATH_DIRS "${_rdir}")
      endif()
    endforeach()
    list(REMOVE_DUPLICATES SVL_LP_RPATH_DIRS)
    message(STATUS "svl: Found Accellera systemc-lp at ${SystemCLP_DIR} (SVL_HAS_LP=ON)")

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
      set(SVL_HAS_UVM_SYSTEMC TRUE)
      _svl_mark_target_system(UVMSystemC::uvm-systemc)
      foreach(_rdir
          "$ENV{UVM_SYSTEMC_HOME}/lib"
          "$ENV{HOME}/.local/opt/accellera/uvm-systemc/lib"
          ${SVL_LP_RPATH_DIRS})
        if(EXISTS "${_rdir}")
          list(APPEND SVL_UVM_RPATH_DIRS "${_rdir}")
        endif()
      endforeach()
      list(REMOVE_DUPLICATES SVL_UVM_RPATH_DIRS)
      message(STATUS "svl: Found Accellera UVM-SystemC at ${UVMSystemC_DIR} (SVL_HAS_UVM_SYSTEMC=ON)")
    endif()
  elseif(_svl_lp_mode MATCHES "^(ON|1|TRUE|YES)$")
    message(FATAL_ERROR "SVL_ENABLE_LP=ON requested, but Accellera systemc-lp package was not found.")
  else()
    message(STATUS "svl: Accellera systemc-lp not found (SVL_HAS_LP=OFF; UPF low-power disabled)")
  endif()
else()
  message(STATUS "svl: Accellera systemc-lp explicitly disabled (SVL_ENABLE_LP=OFF)")
endif()
