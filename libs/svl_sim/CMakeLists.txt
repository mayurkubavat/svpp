add_library(
  svl_sim STATIC
  src/vcd.cpp
  src/hvl_heap.cpp
  src/kernel_ops.cpp
  src/kernel_scheduler.cpp
  src/kernel_state.cpp
  src/kernel_expr.cpp
  src/kernel_hvl.cpp
  src/kernel_crv_cov.cpp
  src/kernel_systasks.cpp
  src/kernel_stmt.cpp
  src/kernel_sva.cpp)

add_library(svl::sim ALIAS svl_sim)

target_include_directories(
  svl_sim
  PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
         $<INSTALL_INTERFACE:include>)

target_link_libraries(svl_sim PUBLIC svl::ir)
if(SVL_ENABLE_PARALLEL)
  target_link_libraries(svl_sim PRIVATE Taskflow::Taskflow)
  target_compile_definitions(svl_sim PRIVATE SVL_HAS_TASKFLOW=1)
endif()
svl_apply_strict_cxx(svl_sim)
