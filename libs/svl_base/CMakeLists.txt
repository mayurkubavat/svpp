add_library(
  svl_base STATIC
  src/error.cpp
  src/arena.cpp
  src/logic4.cpp
  src/state_buffer.cpp
  src/ui.cpp)

add_library(svl::base ALIAS svl_base)

target_include_directories(
  svl_base
  PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
         $<INSTALL_INTERFACE:include>)

target_link_libraries(svl_base PUBLIC fmt::fmt PRIVATE yyjson::yyjson)
svl_apply_strict_cxx(svl_base)
