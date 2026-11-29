add_library(svpp_sc STATIC
  src/cosim.cpp
  src/tlm_dmi.cpp
)
add_library(svpp::sc ALIAS svpp_sc)

target_include_directories(svpp_sc
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

target_link_libraries(svpp_sc
  PUBLIC
    svpp::base
    svpp::ir
    svpp::sim
    svpp::wavedb
  PRIVATE
    fmt::fmt
)

svpp_apply_strict_cxx(svpp_sc)
