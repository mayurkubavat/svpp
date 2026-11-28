add_library(svl_vpi STATIC
  src/vpi_session.cpp
  src/vpi_abi.cpp
)
add_library(svl::vpi ALIAS svl_vpi)

target_include_directories(svl_vpi
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

target_link_libraries(svl_vpi
  PUBLIC
    svl::base
    svl::ir
    svl::sim
  PRIVATE
    fmt::fmt
    ${CMAKE_DL_LIBS}
)

svl_apply_strict_cxx(svl_vpi)
