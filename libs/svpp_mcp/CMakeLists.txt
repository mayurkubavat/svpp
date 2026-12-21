add_library(svpp_mcp STATIC
  src/server.cpp
  src/server_tools.cpp
)
add_library(svpp::mcp ALIAS svpp_mcp)

target_include_directories(svpp_mcp
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

target_link_libraries(svpp_mcp
  PUBLIC
    svpp::base
    svpp::frontend
    svpp::sim
    svpp::wavedb
    svpp::control
    svpp::query
  PRIVATE
    yyjson::yyjson
    fmt::fmt
)

svpp_apply_strict_cxx(svpp_mcp)
