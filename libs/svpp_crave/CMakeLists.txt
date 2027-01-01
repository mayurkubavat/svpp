add_library(svpp_crave STATIC
  src/crave_solver.cpp
  src/crave_solve_phases.cpp
  src/crave_template_cache.cpp
  src/crave_template_key.cpp
  src/crave_const_fold.cpp
  src/crave_expr.cpp
  src/crave_loop.cpp
  src/crave_indexed_path.cpp
  src/crave_lower.cpp
  src/crave_dynarray.cpp
  src/crave_unsat.cpp
  src/crave_canonical.cpp
  src/crave_direct_sampler.cpp
  src/crave_randc_wide.cpp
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
if(TARGET Boost::headers)
  target_link_libraries(svpp_crave PRIVATE Boost::headers)
elseif(TARGET Boost::filesystem)
  target_link_libraries(svpp_crave PRIVATE Boost::filesystem)
endif()

svpp_apply_adapter_cxx(svpp_crave)
