add_library(svl_dpi STATIC
  src/dpi.cpp
)
add_library(svl::dpi ALIAS svl_dpi)

target_include_directories(svl_dpi
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

target_link_libraries(svl_dpi
  PUBLIC
    svl::base
    svl::ir
    svl::sim
  PRIVATE
    fmt::fmt
    ${CMAKE_DL_LIBS}
)

svl_apply_strict_cxx(svl_dpi)
