add_library(
  svpp_sim STATIC
  src/vcd.cpp
  src/hvl_heap.cpp
  src/hvl_gc.cpp
  src/hvl_builtins.cpp
  src/kernel_ops.cpp
  src/kernel_pure_eval.cpp
  src/kernel_fastpath.cpp
  src/kernel_parallel.cpp
  src/ir_cache_expr_codec.cpp
  src/ir_cache_stmt_codec.cpp
  src/ir_cache_serialize.cpp
  src/ir_native_codegen.cpp
  src/ir_sec_btor2.cpp
  src/kernel_scheduler.cpp
  src/kernel_regions.cpp
  src/kernel_state.cpp
  src/clocking_runtime.cpp
  src/kernel_expr.cpp
  src/kernel_expr_4state.cpp
  src/kernel_rnm.cpp
  src/kernel_types_ext.cpp
  src/kernel_array_methods.cpp
  src/kernel_hvl.cpp
  src/kernel_crv_cov.cpp
  src/kernel_systasks.cpp
  src/kernel_file_io.cpp
  src/kernel_timescale_fmt.cpp
  src/kernel_scan.cpp
  src/kernel_stmt.cpp
  src/kernel_xprop.cpp
  src/kernel_xprop_ext.cpp
  src/kernel_gls_timing.cpp
  src/kernel_gls_tchk.cpp
  src/kernel_gls_sdf_annotate.cpp
  src/kernel_gls_waiver_solver.cpp
  src/kernel_gate_switch.cpp
  src/kernel_gate_switch_eval.cpp
  src/kernel_hvl_stmt.cpp
  src/kernel_process_ipc.cpp
  src/kernel_safety.cpp
  src/kernel_sva.cpp
  src/kernel_sva_ext.cpp
  src/kernel_sva_multiclk.cpp
  src/kernel_sva_control.cpp
  src/debug_control.cpp
  src/kernel_profiler_debug.cpp
  src/kernel_dump_tr.cpp
  src/checkpoint.cpp
  src/checkpoint_hvl.cpp
  src/code_coverage.cpp
  src/code_coverage_mcdc.cpp
  src/code_coverage_report.cpp
  src/ucis_db.cpp
  src/ucis_exclusions.cpp
  src/ucis_merge_rank.cpp
  src/dpi_export_runtime.cpp
  src/uvm_runtime.cpp)

add_library(svpp::sim ALIAS svpp_sim)

target_include_directories(
  svpp_sim
  PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
         $<INSTALL_INTERFACE:include>)

target_link_libraries(svpp_sim PUBLIC svpp::ir PRIVATE yyjson::yyjson ${CMAKE_DL_LIBS})
if(SVPP_ENABLE_PARALLEL)
  target_compile_definitions(svpp_sim PRIVATE SVPP_HAS_PARALLEL=1)
endif()
svpp_apply_strict_cxx(svpp_sim)
