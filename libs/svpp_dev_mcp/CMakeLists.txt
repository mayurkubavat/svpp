add_library(svpp_dev_mcp STATIC
  src/dev_mcp_server.cpp
  src/dev_mcp_session.cpp
  src/dev_mcp_rungs_0_1_2.cpp
  src/dev_mcp_rung_2.cpp
  src/dev_mcp_rungs_3_5.cpp
  src/dev_mcp_rung_6.cpp
  src/dev_mcp_rung_6_anon.cpp
)
add_library(svpp::dev_mcp ALIAS svpp_dev_mcp)

target_include_directories(svpp_dev_mcp
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

target_link_libraries(svpp_dev_mcp
  PUBLIC
    svpp::base
    svpp::frontend
    svpp::sim
    svpp::wavedb
    svpp::control
    svpp::query
    sv::syntax
    sv::sema
  PRIVATE
    yyjson::yyjson
    fmt::fmt
)

svpp_apply_strict_cxx(svpp_dev_mcp)
