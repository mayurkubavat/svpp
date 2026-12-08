add_library(svpp_query STATIC
  src/query.cpp
)
add_library(svpp::query ALIAS svpp_query)

target_include_directories(svpp_query
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

target_link_libraries(svpp_query
  PUBLIC
    svpp::base
    svpp::ir
    svpp::sim
    svpp::wavedb
  PRIVATE
    sv::syntax
    sv::sema
    yyjson::yyjson
    fmt::fmt
)

svpp_apply_strict_cxx(svpp_query)
