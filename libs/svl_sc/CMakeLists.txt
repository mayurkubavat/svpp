add_library(svl_sc STATIC
  src/cosim.cpp
)
add_library(svl::sc ALIAS svl_sc)

target_include_directories(svl_sc
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

target_link_libraries(svl_sc
  PUBLIC
    svl::base
    svl::ir
    svl::sim
    svl::wavedb
  PRIVATE
    fmt::fmt
)

svl_apply_strict_cxx(svl_sc)
