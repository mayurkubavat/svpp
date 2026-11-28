add_library(svpp_crave STATIC
  src/crave_solver.cpp
  src/crave_lower.cpp
)
add_library(svpp::crave ALIAS svpp_crave)

target_include_directories(svpp_crave
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)

target_link_libraries(svpp_crave
  PUBLIC
    svpp::sim
  PRIVATE
    crave::crave
    fmt::fmt
)

target_compile_definitions(svpp_crave PRIVATE SC_CPLUSPLUS=201703L)
svpp_apply_adapter_cxx(svpp_crave)
