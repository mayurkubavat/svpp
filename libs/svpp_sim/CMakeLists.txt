add_library(
  svpp_sim STATIC
  src/vcd.cpp
  src/hvl_heap.cpp
  src/hvl_builtins.cpp
  src/kernel_ops.cpp
  src/kernel_scheduler.cpp
  src/kernel_regions.cpp
  src/kernel_state.cpp
  src/clocking_runtime.cpp
  src/kernel_expr.cpp
  src/kernel_expr_4state.cpp
  src/kernel_types_ext.cpp
  src/kernel_array_methods.cpp
  src/kernel_hvl.cpp
  src/kernel_crv_cov.cpp
  src/kernel_systasks.cpp
  src/kernel_stmt.cpp
  src/kernel_hvl_stmt.cpp
  src/kernel_safety.cpp
  src/kernel_sva.cpp
  src/kernel_sva_ext.cpp
  src/debug_control.cpp
  src/checkpoint.cpp
  src/code_coverage.cpp
  src/code_coverage_report.cpp
  src/dpi_export_runtime.cpp
  src/uvm_runtime.cpp)

add_library(svpp::sim ALIAS svpp_sim)

target_include_directories(
  svpp_sim
  PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
         $<INSTALL_INTERFACE:include>)

target_link_libraries(svpp_sim PUBLIC svpp::ir)
if(SVPP_ENABLE_PARALLEL)
  target_link_libraries(svpp_sim PRIVATE Taskflow::Taskflow)
  target_compile_definitions(svpp_sim PRIVATE SVPP_HAS_TASKFLOW=1)
  # Taskflow v3.9 uses try/catch inside tf::Executor::_spawn; isolate -fexceptions
  # to the single scheduler translation unit that instantiates tf::Executor.
  # Under GCC -O3, libstdc++ std_function.h inlined from taskflow/core/executor.hpp
  # also triggers a false-positive -Wnull-dereference.
  set(_svpp_sched_opts "-fexceptions")
  if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    list(APPEND _svpp_sched_opts "-Wno-null-dereference")
  endif()
  set_source_files_properties(src/kernel_scheduler.cpp PROPERTIES COMPILE_OPTIONS "${_svpp_sched_opts}")
endif()
svpp_apply_strict_cxx(svpp_sim)
