add_library(svl_crave STATIC
  src/crave_solver.cpp
  src/crave_lower.cpp
)
add_library(svl::crave ALIAS svl_crave)

target_include_directories(svl_crave
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)

target_link_libraries(svl_crave
  PUBLIC
    svl::sim
  PRIVATE
    crave::crave
    fmt::fmt
)

target_compile_definitions(svl_crave PRIVATE SC_CPLUSPLUS=201703L)
svl_apply_adapter_cxx(svl_crave)
