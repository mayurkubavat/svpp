add_library(svl_mcp STATIC
  src/server.cpp
  src/server_tools.cpp
)
add_library(svl::mcp ALIAS svl_mcp)

target_include_directories(svl_mcp
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

target_link_libraries(svl_mcp
  PUBLIC
    svl::base
    svl::frontend
    svl::sim
    svl::wavedb
    svl::query
  PRIVATE
    yyjson::yyjson
    fmt::fmt
)

svl_apply_strict_cxx(svl_mcp)
