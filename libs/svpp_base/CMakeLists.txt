add_library(
  svpp_base STATIC
  src/error.cpp
  src/diagnostic.cpp
  src/diagnostic_render.cpp
  src/arena.cpp
  src/logic4.cpp
  src/state_buffer.cpp
  src/ui.cpp)

add_library(svpp::base ALIAS svpp_base)

target_include_directories(
  svpp_base
  PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
         $<INSTALL_INTERFACE:include>)

target_link_libraries(svpp_base PUBLIC fmt::fmt PRIVATE yyjson::yyjson)
svpp_apply_strict_cxx(svpp_base)
