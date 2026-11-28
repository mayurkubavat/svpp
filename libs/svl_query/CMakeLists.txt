add_library(svl_query STATIC
  src/query.cpp
)
add_library(svl::query ALIAS svl_query)

target_include_directories(svl_query
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

target_link_libraries(svl_query
  PUBLIC
    svl::base
    svl::ir
    svl::sim
    svl::wavedb
  PRIVATE
    yyjson::yyjson
    fmt::fmt
)

svl_apply_strict_cxx(svl_query)
