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
