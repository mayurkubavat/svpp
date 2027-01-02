include(GoogleTest)

add_executable(svpp_base_test base/svpp_base_test.cpp)
target_link_libraries(svpp_base_test PRIVATE svpp::base yyjson::yyjson GTest::gtest_main)
if(SVPP_ENABLE_PARALLEL)
  target_link_libraries(svpp_base_test PRIVATE Taskflow::Taskflow)
  target_compile_definitions(svpp_base_test PRIVATE SVPP_HAS_TASKFLOW=1)
endif()
svpp_apply_test_cxx(svpp_base_test)
gtest_discover_tests(svpp_base_test)

add_executable(svpp_cache_test cache/svpp_cache_test.cpp)
target_link_libraries(svpp_cache_test PRIVATE svpp::cache GTest::gtest_main)
svpp_apply_test_cxx(svpp_cache_test)
gtest_discover_tests(svpp_cache_test)

add_executable(svpp_lang_test lang/svpp_lang_test.cpp)
target_link_libraries(svpp_lang_test PRIVATE sv::sema sv::syntax svpp::frontend GTest::gtest_main)
target_compile_definitions(svpp_lang_test PRIVATE SVPP_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
svpp_apply_test_cxx(svpp_lang_test)
gtest_discover_tests(svpp_lang_test)

add_executable(svpp_fuzz_regression_test fuzz/svpp_fuzz_regression_test.cpp)
target_link_libraries(svpp_fuzz_regression_test PRIVATE sv::sema sv::syntax svpp::frontend svpp::wavedb GTest::gtest_main)
svpp_apply_test_cxx(svpp_fuzz_regression_test)
gtest_discover_tests(svpp_fuzz_regression_test)

add_executable(svpp_sim_test sim/svpp_sim_test.cpp)
target_link_libraries(svpp_sim_test PRIVATE svpp::frontend svpp::sim GTest::gtest_main)
svpp_apply_test_cxx(svpp_sim_test)
gtest_discover_tests(svpp_sim_test)

add_executable(svpp_inside_runtime_test sim/svpp_inside_runtime_test.cpp)
target_link_libraries(svpp_inside_runtime_test PRIVATE svpp::frontend svpp::sim GTest::gtest_main)
svpp_apply_test_cxx(svpp_inside_runtime_test)
gtest_discover_tests(svpp_inside_runtime_test)

add_executable(svpp_hvl_test sim/svpp_hvl_test.cpp)
target_link_libraries(svpp_hvl_test PRIVATE svpp::frontend svpp::sim GTest::gtest_main)
svpp_apply_test_cxx(svpp_hvl_test)
gtest_discover_tests(svpp_hvl_test)

add_executable(svpp_process_ipc_test sim/svpp_process_ipc_test.cpp)
target_link_libraries(svpp_process_ipc_test PRIVATE svpp::frontend svpp::sim GTest::gtest_main)
svpp_apply_test_cxx(svpp_process_ipc_test)
gtest_discover_tests(svpp_process_ipc_test)

add_executable(svpp_blocking_intra_delay_test sim/svpp_blocking_intra_delay_test.cpp)
target_link_libraries(svpp_blocking_intra_delay_test PRIVATE svpp::frontend svpp::sim GTest::gtest_main)
svpp_apply_test_cxx(svpp_blocking_intra_delay_test)
gtest_discover_tests(svpp_blocking_intra_delay_test)

add_executable(svpp_xprop_test sim/svpp_xprop_test.cpp)
target_link_libraries(svpp_xprop_test PRIVATE svpp::frontend svpp::sim svpp::wavedb GTest::gtest_main)
svpp_apply_test_cxx(svpp_xprop_test)
gtest_discover_tests(svpp_xprop_test)

add_executable(svpp_sva_test sim/svpp_sva_test.cpp)
target_link_libraries(svpp_sva_test PRIVATE svpp::frontend svpp::sim svpp::wavedb GTest::gtest_main)
svpp_apply_test_cxx(svpp_sva_test)
gtest_discover_tests(svpp_sva_test)

add_executable(svpp_sched_sva_ieee_test sim/svpp_sched_sva_ieee_test.cpp)
target_link_libraries(svpp_sched_sva_ieee_test PRIVATE svpp::frontend svpp::sim svpp::wavedb GTest::gtest_main)
svpp_apply_test_cxx(svpp_sched_sva_ieee_test)
gtest_discover_tests(svpp_sched_sva_ieee_test)

add_executable(svpp_sva_runtime_control_test
  sim/svpp_sva_control_vacuity_test.cpp
  sim/svpp_sva_abort_expect_checker_test.cpp)
target_link_libraries(svpp_sva_runtime_control_test PRIVATE svpp::frontend svpp::sim GTest::gtest_main)
svpp_apply_test_cxx(svpp_sva_runtime_control_test)
gtest_discover_tests(svpp_sva_runtime_control_test)

add_executable(svpp_sva_fastpath_test sim/svpp_sva_fastpath_test.cpp)
target_link_libraries(svpp_sva_fastpath_test PRIVATE svpp::frontend svpp::sim GTest::gtest_main)
svpp_apply_test_cxx(svpp_sva_fastpath_test)
gtest_discover_tests(svpp_sva_fastpath_test)

add_executable(svpp_packed_hvl_test sim/svpp_packed_hvl_test.cpp)
target_link_libraries(svpp_packed_hvl_test PRIVATE svpp::frontend svpp::sim GTest::gtest_main)
svpp_apply_test_cxx(svpp_packed_hvl_test)
gtest_discover_tests(svpp_packed_hvl_test)

add_executable(svpp_sim_perf_memory_test sim/svpp_sim_perf_memory_test.cpp)
target_link_libraries(svpp_sim_perf_memory_test PRIVATE svpp::base svpp::ir svpp::frontend svpp::sim yyjson::yyjson GTest::gtest_main)
svpp_apply_test_cxx(svpp_sim_perf_memory_test)
gtest_discover_tests(svpp_sim_perf_memory_test)

add_executable(svpp_ir_cache_gls_gateswitch_test sim/svpp_ir_cache_gls_gateswitch_test.cpp)
target_link_libraries(svpp_ir_cache_gls_gateswitch_test PRIVATE svpp::frontend svpp::sim GTest::gtest_main)
svpp_apply_test_cxx(svpp_ir_cache_gls_gateswitch_test)
gtest_discover_tests(svpp_ir_cache_gls_gateswitch_test)

add_executable(svpp_ir_pack_mmap_test sim/svpp_ir_pack_mmap_test.cpp)
target_link_libraries(svpp_ir_pack_mmap_test PRIVATE svpp::cache svpp::ir svpp::frontend svpp::sim GTest::gtest_main)
svpp_apply_test_cxx(svpp_ir_pack_mmap_test)
gtest_discover_tests(svpp_ir_pack_mmap_test)

add_executable(svpp_msie_split_test sim/svpp_msie_split_test.cpp)
target_link_libraries(svpp_msie_split_test PRIVATE
  svpp::cache svpp::ir svpp::frontend svpp::sim yyjson::yyjson GTest::gtest_main)
target_compile_definitions(svpp_msie_split_test PRIVATE
  SVPP_CLI_BIN_PATH="$<TARGET_FILE:svpp>"
)
add_dependencies(svpp_msie_split_test svpp)
svpp_apply_test_cxx(svpp_msie_split_test)
gtest_discover_tests(svpp_msie_split_test)

add_executable(svpp_ir_partition_cache_test sim/svpp_ir_partition_cache_test.cpp)
target_link_libraries(svpp_ir_partition_cache_test PRIVATE
  svpp::cache svpp::ir svpp::frontend svpp::sim yyjson::yyjson GTest::gtest_main)
target_compile_definitions(svpp_ir_partition_cache_test PRIVATE
  SVPP_CLI_BIN_PATH="$<TARGET_FILE:svpp>"
)
add_dependencies(svpp_ir_partition_cache_test svpp)
svpp_apply_test_cxx(svpp_ir_partition_cache_test)
gtest_discover_tests(svpp_ir_partition_cache_test)

add_executable(svpp_frontend_types_arrays_ieee_test sim/svpp_frontend_types_arrays_ieee_test.cpp)
target_link_libraries(svpp_frontend_types_arrays_ieee_test PRIVATE svpp::frontend svpp::sim GTest::gtest_main)
if(SVPP_HAS_FC4SC)
  target_link_libraries(svpp_frontend_types_arrays_ieee_test PRIVATE svpp::fc4sc)
  target_compile_definitions(svpp_frontend_types_arrays_ieee_test PRIVATE SVPP_HAS_FC4SC=1)
endif()
if(SVPP_HAS_CRAVE)
  target_link_libraries(svpp_frontend_types_arrays_ieee_test PRIVATE svpp::crave)
  target_compile_definitions(svpp_frontend_types_arrays_ieee_test PRIVATE SVPP_HAS_CRAVE=1)
endif()
svpp_apply_test_cxx(svpp_frontend_types_arrays_ieee_test)
gtest_discover_tests(svpp_frontend_types_arrays_ieee_test)

add_executable(svpp_clocking_events_fmt_ieee_test sim/svpp_clocking_events_fmt_ieee_test.cpp)
target_link_libraries(svpp_clocking_events_fmt_ieee_test PRIVATE svpp::frontend svpp::sim GTest::gtest_main)
svpp_apply_test_cxx(svpp_clocking_events_fmt_ieee_test)
gtest_discover_tests(svpp_clocking_events_fmt_ieee_test)

add_executable(svpp_template_bytecode_test sim/svpp_template_bytecode_test.cpp)
target_include_directories(svpp_template_bytecode_test PRIVATE "${CMAKE_SOURCE_DIR}/libs/svpp_sim/src")
target_link_libraries(svpp_template_bytecode_test PRIVATE svpp::frontend svpp::sim GTest::gtest_main)
svpp_apply_test_cxx(svpp_template_bytecode_test)
gtest_discover_tests(svpp_template_bytecode_test)

add_executable(svpp_native_template_codegen_test sim/svpp_native_template_codegen_test.cpp)
target_link_libraries(svpp_native_template_codegen_test PRIVATE svpp::frontend svpp::sim svpp::dpi GTest::gtest_main)
svpp_apply_test_cxx(svpp_native_template_codegen_test)
gtest_discover_tests(svpp_native_template_codegen_test)

add_executable(svpp_native_so_cache_test sim/svpp_native_so_cache_test.cpp)
target_link_libraries(svpp_native_so_cache_test PRIVATE svpp::frontend svpp::sim svpp::dpi svpp::cache GTest::gtest_main)
svpp_apply_test_cxx(svpp_native_so_cache_test)
gtest_discover_tests(svpp_native_so_cache_test)

add_executable(svpp_derived_exec_cache_test cache/svpp_derived_exec_cache_test.cpp)
target_link_libraries(svpp_derived_exec_cache_test PRIVATE svpp::cache GTest::gtest_main)
svpp_apply_test_cxx(svpp_derived_exec_cache_test)
gtest_discover_tests(svpp_derived_exec_cache_test)

add_executable(svpp_derived_exec_diff_test sim/svpp_derived_exec_diff_test.cpp)
target_link_libraries(svpp_derived_exec_diff_test PRIVATE
  svpp::base svpp::cache svpp::ir svpp::frontend svpp::sim GTest::gtest_main)
svpp_apply_test_cxx(svpp_derived_exec_diff_test)
gtest_discover_tests(svpp_derived_exec_diff_test)

add_executable(svpp_sched_force_program_test
  sim/svpp_program_force_release_test.cpp
  sim/svpp_force_clocking_waitorder_test.cpp)
target_link_libraries(svpp_sched_force_program_test PRIVATE svpp::frontend svpp::sim GTest::gtest_main)
svpp_apply_test_cxx(svpp_sched_force_program_test)
gtest_discover_tests(svpp_sched_force_program_test)

add_executable(svpp_real_ip_uvm_gate_test sim/svpp_real_ip_uvm_gate_test.cpp)
target_link_libraries(svpp_real_ip_uvm_gate_test PRIVATE svpp::frontend svpp::sim GTest::gtest_main)
svpp_apply_test_cxx(svpp_real_ip_uvm_gate_test)
gtest_discover_tests(svpp_real_ip_uvm_gate_test)

add_executable(svpp_runtime_safety_test sim/svpp_runtime_safety_test.cpp)
target_link_libraries(svpp_runtime_safety_test PRIVATE svpp::frontend svpp::sim GTest::gtest_main)
target_compile_definitions(svpp_runtime_safety_test PRIVATE SVPP_CLI_BIN_PATH="$<TARGET_FILE:svpp>")
if(SVPP_HAS_FC4SC)
  target_compile_definitions(svpp_runtime_safety_test PRIVATE SVPP_HAS_FC4SC=1)
endif()
add_dependencies(svpp_runtime_safety_test svpp)
svpp_apply_test_cxx(svpp_runtime_safety_test)
gtest_discover_tests(svpp_runtime_safety_test)

add_executable(svpp_soak_test sim/svpp_soak_test.cpp)
target_link_libraries(svpp_soak_test PRIVATE svpp::frontend svpp::sim svpp::wavedb GTest::gtest_main)
if(SVPP_HAS_CRAVE)
  target_link_libraries(svpp_soak_test PRIVATE svpp::crave)
  target_compile_definitions(svpp_soak_test PRIVATE SVPP_HAS_CRAVE=1)
  if(SVPP_CRAVE_RPATH_DIRS)
    set_target_properties(svpp_soak_test PROPERTIES BUILD_RPATH "${SVPP_CRAVE_RPATH_DIRS}")
  endif()
endif()
svpp_apply_test_cxx(svpp_soak_test)
gtest_discover_tests(svpp_soak_test)

add_executable(svpp_c4_test wavedb/svpp_c4_test.cpp)
target_link_libraries(svpp_c4_test PRIVATE svpp::frontend svpp::sim svpp::wavedb svpp::query svpp::mcp svpp::ai GTest::gtest_main)
svpp_apply_test_cxx(svpp_c4_test)
gtest_discover_tests(svpp_c4_test)

add_executable(svpp_wavedb_cap_test wavedb/svpp_wavedb_cap_test.cpp)
target_link_libraries(svpp_wavedb_cap_test PRIVATE svpp::frontend svpp::sim svpp::wavedb GTest::gtest_main)
target_compile_definitions(svpp_wavedb_cap_test PRIVATE SVPP_CLI_BIN_PATH="$<TARGET_FILE:svpp>")
add_dependencies(svpp_wavedb_cap_test svpp)
svpp_apply_test_cxx(svpp_wavedb_cap_test)
gtest_discover_tests(svpp_wavedb_cap_test)

add_executable(svpp_fst_test wavedb/svpp_fst_test.cpp)
target_link_libraries(svpp_fst_test PRIVATE svpp::frontend svpp::sim svpp::wavedb GTest::gtest_main)
svpp_apply_test_cxx(svpp_fst_test)
gtest_discover_tests(svpp_fst_test)

# Milestone C5: compiled-C DPI-C & VPI shared library fixtures + co-sim GoogleTest suite
add_library(svpp_dpi_sample_lib MODULE cosim/dpi_sample_lib.c)
target_include_directories(svpp_dpi_sample_lib PRIVATE "${CMAKE_SOURCE_DIR}/libs/svpp_dpi/include")
if(APPLE)
  target_link_options(svpp_dpi_sample_lib PRIVATE "-Wl,-undefined,dynamic_lookup")
endif()

add_library(svpp_vpi_sample_plugin MODULE cosim/vpi_sample_plugin.c)
target_include_directories(svpp_vpi_sample_plugin PRIVATE "${CMAKE_SOURCE_DIR}/libs/svpp_vpi/include")
if(APPLE)
  target_link_options(svpp_vpi_sample_plugin PRIVATE "-Wl,-undefined,dynamic_lookup")
endif()

add_executable(svpp_c5_test cosim/svpp_c5_test.cpp)
target_link_libraries(svpp_c5_test PRIVATE svpp::frontend svpp::sim svpp::sc svpp::dpi svpp::vpi GTest::gtest_main)
set_target_properties(svpp_c5_test PROPERTIES ENABLE_EXPORTS ON)
target_compile_definitions(svpp_c5_test PRIVATE
  SVPP_DPI_SAMPLE_LIB_PATH="$<TARGET_FILE:svpp_dpi_sample_lib>"
  SVPP_VPI_SAMPLE_PLUGIN_PATH="$<TARGET_FILE:svpp_vpi_sample_plugin>"
)
add_dependencies(svpp_c5_test svpp_dpi_sample_lib svpp_vpi_sample_plugin)
svpp_apply_test_cxx(svpp_c5_test)
gtest_discover_tests(svpp_c5_test)

# IEEE Track 2: §35 DPI-C completeness suite
add_library(svpp_dpi_track2_lib MODULE dpi/dpi_track2_lib.c)
target_include_directories(svpp_dpi_track2_lib PRIVATE "${CMAKE_SOURCE_DIR}/libs/svpp_dpi/include")
if(APPLE)
  target_link_options(svpp_dpi_track2_lib PRIVATE "-Wl,-undefined,dynamic_lookup")
endif()

add_library(svpp_dpi_extern_export_lib MODULE dpi/dpi_extern_export_lib.c)
target_include_directories(svpp_dpi_extern_export_lib PRIVATE "${CMAKE_SOURCE_DIR}/libs/svpp_dpi/include")
if(APPLE)
  target_link_options(svpp_dpi_extern_export_lib PRIVATE "-Wl,-undefined,dynamic_lookup")
endif()

add_executable(svpp_dpi_track2_test dpi/svpp_dpi_track2_test.cpp)
target_link_libraries(svpp_dpi_track2_test PRIVATE svpp::frontend svpp::sim svpp::dpi GTest::gtest_main)
set_target_properties(svpp_dpi_track2_test PROPERTIES ENABLE_EXPORTS ON)
target_compile_definitions(svpp_dpi_track2_test PRIVATE
  SVPP_DPI_TRACK2_LIB_PATH="$<TARGET_FILE:svpp_dpi_track2_lib>"
  SVPP_DPI_EXTERN_EXPORT_LIB_PATH="$<TARGET_FILE:svpp_dpi_extern_export_lib>"
  SVPP_CLI_BIN_PATH="$<TARGET_FILE:svpp>"
)
add_dependencies(svpp_dpi_track2_test svpp_dpi_track2_lib svpp_dpi_extern_export_lib svpp)
svpp_apply_test_cxx(svpp_dpi_track2_test)
gtest_discover_tests(svpp_dpi_track2_test)

add_library(svpp_dpi_vpi_ext_lib MODULE dpi/dpi_vpi_ext_lib.c)
target_include_directories(svpp_dpi_vpi_ext_lib PRIVATE
  "${CMAKE_SOURCE_DIR}/libs/svpp_dpi/include"
  "${CMAKE_SOURCE_DIR}/libs/svpp_vpi/include/svpp/vpi"
)
if(APPLE)
  target_link_options(svpp_dpi_vpi_ext_lib PRIVATE "-Wl,-undefined,dynamic_lookup")
endif()

add_executable(svpp_dpi_vpi_ext_test dpi/svpp_dpi_vpi_ext_test.cpp)
target_link_libraries(svpp_dpi_vpi_ext_test PRIVATE svpp::frontend svpp::sim svpp::dpi svpp::vpi GTest::gtest_main)
set_target_properties(svpp_dpi_vpi_ext_test PROPERTIES ENABLE_EXPORTS ON)
target_compile_definitions(svpp_dpi_vpi_ext_test PRIVATE
  SVPP_DPI_VPI_EXT_LIB_PATH="$<TARGET_FILE:svpp_dpi_vpi_ext_lib>"
  SVPP_CLI_BIN_PATH="$<TARGET_FILE:svpp>"
)
add_dependencies(svpp_dpi_vpi_ext_test svpp_dpi_vpi_ext_lib svpp)
svpp_apply_test_cxx(svpp_dpi_vpi_ext_test)
gtest_discover_tests(svpp_dpi_vpi_ext_test)

# IEEE Track 2: §36-§38 VPI completeness suite
add_library(svpp_vpi_track2_plugin MODULE vpi/vpi_track2_plugin.c)
target_include_directories(svpp_vpi_track2_plugin PRIVATE "${CMAKE_SOURCE_DIR}/libs/svpp_vpi/include")
if(APPLE)
  target_link_options(svpp_vpi_track2_plugin PRIVATE "-Wl,-undefined,dynamic_lookup")
endif()

add_executable(svpp_vpi_track2_test vpi/svpp_vpi_track2_test.cpp)
target_link_libraries(svpp_vpi_track2_test PRIVATE svpp::frontend svpp::sim svpp::vpi GTest::gtest_main)
set_target_properties(svpp_vpi_track2_test PROPERTIES ENABLE_EXPORTS ON)
target_compile_definitions(svpp_vpi_track2_test PRIVATE
  SVPP_VPI_TRACK2_PLUGIN_PATH="$<TARGET_FILE:svpp_vpi_track2_plugin>"
)
add_dependencies(svpp_vpi_track2_test svpp_vpi_track2_plugin)
svpp_apply_test_cxx(svpp_vpi_track2_test)
gtest_discover_tests(svpp_vpi_track2_test)

# IEEE Track 2: IEEE 1666 SystemC TLM-2.0 DMI, QuantumKeeper & Multi-Clock Stress suite
add_executable(svpp_sc_track2_test sc/svpp_sc_track2_test.cpp)
target_link_libraries(svpp_sc_track2_test PRIVATE svpp::frontend svpp::sim svpp::sc GTest::gtest_main)
svpp_apply_test_cxx(svpp_sc_track2_test)
gtest_discover_tests(svpp_sc_track2_test)

add_executable(svpp_hvl_v06_test sim/svpp_hvl_v06_test.cpp)
target_link_libraries(svpp_hvl_v06_test PRIVATE svpp::frontend svpp::sim GTest::gtest_main)
svpp_apply_test_cxx(svpp_hvl_v06_test)
gtest_discover_tests(svpp_hvl_v06_test)

add_executable(svpp_types_expr_ieee_test sim/svpp_types_expr_ieee_test.cpp)
target_link_libraries(svpp_types_expr_ieee_test PRIVATE svpp::frontend svpp::sim GTest::gtest_main)
svpp_apply_test_cxx(svpp_types_expr_ieee_test)
gtest_discover_tests(svpp_types_expr_ieee_test)

add_executable(svpp_ieee_clauses_test sim/svpp_ieee_clauses_test.cpp)
target_link_libraries(svpp_ieee_clauses_test PRIVATE svpp::frontend svpp::sim GTest::gtest_main)
if(SVPP_HAS_CRAVE)
  target_compile_definitions(svpp_ieee_clauses_test PRIVATE SVPP_HAS_CRAVE=1)
endif()
svpp_apply_test_cxx(svpp_ieee_clauses_test)
gtest_discover_tests(svpp_ieee_clauses_test)

add_executable(svpp_expr_4state_oracle_test sim/svpp_expr_4state_oracle_test.cpp)
target_link_libraries(svpp_expr_4state_oracle_test PRIVATE svpp::frontend svpp::sim GTest::gtest_main)
target_compile_definitions(
  svpp_expr_4state_oracle_test
  PRIVATE SVPP_EXPR_4STATE_DIR="${CMAKE_SOURCE_DIR}/tests/compliance/expr_4state")
svpp_apply_test_cxx(svpp_expr_4state_oracle_test)
gtest_discover_tests(svpp_expr_4state_oracle_test)

add_executable(svpp_track2_integration_test sim/svpp_track2_integration_test.cpp)
target_link_libraries(svpp_track2_integration_test PRIVATE svpp::frontend svpp::sim svpp::dpi svpp::sc GTest::gtest_main)
set_target_properties(svpp_track2_integration_test PROPERTIES ENABLE_EXPORTS ON)
svpp_apply_test_cxx(svpp_track2_integration_test)
gtest_discover_tests(svpp_track2_integration_test)

add_executable(svpp_clocking_bind_test sim/svpp_clocking_bind_test.cpp)
target_link_libraries(svpp_clocking_bind_test PRIVATE svpp::frontend svpp::sim GTest::gtest_main)
target_compile_definitions(svpp_clocking_bind_test PRIVATE SVPP_SHARE_DIR="${CMAKE_SOURCE_DIR}/share")
svpp_apply_test_cxx(svpp_clocking_bind_test)
gtest_discover_tests(svpp_clocking_bind_test)

add_executable(svpp_debug_force_test sim/svpp_debug_force_test.cpp)
target_link_libraries(svpp_debug_force_test PRIVATE svpp::frontend svpp::sim GTest::gtest_main)
svpp_apply_test_cxx(svpp_debug_force_test)
gtest_discover_tests(svpp_debug_force_test)

add_executable(svpp_checkpoint_test sim/svpp_checkpoint_test.cpp)
target_link_libraries(svpp_checkpoint_test PRIVATE svpp::frontend svpp::sim GTest::gtest_main)
svpp_apply_test_cxx(svpp_checkpoint_test)
gtest_discover_tests(svpp_checkpoint_test)

add_executable(svpp_ism_lifecycle_test sim/svpp_ism_lifecycle_test.cpp)
target_link_libraries(svpp_ism_lifecycle_test PRIVATE svpp::frontend svpp::sim GTest::gtest_main)
svpp_apply_test_cxx(svpp_ism_lifecycle_test)
gtest_discover_tests(svpp_ism_lifecycle_test)

add_executable(svpp_code_cov_test sim/svpp_code_cov_test.cpp)
target_link_libraries(svpp_code_cov_test PRIVATE svpp::frontend svpp::sim yyjson::yyjson GTest::gtest_main)
target_compile_definitions(svpp_code_cov_test PRIVATE SVPP_CLI_BIN_PATH="$<TARGET_FILE:svpp>")
if(SVPP_HAS_FC4SC)
  target_link_libraries(svpp_code_cov_test PRIVATE svpp::fc4sc)
  target_compile_definitions(svpp_code_cov_test PRIVATE SVPP_HAS_FC4SC=1)
endif()
add_dependencies(svpp_code_cov_test svpp)
svpp_apply_test_cxx(svpp_code_cov_test)
gtest_discover_tests(svpp_code_cov_test)

add_executable(svpp_code_cov_metrics_test sim/svpp_code_cov_metrics_test.cpp)
target_link_libraries(svpp_code_cov_metrics_test PRIVATE svpp::frontend svpp::sim yyjson::yyjson GTest::gtest_main)
svpp_apply_test_cxx(svpp_code_cov_metrics_test)
gtest_discover_tests(svpp_code_cov_metrics_test)

add_executable(svpp_uvm_native_test sim/svpp_uvm_native_test.cpp)
target_link_libraries(svpp_uvm_native_test PRIVATE svpp::frontend svpp::sim GTest::gtest_main)
target_compile_definitions(svpp_uvm_native_test PRIVATE
  SVPP_SHARE_DIR="${CMAKE_SOURCE_DIR}/share"
  SVPP_CLI_BIN_PATH="$<TARGET_FILE:svpp>"
)
add_dependencies(svpp_uvm_native_test svpp)
svpp_apply_test_cxx(svpp_uvm_native_test)
gtest_discover_tests(svpp_uvm_native_test)

add_executable(svpp_uvm12_compliance_test
  sim/svpp_uvm12_compliance_test.cpp
  sim/svpp_uvm12_ral_arb_test.cpp)
target_link_libraries(svpp_uvm12_compliance_test PRIVATE svpp::frontend svpp::sim GTest::gtest_main)
target_compile_definitions(svpp_uvm12_compliance_test PRIVATE
  SVPP_SHARE_DIR="${CMAKE_SOURCE_DIR}/share"
)
svpp_apply_test_cxx(svpp_uvm12_compliance_test)
gtest_discover_tests(svpp_uvm12_compliance_test)

add_executable(svpp_ieee_gotchas_test sim/svpp_ieee_gotchas_test.cpp)
target_link_libraries(svpp_ieee_gotchas_test PRIVATE svpp::frontend svpp::sim GTest::gtest_main)
target_compile_definitions(svpp_ieee_gotchas_test PRIVATE
  SVPP_SHARE_DIR="${CMAKE_SOURCE_DIR}/share"
  SVPP_CLI_BIN_PATH="$<TARGET_FILE:svpp>"
)
add_dependencies(svpp_ieee_gotchas_test svpp)
svpp_apply_test_cxx(svpp_ieee_gotchas_test)
gtest_discover_tests(svpp_ieee_gotchas_test)

add_executable(svpp_c6_studio_test studio/svpp_c6_studio_test.cpp)
target_link_libraries(svpp_c6_studio_test PRIVATE svpp::studio_core GTest::gtest_main)
target_compile_definitions(svpp_c6_studio_test PRIVATE
  SVPP_STUDIO_DIST_DIR="${CMAKE_SOURCE_DIR}/apps/svpp-studio/dist"
)
svpp_apply_test_cxx(svpp_c6_studio_test)
gtest_discover_tests(svpp_c6_studio_test)

add_executable(svpp_wcp_cli_test studio/svpp_wcp_cli_test.cpp)
target_link_libraries(svpp_wcp_cli_test PRIVATE svpp::studio_core yyjson::yyjson GTest::gtest_main)
target_compile_definitions(svpp_wcp_cli_test PRIVATE
  SVPP_STUDIO_DIST_DIR="${CMAKE_SOURCE_DIR}/apps/svpp-studio/dist"
  SVPP_CLI_BIN_PATH="$<TARGET_FILE:svpp>"
)
add_dependencies(svpp_wcp_cli_test svpp)
svpp_apply_test_cxx(svpp_wcp_cli_test)
gtest_discover_tests(svpp_wcp_cli_test)

add_executable(svpp_studio_reliability_test studio/svpp_studio_reliability_test.cpp)
target_link_libraries(svpp_studio_reliability_test PRIVATE svpp::studio_core yyjson::yyjson GTest::gtest_main)
target_compile_definitions(svpp_studio_reliability_test PRIVATE
  SVPP_STUDIO_DIST_DIR="${CMAKE_SOURCE_DIR}/apps/svpp-studio/dist"
  SVPP_STUDIO_CONTRACT_FIXTURE_PATH="${CMAKE_SOURCE_DIR}/apps/svpp-studio/src/__tests__/fixtures/cpp_host_contracts.json"
)
svpp_apply_test_cxx(svpp_studio_reliability_test)
gtest_discover_tests(svpp_studio_reliability_test)

add_executable(svpp_studio_copilot_test studio/svpp_studio_copilot_test.cpp)
target_link_libraries(svpp_studio_copilot_test PRIVATE svpp::studio_core yyjson::yyjson GTest::gtest_main)
target_compile_definitions(svpp_studio_copilot_test PRIVATE
  SVPP_STUDIO_DIST_DIR="${CMAKE_SOURCE_DIR}/apps/svpp-studio/dist"
)
svpp_apply_test_cxx(svpp_studio_copilot_test)
gtest_discover_tests(svpp_studio_copilot_test)

add_executable(svpp_mas_readiness_test studio/svpp_mas_readiness_test.cpp)
target_link_libraries(svpp_mas_readiness_test PRIVATE svpp::studio_core yyjson::yyjson GTest::gtest_main)
target_compile_definitions(svpp_mas_readiness_test PRIVATE
  SVPP_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
  SVPP_STUDIO_DIST_DIR="${CMAKE_SOURCE_DIR}/apps/svpp-studio/dist"
)
svpp_apply_test_cxx(svpp_mas_readiness_test)
gtest_discover_tests(svpp_mas_readiness_test)

add_executable(svpp_cli_test cli/svpp_cli_test.cpp)
target_link_libraries(svpp_cli_test PRIVATE svpp::vpi yyjson::yyjson GTest::gtest_main)
target_compile_definitions(svpp_cli_test PRIVATE
  SVPP_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
  SVPP_CLI_BIN_PATH="$<TARGET_FILE:svpp>"
  SVPP_DPI_SAMPLE_LIB_PATH="$<TARGET_FILE:svpp_dpi_sample_lib>"
  SVPP_VPI_SAMPLE_PLUGIN_PATH="$<TARGET_FILE:svpp_vpi_sample_plugin>"
)
if(SVPP_HAS_CRAVE)
  target_compile_definitions(svpp_cli_test PRIVATE SVPP_HAS_CRAVE=1)
endif()
if(SVPP_HAS_FC4SC)
  target_compile_definitions(svpp_cli_test PRIVATE SVPP_HAS_FC4SC=1)
endif()
add_dependencies(svpp_cli_test svpp svpp_dpi_sample_lib svpp_vpi_sample_plugin)
svpp_apply_test_cxx(svpp_cli_test)
gtest_discover_tests(svpp_cli_test)

add_executable(svpp_cli_parity_test cli/svpp_cli_parity_test.cpp)
target_link_libraries(svpp_cli_parity_test PRIVATE svpp::vpi yyjson::yyjson GTest::gtest_main)
target_compile_definitions(svpp_cli_parity_test PRIVATE
  SVPP_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
  SVPP_CLI_BIN_PATH="$<TARGET_FILE:svpp>"
  SVPP_DPI_SAMPLE_LIB_PATH="$<TARGET_FILE:svpp_dpi_sample_lib>"
  SVPP_VPI_SAMPLE_PLUGIN_PATH="$<TARGET_FILE:svpp_vpi_sample_plugin>"
)
if(SVPP_HAS_CRAVE)
  target_compile_definitions(svpp_cli_parity_test PRIVATE SVPP_HAS_CRAVE=1)
endif()
if(SVPP_HAS_FC4SC)
  target_compile_definitions(svpp_cli_parity_test PRIVATE SVPP_HAS_FC4SC=1)
endif()
if(SVPP_HAS_LP)
  target_compile_definitions(svpp_cli_parity_test PRIVATE SVPP_HAS_LP=1)
endif()
if(SVPP_HAS_TCL)
  target_compile_definitions(svpp_cli_parity_test PRIVATE SVPP_HAS_TCL=1)
endif()
add_dependencies(svpp_cli_parity_test svpp svpp_dpi_sample_lib svpp_vpi_sample_plugin)
svpp_apply_test_cxx(svpp_cli_parity_test)
gtest_discover_tests(svpp_cli_parity_test)

if(SVPP_HAS_CRAVE)
  add_executable(svpp_crave_test crv_cov/svpp_crave_test.cpp)
  target_link_libraries(svpp_crave_test PRIVATE svpp::frontend svpp::sim svpp::crave GTest::gtest_main)
  if(SVPP_CRAVE_RPATH_DIRS)
    set_target_properties(svpp_crave_test PROPERTIES BUILD_RPATH "${SVPP_CRAVE_RPATH_DIRS}")
  endif()
  svpp_apply_test_cxx(svpp_crave_test)
  gtest_discover_tests(svpp_crave_test)

  add_executable(svpp_crave_diff_test crv_cov/svpp_crave_diff_test.cpp)
  target_link_libraries(svpp_crave_diff_test PRIVATE svpp::frontend svpp::sim svpp::crave GTest::gtest_main)
  if(SVPP_CRAVE_RPATH_DIRS)
    set_target_properties(svpp_crave_diff_test PROPERTIES BUILD_RPATH "${SVPP_CRAVE_RPATH_DIRS}")
  endif()
  svpp_apply_test_cxx(svpp_crave_diff_test)
  gtest_discover_tests(svpp_crave_diff_test)

  add_executable(svpp_crv_ieee_test crv_cov/svpp_crv_ieee_test.cpp)
  target_link_libraries(svpp_crv_ieee_test PRIVATE svpp::frontend svpp::sim svpp::crave GTest::gtest_main)
  if(SVPP_CRAVE_RPATH_DIRS)
    set_target_properties(svpp_crv_ieee_test PROPERTIES BUILD_RPATH "${SVPP_CRAVE_RPATH_DIRS}")
  endif()
  svpp_apply_test_cxx(svpp_crv_ieee_test)
  gtest_discover_tests(svpp_crv_ieee_test)

  add_executable(svpp_crv_ext_test crv_cov/svpp_crv_ext_test.cpp)
  target_link_libraries(svpp_crv_ext_test PRIVATE svpp::frontend svpp::sim svpp::crave GTest::gtest_main)
  if(SVPP_CRAVE_RPATH_DIRS)
    set_target_properties(svpp_crv_ext_test PROPERTIES BUILD_RPATH "${SVPP_CRAVE_RPATH_DIRS}")
  endif()
  svpp_apply_test_cxx(svpp_crv_ext_test)
  gtest_discover_tests(svpp_crv_ext_test)

  add_executable(svpp_crv_rng_stability_test
    crv_cov/svpp_crv_rng_stability_test.cpp
    crv_cov/svpp_crv_reduce_unsat_test.cpp)
  target_link_libraries(svpp_crv_rng_stability_test PRIVATE svpp::frontend svpp::sim svpp::crave GTest::gtest_main)
  if(SVPP_CRAVE_RPATH_DIRS)
    set_target_properties(svpp_crv_rng_stability_test PROPERTIES BUILD_RPATH "${SVPP_CRAVE_RPATH_DIRS}")
  endif()
  svpp_apply_test_cxx(svpp_crv_rng_stability_test)
  gtest_discover_tests(svpp_crv_rng_stability_test)
endif()

if(SVPP_HAS_FC4SC)
  add_executable(svpp_fc4sc_test crv_cov/svpp_fc4sc_test.cpp)
  target_link_libraries(svpp_fc4sc_test PRIVATE svpp::frontend svpp::sim svpp::fc4sc GTest::gtest_main)
  svpp_apply_test_cxx(svpp_fc4sc_test)
  gtest_discover_tests(svpp_fc4sc_test)

  add_executable(svpp_fc4sc_oracle_test crv_cov/svpp_fc4sc_oracle_test.cpp)
  target_link_libraries(svpp_fc4sc_oracle_test PRIVATE svpp::sim svpp::fc4sc GTest::gtest_main)
  svpp_apply_test_cxx(svpp_fc4sc_oracle_test)
  gtest_discover_tests(svpp_fc4sc_oracle_test)

  add_executable(svpp_cov_ieee_test crv_cov/svpp_cov_ieee_test.cpp)
  target_link_libraries(svpp_cov_ieee_test PRIVATE svpp::frontend svpp::sim svpp::fc4sc GTest::gtest_main)
  svpp_apply_test_cxx(svpp_cov_ieee_test)
  gtest_discover_tests(svpp_cov_ieee_test)

  add_executable(svpp_cov_transition_ucis_test crv_cov/svpp_cov_transition_ucis_test.cpp)
  target_link_libraries(svpp_cov_transition_ucis_test PRIVATE svpp::frontend svpp::sim svpp::fc4sc yyjson::yyjson GTest::gtest_main)
  target_compile_definitions(svpp_cov_transition_ucis_test PRIVATE SVPP_CLI_BIN_PATH="$<TARGET_FILE:svpp>")
  add_dependencies(svpp_cov_transition_ucis_test svpp)
  svpp_apply_test_cxx(svpp_cov_transition_ucis_test)
  gtest_discover_tests(svpp_cov_transition_ucis_test)
endif()

if(SVPP_HAS_CRAVE AND SVPP_HAS_FC4SC)
  add_executable(svpp_cdg_test crv_cov/svpp_cdg_test.cpp)
  target_link_libraries(svpp_cdg_test PRIVATE
    svpp::frontend svpp::sim svpp::wavedb svpp::mcp svpp::crave svpp::fc4sc
    crave::crave FC4SC::fc4sc GTest::gtest_main
  )
  target_compile_definitions(svpp_cdg_test PRIVATE
    SVPP_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
  )
  if(SVPP_CRAVE_RPATH_DIRS)
    set_target_properties(svpp_cdg_test PROPERTIES BUILD_RPATH "${SVPP_CRAVE_RPATH_DIRS}")
  endif()
  svpp_apply_adapter_cxx(svpp_cdg_test)
  gtest_discover_tests(svpp_cdg_test)

  add_executable(svpp_track1_integration_test crv_cov/svpp_track1_integration_test.cpp)
  target_link_libraries(svpp_track1_integration_test PRIVATE
    svpp::frontend svpp::sim svpp::crave svpp::fc4sc GTest::gtest_main
  )
  target_compile_definitions(svpp_track1_integration_test PRIVATE SVPP_SHARE_DIR="${CMAKE_SOURCE_DIR}/share")
  if(SVPP_CRAVE_RPATH_DIRS)
    set_target_properties(svpp_track1_integration_test PROPERTIES BUILD_RPATH "${SVPP_CRAVE_RPATH_DIRS}")
  endif()
  svpp_apply_adapter_cxx(svpp_track1_integration_test)
  gtest_discover_tests(svpp_track1_integration_test)
endif()

if(SVPP_HAS_LP)
  add_executable(svpp_lp_test lp/svpp_lp_test.cpp)
  target_link_libraries(svpp_lp_test PRIVATE svpp::frontend svpp::sim svpp::lp GTest::gtest_main)
  if(SVPP_LP_RPATH_DIRS)
    set_target_properties(svpp_lp_test PROPERTIES BUILD_RPATH "${SVPP_LP_RPATH_DIRS}")
  endif()
  svpp_apply_test_cxx(svpp_lp_test)
  gtest_discover_tests(svpp_lp_test)

  add_executable(svpp_lp_evidence_test lp/svpp_lp_evidence_test.cpp)
  target_link_libraries(svpp_lp_evidence_test PRIVATE
    svpp::frontend svpp::sim svpp::wavedb svpp::mcp svpp::lp GTest::gtest_main
  )
  target_compile_definitions(svpp_lp_evidence_test PRIVATE SVPP_CLI_BIN="$<TARGET_FILE:svpp>")
  if(SVPP_LP_RPATH_DIRS)
    set_target_properties(svpp_lp_evidence_test PROPERTIES BUILD_RPATH "${SVPP_LP_RPATH_DIRS}")
  endif()
  svpp_apply_test_cxx(svpp_lp_evidence_test)
  gtest_discover_tests(svpp_lp_evidence_test)

  add_executable(svpp_lp_track2_test lp/svpp_lp_track2_test.cpp)
  target_link_libraries(svpp_lp_track2_test PRIVATE svpp::frontend svpp::sim svpp::lp GTest::gtest_main)
  if(SVPP_LP_RPATH_DIRS)
    set_target_properties(svpp_lp_track2_test PROPERTIES BUILD_RPATH "${SVPP_LP_RPATH_DIRS}")
  endif()
  svpp_apply_test_cxx(svpp_lp_track2_test)
  gtest_discover_tests(svpp_lp_track2_test)

  # IEEE 1801-2018 / UPF 3.1 Dynamic Power-Aware RTL Simulation (PA-Sim) Suites
  add_executable(svpp_upf_pasim_test sim/svpp_upf_pasim_test.cpp)
  target_link_libraries(svpp_upf_pasim_test PRIVATE svpp::frontend svpp::sim svpp::lp GTest::gtest_main)
  if(SVPP_LP_RPATH_DIRS)
    set_target_properties(svpp_upf_pasim_test PROPERTIES BUILD_RPATH "${SVPP_LP_RPATH_DIRS}")
  endif()
  svpp_apply_test_cxx(svpp_upf_pasim_test)
  gtest_discover_tests(svpp_upf_pasim_test)

  add_executable(svpp_upf_retention_shifter_test sim/svpp_upf_retention_shifter_test.cpp)
  target_link_libraries(svpp_upf_retention_shifter_test PRIVATE svpp::frontend svpp::sim svpp::lp GTest::gtest_main)
  if(SVPP_LP_RPATH_DIRS)
    set_target_properties(svpp_upf_retention_shifter_test PROPERTIES BUILD_RPATH "${SVPP_LP_RPATH_DIRS}")
  endif()
  svpp_apply_test_cxx(svpp_upf_retention_shifter_test)
  gtest_discover_tests(svpp_upf_retention_shifter_test)
endif()

if(SVPP_HAS_LP AND SVPP_HAS_UVM_SYSTEMC AND SVPP_HAS_FC4SC AND SVPP_HAS_CRAVE)
  add_executable(svpp_lp_uvm_cosim_test cosim/svpp_lp_uvm_cosim_test.cpp)
  target_link_libraries(svpp_lp_uvm_cosim_test PRIVATE
    svpp::frontend svpp::sim svpp::wavedb svpp::lp
    SystemCLP::systemc-lp UVMSystemC::uvm-systemc SystemC::systemc
    FC4SC::fc4sc crave::crave
  )
  set(_lp_uvm_rpaths ${SVPP_LP_RPATH_DIRS} ${SVPP_UVM_RPATH_DIRS} ${SVPP_CRAVE_RPATH_DIRS})
  if(_lp_uvm_rpaths)
    list(REMOVE_DUPLICATES _lp_uvm_rpaths)
    set_target_properties(svpp_lp_uvm_cosim_test PROPERTIES BUILD_RPATH "${_lp_uvm_rpaths}")
  endif()
  svpp_apply_adapter_cxx(svpp_lp_uvm_cosim_test)
  add_test(NAME SvppLpUvmCosimFullStack COMMAND svpp_lp_uvm_cosim_test)
endif()

# Optional zero-FFI Accellera SystemC 3.0 + TLM-2.0 in-process co-sim test (when installed on host)
if(NOT SVPP_ENABLE_ASAN_UBSAN AND NOT SVPP_ENABLE_TSAN)
  set(_sc_candidates
    "$ENV{SYSTEMC_HOME}"
    "$ENV{HOME}/.local/opt/accellera/systemc"
    "/usr/local/systemc-3.0.0"
  )
  set(_sc_root "")
  foreach(_cand IN LISTS _sc_candidates)
    if(_cand AND EXISTS "${_cand}/include/systemc.h")
      set(_sc_root "${_cand}")
      break()
    endif()
  endforeach()
  if(_sc_root)
    find_library(_sc_lib NAMES systemc HINTS "${_sc_root}/lib" "${_sc_root}/lib-macosxarm64" "${_sc_root}/lib-linux64" NO_DEFAULT_PATH)
    if(_sc_lib)
      message(STATUS "svpp: Found Accellera SystemC 3.0 at ${_sc_root} (${_sc_lib})")
      add_executable(svpp_sc_accellera_test cosim/svpp_sc_accellera_test.cpp)
      target_include_directories(svpp_sc_accellera_test SYSTEM PRIVATE
        "${_sc_root}/include"
        "${CMAKE_SOURCE_DIR}/tests/fixtures/systemc/axi_lite_regbank/sc"
        "${CMAKE_SOURCE_DIR}/tests/fixtures/systemc/cdc_async_rst_multiclk/sc"
        "${CMAKE_SOURCE_DIR}/tests/fixtures/systemc/comb_alu/sc"
        "${CMAKE_SOURCE_DIR}/tests/fixtures/systemc/dma_quantum_tlm/sc"
        "${CMAKE_SOURCE_DIR}/tests/fixtures/systemc/pipelined_alu/sc"
        "${CMAKE_SOURCE_DIR}/tests/fixtures/systemc/rr_arbiter/sc"
        "${CMAKE_SOURCE_DIR}/tests/fixtures/systemc/sig_types_probe/sc"
        "${CMAKE_SOURCE_DIR}/tests/fixtures/systemc/sync_fifo/sc"
        "${CMAKE_SOURCE_DIR}/tests/fixtures/systemc/wide_crypto_delta/sc"
        "${CMAKE_SOURCE_DIR}/tests/fixtures/systemc/x_leak_guard/sc"
      )
      target_link_libraries(svpp_sc_accellera_test PRIVATE svpp::frontend svpp::sc "${_sc_lib}")
      target_compile_definitions(svpp_sc_accellera_test PRIVATE
        SVPP_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
        SC_CPLUSPLUS=201703L
      )
      get_filename_component(_sc_lib_dir "${_sc_lib}" DIRECTORY)
      set_target_properties(svpp_sc_accellera_test PROPERTIES BUILD_RPATH "${_sc_lib_dir}")
      add_test(NAME SvppScAccelleraNativeCosim COMMAND svpp_sc_accellera_test)
    endif()
  endif()
endif()

# Frozen v1 public C++23 SDK facade contract test (`svpp/sdk.hpp` only — zero AST/IR/Kernel headers)
add_executable(svpp_sdk_v1_test sdk/svpp_sdk_v1_test.cpp)
target_link_libraries(svpp_sdk_v1_test PRIVATE svpp::sdk GTest::gtest_main)
svpp_apply_test_cxx(svpp_sdk_v1_test)
gtest_discover_tests(svpp_sdk_v1_test)

# `.svkdb` v1 persistence, `sv::ir_power` static UPF bridge, and closed-loop BTOR2 CEX replay in `sv++`
add_executable(svpp_kdb_replay_test kdb/svpp_kdb_replay_test.cpp)
target_link_libraries(svpp_kdb_replay_test PRIVATE sv::ir_rtl sv::ir_power sv::kdb svpp::frontend svpp::sim svpp::wavedb GTest::gtest_main)
if(SVPP_HAS_LP)
  target_link_libraries(svpp_kdb_replay_test PRIVATE svpp::lp)
  target_compile_definitions(svpp_kdb_replay_test PRIVATE SVPP_HAS_LP=1)
  if(SVPP_LP_RPATH_DIRS)
    set_target_properties(svpp_kdb_replay_test PROPERTIES BUILD_RPATH "${SVPP_LP_RPATH_DIRS}")
  endif()
endif()
  svpp_apply_test_cxx(svpp_kdb_replay_test)
gtest_discover_tests(svpp_kdb_replay_test)

# IEEE 1800-2023 SV-RNM (math, $dist_*, %f/%e/%g, UDN nettype, EEnet, real VCD/FST, real cosim, UVM-MS)
add_executable(svpp_rnm_test sim/svpp_rnm_test.cpp)
target_link_libraries(svpp_rnm_test PRIVATE svpp::frontend svpp::sim svpp::wavedb svpp::sc GTest::gtest_main)
target_compile_definitions(svpp_rnm_test PRIVATE SVPP_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
svpp_apply_test_cxx(svpp_rnm_test)
gtest_discover_tests(svpp_rnm_test)

# Wave 3A IEEE 1800-2023 / UVM 1.2 / UVM-MS conformance closure suite
add_executable(svpp_wave3a_conformance_test sim/svpp_wave3a_conformance_test.cpp)
target_link_libraries(svpp_wave3a_conformance_test PRIVATE svpp::frontend svpp::sim GTest::gtest_main)
target_compile_definitions(svpp_wave3a_conformance_test PRIVATE SVPP_SHARE_DIR="${CMAKE_SOURCE_DIR}/share")
svpp_apply_test_cxx(svpp_wave3a_conformance_test)
gtest_discover_tests(svpp_wave3a_conformance_test)

# IEEE 1800-2005 through 1800-2023 EditionPolicy, frontend & simulation conformance suite
add_executable(svpp_ieee_editions_test sim/svpp_ieee_editions_test.cpp)
target_link_libraries(svpp_ieee_editions_test PRIVATE svpp::frontend svpp::sim GTest::gtest_main)
if(SVPP_HAS_FC4SC)
  target_link_libraries(svpp_ieee_editions_test PRIVATE svpp::fc4sc)
  target_compile_definitions(svpp_ieee_editions_test PRIVATE SVPP_HAS_FC4SC=1)
endif()
if(SVPP_HAS_CRAVE)
  target_link_libraries(svpp_ieee_editions_test PRIVATE svpp::crave)
  target_compile_definitions(svpp_ieee_editions_test PRIVATE SVPP_HAS_CRAVE=1)
  if(SVPP_CRAVE_RPATH_DIRS)
    set_target_properties(svpp_ieee_editions_test PROPERTIES BUILD_RPATH "${SVPP_CRAVE_RPATH_DIRS}")
  endif()
endif()
svpp_apply_test_cxx(svpp_ieee_editions_test)
gtest_discover_tests(svpp_ieee_editions_test)

add_executable(svpp_hvl_struct_cov_test sim/svpp_hvl_struct_cov_test.cpp)
target_link_libraries(svpp_hvl_struct_cov_test PRIVATE svpp::frontend svpp::sim GTest::gtest_main)
if(SVPP_HAS_FC4SC)
  target_link_libraries(svpp_hvl_struct_cov_test PRIVATE svpp::fc4sc)
  target_compile_definitions(svpp_hvl_struct_cov_test PRIVATE SVPP_HAS_FC4SC=1)
endif()
svpp_apply_test_cxx(svpp_hvl_struct_cov_test)
gtest_discover_tests(svpp_hvl_struct_cov_test)

# M4_IEEE1800_2_Uvm differential oracle suite (mode=3: phases, config_db, TLM, sequences)
add_executable(svpp_uvm_diff_test sim/svpp_uvm_diff_test.cpp)
target_link_libraries(svpp_uvm_diff_test PRIVATE svpp::frontend svpp::sim GTest::gtest_main)
target_compile_definitions(svpp_uvm_diff_test PRIVATE SVPP_SHARE_DIR="${CMAKE_SOURCE_DIR}/share")
svpp_apply_test_cxx(svpp_uvm_diff_test)
gtest_discover_tests(svpp_uvm_diff_test)

# M17 IEEE 1800.2 / UVM 1.2 conformance regression fixes suite
add_executable(svpp_uvm_conformance_fixes_test sim/svpp_uvm_conformance_fixes_test.cpp)
target_link_libraries(svpp_uvm_conformance_fixes_test PRIVATE svpp::frontend svpp::sim GTest::gtest_main)
target_compile_definitions(svpp_uvm_conformance_fixes_test PRIVATE SVPP_SHARE_DIR="${CMAKE_SOURCE_DIR}/share")
if(SVPP_HAS_CRAVE)
  target_link_libraries(svpp_uvm_conformance_fixes_test PRIVATE svpp::crave)
  target_compile_definitions(svpp_uvm_conformance_fixes_test PRIVATE SVPP_HAS_CRAVE=1)
  if(SVPP_CRAVE_RPATH_DIRS)
    set_target_properties(svpp_uvm_conformance_fixes_test PROPERTIES BUILD_RPATH "${SVPP_CRAVE_RPATH_DIRS}")
  endif()
endif()
svpp_apply_test_cxx(svpp_uvm_conformance_fixes_test)
gtest_discover_tests(svpp_uvm_conformance_fixes_test)

# Wave 1 Matrix M20 (ConfigBindHier): 8 features × 4 contexts = 32 legal corners
add_executable(svpp_config_bind_hier_test
  sim/svpp_config_bind_test.cpp
  sim/svpp_xmr_port_defparam_test.cpp)
target_link_libraries(svpp_config_bind_hier_test PRIVATE svpp::frontend svpp::sim GTest::gtest_main)
target_compile_definitions(svpp_config_bind_hier_test PRIVATE
  SVPP_CLI_BIN_PATH="$<TARGET_FILE:svpp>"
)
add_dependencies(svpp_config_bind_hier_test svpp)
svpp_apply_test_cxx(svpp_config_bind_hier_test)
gtest_discover_tests(svpp_config_bind_hier_test)

# Separate compilation, incremental elaboration, full-state checkpointing, N-worker parallelism & HVL GC
add_executable(svpp_scale_compile_ckpt_gc_test
  sim/svpp_separate_compile_ckpt_test.cpp
  sim/svpp_full_state_ckpt_test.cpp
  sim/svpp_parallel_gc_scale_test.cpp)
target_link_libraries(svpp_scale_compile_ckpt_gc_test PRIVATE
  svpp::frontend svpp::sim svpp::wavedb svpp::dpi svpp::vpi GTest::gtest_main)
set_target_properties(svpp_scale_compile_ckpt_gc_test PROPERTIES ENABLE_EXPORTS ON)
target_compile_definitions(svpp_scale_compile_ckpt_gc_test PRIVATE
  SVPP_CLI_BIN_PATH="$<TARGET_FILE:svpp>"
)
if(SVPP_HAS_LP)
  target_link_libraries(svpp_scale_compile_ckpt_gc_test PRIVATE svpp::lp)
  target_compile_definitions(svpp_scale_compile_ckpt_gc_test PRIVATE SVPP_HAS_LP=1)
  if(SVPP_LP_RPATH_DIRS)
    set_target_properties(svpp_scale_compile_ckpt_gc_test PROPERTIES BUILD_RPATH "${SVPP_LP_RPATH_DIRS}")
  endif()
endif()
add_dependencies(svpp_scale_compile_ckpt_gc_test svpp)
svpp_apply_test_cxx(svpp_scale_compile_ckpt_gc_test)
gtest_discover_tests(svpp_scale_compile_ckpt_gc_test)

# IEEE 1800-2023 mixed timescales, compilation units, preprocessor macros, file I/O, formatting & math
add_executable(svpp_timescale_preproc_io_test
  sim/svpp_timescale_preproc_test.cpp
  sim/svpp_file_io_format_math_test.cpp)
target_link_libraries(svpp_timescale_preproc_io_test PRIVATE svpp::frontend svpp::sim GTest::gtest_main)
target_compile_definitions(svpp_timescale_preproc_io_test PRIVATE
  SVPP_CLI_BIN_PATH="$<TARGET_FILE:svpp>"
)
add_dependencies(svpp_timescale_preproc_io_test svpp)
svpp_apply_test_cxx(svpp_timescale_preproc_io_test)
gtest_discover_tests(svpp_timescale_preproc_io_test)

# IEEE 1800-2023 Custom nettype RNM, OOP Inheritance/Casting/Abstract/const/extern,
# tagged union Pattern Matching, Streaming Pack/Unpack & Array Methods Suite
add_executable(svpp_types_oop_rnm_test
  sim/svpp_rnm_oop_types_test.cpp
  sim/svpp_tagged_stream_array_test.cpp)
target_link_libraries(svpp_types_oop_rnm_test PRIVATE svpp::frontend svpp::sim GTest::gtest_main)
svpp_apply_test_cxx(svpp_types_oop_rnm_test)
gtest_discover_tests(svpp_types_oop_rnm_test)

# IEEE 1800-2023 §29-§31 & IEEE 1497-2001 GLS Signoff & SDF Timing Scale Suites
add_executable(svpp_gls_notifier_timing_test
  sim/svpp_gls_notifier_timing_test.cpp)
target_link_libraries(svpp_gls_notifier_timing_test PRIVATE svpp::frontend svpp::sim GTest::gtest_main)
svpp_apply_test_cxx(svpp_gls_notifier_timing_test)
gtest_discover_tests(svpp_gls_notifier_timing_test)

add_executable(svpp_gls_sdf_pulse_waiver_test
  sim/svpp_gls_sdf_pulse_waiver_test.cpp)
target_link_libraries(svpp_gls_sdf_pulse_waiver_test PRIVATE svpp::frontend svpp::sim GTest::gtest_main)
svpp_apply_test_cxx(svpp_gls_sdf_pulse_waiver_test)
gtest_discover_tests(svpp_gls_sdf_pulse_waiver_test)

add_executable(svpp_gate_switch_strength_test
  sim/svpp_gate_switch_strength_test.cpp)
target_link_libraries(svpp_gate_switch_strength_test PRIVATE svpp::frontend svpp::sim svpp::vpi GTest::gtest_main)
svpp_apply_test_cxx(svpp_gate_switch_strength_test)
gtest_discover_tests(svpp_gate_switch_strength_test)

# IEEE 1735-2014 IP Protection, IEEE 1800-2023 DPI-C Re-Entrancy/Open Arrays & Mixed-Language Co-Sim
add_executable(svpp_ip_protect_dpi_cosim_test sim/svpp_ip_protect_dpi_cosim_test.cpp)
target_link_libraries(svpp_ip_protect_dpi_cosim_test PRIVATE
  svpp::frontend svpp::sim svpp::dpi svpp::sc svpp::vpi svpp::wavedb GTest::gtest_main)
set_target_properties(svpp_ip_protect_dpi_cosim_test PROPERTIES ENABLE_EXPORTS ON)
svpp_apply_test_cxx(svpp_ip_protect_dpi_cosim_test)
gtest_discover_tests(svpp_ip_protect_dpi_cosim_test)

# Scalable Waveform Dumping, Interactive X-Origin/Breakpoints/Hung-Process Debug & Profiler
add_executable(svpp_wave_debug_profiler_test sim/svpp_wave_debug_profiler_test.cpp)
target_link_libraries(svpp_wave_debug_profiler_test PRIVATE
  svpp::frontend svpp::sim svpp::sc svpp::wavedb GTest::gtest_main)
if(SVPP_HAS_CRAVE)
  target_link_libraries(svpp_wave_debug_profiler_test PRIVATE svpp::crave)
  target_compile_definitions(svpp_wave_debug_profiler_test PRIVATE SVPP_HAS_CRAVE=1)
  if(SVPP_CRAVE_RPATH_DIRS)
    set_target_properties(svpp_wave_debug_profiler_test PROPERTIES BUILD_RPATH "${SVPP_CRAVE_RPATH_DIRS}")
  endif()
endif()
svpp_apply_test_cxx(svpp_wave_debug_profiler_test)
gtest_discover_tests(svpp_wave_debug_profiler_test)

# Optional Accellera SystemC-AMS (IEEE 1666.1 ELN/TDF) lockstep co-simulation test
if(SVPP_HAS_AMS AND NOT SVPP_ENABLE_ASAN_UBSAN AND NOT SVPP_ENABLE_TSAN)
  add_executable(svpp_ams_accellera_test cosim/svpp_ams_accellera_test.cpp)
  target_link_libraries(svpp_ams_accellera_test PRIVATE svpp::frontend svpp::ams)
  svpp_apply_adapter_cxx(svpp_ams_accellera_test)
  add_test(NAME SvppAmsAccelleraElnCosim COMMAND svpp_ams_accellera_test)
endif()

# Execution tiers, verified fast-path StateBuffer, valsem oracle, IR cache,
# native fused C++20 C/DPI-C export library & InFormal SEC translation validation
add_library(svpp_exec_tier_dpi_lib MODULE sim/exec_tier_dpi_lib.c)
target_include_directories(svpp_exec_tier_dpi_lib PRIVATE "${CMAKE_SOURCE_DIR}/libs/svpp_dpi/include")
if(APPLE)
  target_link_options(svpp_exec_tier_dpi_lib PRIVATE "-Wl,-undefined,dynamic_lookup")
endif()
if(NOT MSVC)
  target_compile_options(svpp_exec_tier_dpi_lib PRIVATE -ffp-contract=off)
else()
  target_compile_options(svpp_exec_tier_dpi_lib PRIVATE /fp:precise)
endif()

add_executable(svpp_exec_tier_valsem_tv_test
  sim/svpp_exec_tier_valsem_tv_test.cpp
  sim/svpp_exec_tier_matrix_test.cpp)
target_link_libraries(svpp_exec_tier_valsem_tv_test PRIVATE
  svpp::frontend svpp::sim svpp::dpi svpp::vpi yyjson::yyjson GTest::gtest_main)
set_target_properties(svpp_exec_tier_valsem_tv_test PROPERTIES ENABLE_EXPORTS ON)
target_compile_definitions(svpp_exec_tier_valsem_tv_test PRIVATE
  SVPP_EXEC_TIER_DPI_LIB_PATH="$<TARGET_FILE:svpp_exec_tier_dpi_lib>"
)
add_dependencies(svpp_exec_tier_valsem_tv_test svpp_exec_tier_dpi_lib)
svpp_apply_test_cxx(svpp_exec_tier_valsem_tv_test)
gtest_discover_tests(svpp_exec_tier_valsem_tv_test)

# IEEE 1800-2023 SVA local-var/multi-clock, VPI PLI sub-regions, & DPI-C ABI/export-shims/fibers
add_library(svpp_dpi_fiber_abi_lib MODULE dpi/dpi_fiber_abi_lib.c)
target_include_directories(svpp_dpi_fiber_abi_lib PRIVATE "${CMAKE_SOURCE_DIR}/libs/svpp_dpi/include")
if(APPLE)
  target_link_options(svpp_dpi_fiber_abi_lib PRIVATE "-Wl,-undefined,dynamic_lookup")
endif()
if(NOT MSVC)
  target_compile_options(svpp_dpi_fiber_abi_lib PRIVATE -ffp-contract=off)
else()
  target_compile_options(svpp_dpi_fiber_abi_lib PRIVATE /fp:precise)
endif()

add_executable(svpp_sva_local_vpi_dpi_test sim/svpp_sva_local_vpi_dpi_test.cpp)
target_link_libraries(svpp_sva_local_vpi_dpi_test PRIVATE
  svpp::frontend svpp::sim svpp::vpi svpp::dpi GTest::gtest_main)
set_target_properties(svpp_sva_local_vpi_dpi_test PROPERTIES ENABLE_EXPORTS ON)
target_compile_definitions(svpp_sva_local_vpi_dpi_test PRIVATE
  SVPP_DPI_FIBER_ABI_LIB_PATH="$<TARGET_FILE:svpp_dpi_fiber_abi_lib>"
)
add_dependencies(svpp_sva_local_vpi_dpi_test svpp_dpi_fiber_abi_lib)
svpp_apply_test_cxx(svpp_sva_local_vpi_dpi_test)
gtest_discover_tests(svpp_sva_local_vpi_dpi_test)

# IEEE 1800.2-2020 UVM 2020.3.1 core & VPI/Kernel-backed uvm_hdl_* DPI backdoor
add_executable(svpp_uvm2020_hdl_backdoor_test sim/svpp_uvm2020_hdl_backdoor_test.cpp)
target_link_libraries(svpp_uvm2020_hdl_backdoor_test PRIVATE
  svpp::frontend svpp::sim svpp::vpi svpp::dpi GTest::gtest_main)
set_target_properties(svpp_uvm2020_hdl_backdoor_test PROPERTIES ENABLE_EXPORTS ON)
target_compile_definitions(svpp_uvm2020_hdl_backdoor_test PRIVATE
  SVPP_SHARE_DIR="${CMAKE_SOURCE_DIR}/share"
)
svpp_apply_test_cxx(svpp_uvm2020_hdl_backdoor_test)
gtest_discover_tests(svpp_uvm2020_hdl_backdoor_test)

# Wave 2A C++ foundation hardening (svpp_base, svpp_ir, svpp_frontend)
add_executable(svpp_core_frontend_hardening_test core_frontend_hardening_test.cpp)
target_link_libraries(svpp_core_frontend_hardening_test PRIVATE
  svpp::base svpp::ir svpp::frontend svpp::sim GTest::gtest_main)
svpp_apply_test_cxx(svpp_core_frontend_hardening_test)
gtest_discover_tests(svpp_core_frontend_hardening_test)

# IEEE 1800-2023 non-ANSI body decls, §20.7 array queries, and §11.4.13/§12.5.4 inside parity
add_executable(svpp_nonansi_query_inside_test svpp_nonansi_query_inside_test.cpp)
target_link_libraries(svpp_nonansi_query_inside_test PRIVATE
  svpp::frontend svpp::sim GTest::gtest_main)
svpp_apply_test_cxx(svpp_nonansi_query_inside_test)
gtest_discover_tests(svpp_nonansi_query_inside_test)

# Recursive BitSliceTarget::parent clipping, X-Prop, IR cache v5, and BTOR2 SEC lowering
add_executable(svpp_packed_slice_clip_test svpp_packed_slice_clip_test.cpp)
target_link_libraries(svpp_packed_slice_clip_test PRIVATE
  svpp::frontend svpp::sim GTest::gtest_main)
svpp_apply_test_cxx(svpp_packed_slice_clip_test)
gtest_discover_tests(svpp_packed_slice_clip_test)

# UVM/TB lowering regressions: pkg/class localparams, multi-dim class foreach, gen XMR, inout struct, cov order, CRV queue inside
add_executable(svpp_uvm_tb_lowering_test svpp_uvm_tb_lowering_test.cpp
                                         svpp_uvm_tb_lowering_ext_test.cpp
                                         svpp_uvm_verif_lowering_test.cpp
                                         svpp_uvm_tb_patterns_test.cpp
                                         svpp_uvm_spec_localparam_crv_test.cpp
                                         svpp_uvm_tb_track2_test.cpp)
target_link_libraries(svpp_uvm_tb_lowering_test PRIVATE
  svpp::frontend svpp::sim GTest::gtest_main)
if(SVPP_HAS_CRAVE)
  target_link_libraries(svpp_uvm_tb_lowering_test PRIVATE svpp::crave)
  target_compile_definitions(svpp_uvm_tb_lowering_test PRIVATE SVPP_HAS_CRAVE=1)
  if(SVPP_CRAVE_RPATH_DIRS)
    set_target_properties(svpp_uvm_tb_lowering_test PROPERTIES BUILD_RPATH "${SVPP_CRAVE_RPATH_DIRS}")
  endif()
endif()
if(SVPP_HAS_FC4SC)
  target_link_libraries(svpp_uvm_tb_lowering_test PRIVATE svpp::fc4sc)
  target_compile_definitions(svpp_uvm_tb_lowering_test PRIVATE SVPP_HAS_FC4SC=1)
endif()
svpp_apply_test_cxx(svpp_uvm_tb_lowering_test)
gtest_discover_tests(svpp_uvm_tb_lowering_test)

# Track B end-to-end regressions for remaining 7 chip/TB patterns
add_executable(svpp_remaining7_patterns_test svpp_remaining7_patterns_test.cpp)
target_link_libraries(svpp_remaining7_patterns_test PRIVATE
  svpp::frontend svpp::sim GTest::gtest_main)
target_compile_definitions(svpp_remaining7_patterns_test PRIVATE
  SVPP_CLI_BIN_PATH="$<TARGET_FILE:svpp>"
)
if(SVPP_HAS_CRAVE)
  target_link_libraries(svpp_remaining7_patterns_test PRIVATE svpp::crave)
  target_compile_definitions(svpp_remaining7_patterns_test PRIVATE SVPP_HAS_CRAVE=1)
  if(SVPP_CRAVE_RPATH_DIRS)
    set_target_properties(svpp_remaining7_patterns_test PROPERTIES BUILD_RPATH "${SVPP_CRAVE_RPATH_DIRS}")
  endif()
endif()
add_dependencies(svpp_remaining7_patterns_test svpp)
svpp_apply_test_cxx(svpp_remaining7_patterns_test)
gtest_discover_tests(svpp_remaining7_patterns_test)

# Wave 2D simulation kernel & leaf adapter hardening (svpp_sim, svpp_crave, svpp_fc4sc, svpp_lp)
add_executable(svpp_sim_hardening_regression_test sim_hardening_regression_test.cpp)
target_link_libraries(svpp_sim_hardening_regression_test PRIVATE
  svpp::frontend svpp::sim GTest::gtest_main)
set(_wave2d_rpaths "")
if(SVPP_HAS_CRAVE)
  target_link_libraries(svpp_sim_hardening_regression_test PRIVATE svpp::crave)
  target_compile_definitions(svpp_sim_hardening_regression_test PRIVATE SVPP_HAS_CRAVE=1)
  list(APPEND _wave2d_rpaths ${SVPP_CRAVE_RPATH_DIRS})
endif()
if(SVPP_HAS_FC4SC)
  target_link_libraries(svpp_sim_hardening_regression_test PRIVATE svpp::fc4sc)
  target_compile_definitions(svpp_sim_hardening_regression_test PRIVATE SVPP_HAS_FC4SC=1)
endif()
if(SVPP_HAS_LP)
  target_link_libraries(svpp_sim_hardening_regression_test PRIVATE svpp::lp)
  target_compile_definitions(svpp_sim_hardening_regression_test PRIVATE SVPP_HAS_LP=1)
  list(APPEND _wave2d_rpaths ${SVPP_LP_RPATH_DIRS})
endif()
if(_wave2d_rpaths)
  list(REMOVE_DUPLICATES _wave2d_rpaths)
  set_target_properties(svpp_sim_hardening_regression_test PROPERTIES BUILD_RPATH "${_wave2d_rpaths}")
endif()
svpp_apply_test_cxx(svpp_sim_hardening_regression_test)
gtest_discover_tests(svpp_sim_hardening_regression_test)

# Wave 2E cosim, wavedb, query, mcp, ai, sdk & CLI hardening regressions
add_executable(svpp_cosim_services_regression_test cosim_services_regression_test.cpp)
target_link_libraries(svpp_cosim_services_regression_test PRIVATE
  svpp::frontend svpp::sim svpp::dpi svpp::vpi svpp::sc svpp::wavedb svpp::query svpp::mcp
  svpp::ai svpp::sdk yyjson::yyjson GTest::gtest_main)
set_target_properties(svpp_cosim_services_regression_test PROPERTIES ENABLE_EXPORTS ON)
target_compile_definitions(svpp_cosim_services_regression_test PRIVATE
  SVPP_CLI_BIN_PATH="$<TARGET_FILE:svpp>"
)
add_dependencies(svpp_cosim_services_regression_test svpp)
svpp_apply_test_cxx(svpp_cosim_services_regression_test)
gtest_discover_tests(svpp_cosim_services_regression_test)

# Embedded Tcl simulation-control & WaveDumpManager suite
add_executable(svpp_tcl_control_test
  sim/svpp_tcl_control_test.cpp
  sim/svpp_tcl_hardening_test.cpp)
target_link_libraries(svpp_tcl_control_test PRIVATE
  svpp::frontend svpp::sim svpp::wavedb svpp::control svpp::mcp GTest::gtest_main)
target_compile_definitions(svpp_tcl_control_test PRIVATE
  SVPP_CLI_BIN_PATH="$<TARGET_FILE:svpp>"
)
if(SVPP_HAS_TCL)
  target_link_libraries(svpp_tcl_control_test PRIVATE svpp::tcl)
  target_compile_definitions(svpp_tcl_control_test PRIVATE SVPP_HAS_TCL=1)
  if(SVPP_TCL_RPATH_DIRS)
    set_target_properties(svpp_tcl_control_test PROPERTIES BUILD_RPATH "${SVPP_TCL_RPATH_DIRS}")
  endif()
endif()
add_dependencies(svpp_tcl_control_test svpp)
svpp_apply_test_cxx(svpp_tcl_control_test)
gtest_discover_tests(svpp_tcl_control_test)

# Campaign 4: VPI, DPI & Checkpoint Security/Safety Hardening suite
add_library(svpp_dpi_hardening_lib MODULE dpi/dpi_hardening_lib.c)
target_include_directories(svpp_dpi_hardening_lib PRIVATE "${CMAKE_SOURCE_DIR}/libs/svpp_dpi/include")
if(APPLE)
  target_link_options(svpp_dpi_hardening_lib PRIVATE "-Wl,-undefined,dynamic_lookup")
endif()

add_library(svpp_dpi_untrusted_ctor_lib MODULE dpi/dpi_untrusted_ctor_lib.c)

add_executable(svpp_cosim_ckpt_hardening_test
  cosim_ckpt_hardening_test.cpp
  cosim_vpi_dpi_hardening_test.cpp
)
target_link_libraries(svpp_cosim_ckpt_hardening_test PRIVATE
  svpp::frontend svpp::sim svpp::dpi svpp::vpi GTest::gtest_main)
set_target_properties(svpp_cosim_ckpt_hardening_test PROPERTIES ENABLE_EXPORTS ON)
target_compile_definitions(svpp_cosim_ckpt_hardening_test PRIVATE
  SVPP_DPI_HARDENING_LIB_PATH="$<TARGET_FILE:svpp_dpi_hardening_lib>"
  SVPP_DPI_UNTRUSTED_CTOR_LIB_PATH="$<TARGET_FILE:svpp_dpi_untrusted_ctor_lib>"
)
add_dependencies(svpp_cosim_ckpt_hardening_test svpp_dpi_hardening_lib svpp_dpi_untrusted_ctor_lib)
svpp_apply_test_cxx(svpp_cosim_ckpt_hardening_test)
gtest_discover_tests(svpp_cosim_ckpt_hardening_test)

# Pure-IR/Sim/CRAVE performance, cache & scheduler regression suite (zero svpp_frontend dep)
add_executable(svpp_sim_crv_perf_test sim/svpp_sim_crv_perf_test.cpp)
target_link_libraries(svpp_sim_crv_perf_test PRIVATE svpp::base svpp::ir svpp::sim GTest::gtest_main)
if(SVPP_HAS_CRAVE)
  target_link_libraries(svpp_sim_crv_perf_test PRIVATE svpp::crave)
  target_compile_definitions(svpp_sim_crv_perf_test PRIVATE SVPP_HAS_CRAVE=1)
  if(SVPP_CRAVE_RPATH_DIRS)
    set_target_properties(svpp_sim_crv_perf_test PROPERTIES BUILD_RPATH "${SVPP_CRAVE_RPATH_DIRS}")
  endif()
endif()
svpp_apply_test_cxx(svpp_sim_crv_perf_test)
gtest_discover_tests(svpp_sim_crv_perf_test)

# Unified diagnostic waivability, W3023 strict-IEEE warning, Layer 2 TOML & Layer 3 inline pragmas
add_executable(svpp_diag_waiver_test svpp_diag_waiver_test.cpp)
target_link_libraries(svpp_diag_waiver_test PRIVATE
  svpp::base svpp::frontend svpp::sim yyjson::yyjson GTest::gtest_main)
target_compile_definitions(svpp_diag_waiver_test PRIVATE
  SVPP_CLI_BIN_PATH="$<TARGET_FILE:svpp>"
)
add_dependencies(svpp_diag_waiver_test svpp)
svpp_apply_test_cxx(svpp_diag_waiver_test)
gtest_discover_tests(svpp_diag_waiver_test)

# Final 4 UVM/CRV edge cases end-to-end regression suite
add_executable(svpp_final4_edge_cases_test svpp_final4_edge_cases_test.cpp)
target_link_libraries(svpp_final4_edge_cases_test PRIVATE
  svpp::frontend svpp::sim GTest::gtest_main)
if(SVPP_HAS_CRAVE)
  target_link_libraries(svpp_final4_edge_cases_test PRIVATE svpp::crave)
  target_compile_definitions(svpp_final4_edge_cases_test PRIVATE SVPP_HAS_CRAVE=1)
  if(SVPP_CRAVE_RPATH_DIRS)
    set_target_properties(svpp_final4_edge_cases_test PROPERTIES BUILD_RPATH "${SVPP_CRAVE_RPATH_DIRS}")
  endif()
endif()
svpp_apply_test_cxx(svpp_final4_edge_cases_test)
gtest_discover_tests(svpp_final4_edge_cases_test)

# Final 2 UVM/CRV fixes end-to-end regression suite
add_executable(svpp_final2_crv_test svpp_final2_crv_test.cpp)
target_link_libraries(svpp_final2_crv_test PRIVATE
  svpp::frontend svpp::sim GTest::gtest_main)
if(SVPP_HAS_CRAVE)
  target_link_libraries(svpp_final2_crv_test PRIVATE svpp::crave)
  target_compile_definitions(svpp_final2_crv_test PRIVATE SVPP_HAS_CRAVE=1)
  if(SVPP_CRAVE_RPATH_DIRS)
    set_target_properties(svpp_final2_crv_test PROPERTIES BUILD_RPATH "${SVPP_CRAVE_RPATH_DIRS}")
  endif()
endif()
svpp_apply_test_cxx(svpp_final2_crv_test)
gtest_discover_tests(svpp_final2_crv_test)

# Architecture 1 streaming runtime logs & incremental UVM report tracker suite
add_executable(svpp_log_stream_test
  sim/svpp_log_stream_test.cpp
  ${CMAKE_SOURCE_DIR}/apps/svpp/cli_log.cpp
  ${CMAKE_SOURCE_DIR}/apps/svpp/cli_log_stream.cpp)
target_include_directories(svpp_log_stream_test PRIVATE "${CMAKE_SOURCE_DIR}/apps/svpp")
target_link_libraries(svpp_log_stream_test PRIVATE
  svpp::frontend svpp::sim svpp::dpi svpp::vpi svpp::wavedb yyjson::yyjson GTest::gtest_main)
target_compile_definitions(svpp_log_stream_test PRIVATE
  SVPP_CLI_BIN_PATH="$<TARGET_FILE:svpp>"
)
add_dependencies(svpp_log_stream_test svpp)
svpp_apply_test_cxx(svpp_log_stream_test)
gtest_discover_tests(svpp_log_stream_test)

# Generate-prefixed type lookup, signed packed-array elements, SVA scope binding, $psprintf
add_executable(svpp_packed_gen_sva_compat_test svpp_packed_gen_sva_compat_test.cpp)
target_link_libraries(svpp_packed_gen_sva_compat_test PRIVATE
  svpp::frontend svpp::sim GTest::gtest_main)
if(SVPP_HAS_CRAVE)
  target_link_libraries(svpp_packed_gen_sva_compat_test PRIVATE svpp::crave)
  target_compile_definitions(svpp_packed_gen_sva_compat_test PRIVATE SVPP_HAS_CRAVE=1)
  if(SVPP_CRAVE_RPATH_DIRS)
    set_target_properties(svpp_packed_gen_sva_compat_test PROPERTIES BUILD_RPATH "${SVPP_CRAVE_RPATH_DIRS}")
  endif()
endif()
svpp_apply_test_cxx(svpp_packed_gen_sva_compat_test)
gtest_discover_tests(svpp_packed_gen_sva_compat_test)

# Wave 2 throughput optimizations & live scheduler phase profiler suite
add_executable(svpp_throughput_phase_profile_test sim/svpp_throughput_phase_profile_test.cpp)
target_link_libraries(svpp_throughput_phase_profile_test PRIVATE
  svpp::base svpp::frontend svpp::sim svpp::wavedb svpp::control yyjson::yyjson GTest::gtest_main)
svpp_apply_test_cxx(svpp_throughput_phase_profile_test)
gtest_discover_tests(svpp_throughput_phase_profile_test)

# Wave P1 scalar & parallel throughput multipliers suite
add_executable(svpp_wave_p1_parallel_test sim/svpp_wave_p1_parallel_test.cpp)
target_link_libraries(svpp_wave_p1_parallel_test PRIVATE
  svpp::base svpp::ir svpp::frontend svpp::sim GTest::gtest_main)
svpp_apply_test_cxx(svpp_wave_p1_parallel_test)
gtest_discover_tests(svpp_wave_p1_parallel_test)

# Phase 4 Stream 4A: 4-state narrow <=64b fast path, per-signal force guard & word-wise slice ops
add_executable(svpp_fastpath_4s_slice_test sim/svpp_fastpath_4s_slice_test.cpp)
target_include_directories(svpp_fastpath_4s_slice_test PRIVATE "${CMAKE_SOURCE_DIR}/libs/svpp_sim/src")
target_link_libraries(svpp_fastpath_4s_slice_test PRIVATE
  svpp::base svpp::ir svpp::frontend svpp::sim GTest::gtest_main)
svpp_apply_test_cxx(svpp_fastpath_4s_slice_test)
gtest_discover_tests(svpp_fastpath_4s_slice_test)

# Wave A: Net packed-struct default init & unpacked struct-net array alias suite
add_executable(svpp_net_struct_alias_test sim/svpp_net_struct_alias_test.cpp)
target_link_libraries(svpp_net_struct_alias_test PRIVATE
  svpp::frontend svpp::sim GTest::gtest_main)
svpp_apply_test_cxx(svpp_net_struct_alias_test)
gtest_discover_tests(svpp_net_struct_alias_test)

# Wave A: Chained class-handle -> struct-member & unpacked struct-array access suite
add_executable(svpp_chained_class_struct_test sim/svpp_chained_class_struct_test.cpp)
target_link_libraries(svpp_chained_class_struct_test PRIVATE
  svpp::frontend svpp::sim GTest::gtest_main)
svpp_apply_test_cxx(svpp_chained_class_struct_test)
gtest_discover_tests(svpp_chained_class_struct_test)

# Wave A: Mixed positional + named arguments on class/virtual/VIF method calls suite
add_executable(svpp_mixed_method_args_test sim/svpp_mixed_method_args_test.cpp)
target_link_libraries(svpp_mixed_method_args_test PRIVATE
  svpp::frontend svpp::sim GTest::gtest_main)
svpp_apply_test_cxx(svpp_mixed_method_args_test)
gtest_discover_tests(svpp_mixed_method_args_test)

# Wave A: Instance-scoped force/XMR/clocking exclusion in guarded port collapsing suite
add_executable(svpp_port_collapse_scoped_test sim/svpp_port_collapse_scoped_test.cpp)
target_link_libraries(svpp_port_collapse_scoped_test PRIVATE
  svpp::frontend svpp::sim GTest::gtest_main)
svpp_apply_test_cxx(svpp_port_collapse_scoped_test)
gtest_discover_tests(svpp_port_collapse_scoped_test)

# Wave A: Direct-CLI --ir-cache reuse, relocatable launcher & JSON cache telemetry suite
add_executable(svpp_ircache_cli_reuse_test sim/svpp_ircache_cli_reuse_test.cpp)
target_link_libraries(svpp_ircache_cli_reuse_test PRIVATE GTest::gtest_main)
target_compile_definitions(svpp_ircache_cli_reuse_test PRIVATE
  SVPP_CLI_BIN_PATH="$<TARGET_FILE:svpp>"
)
add_dependencies(svpp_ircache_cli_reuse_test svpp)
svpp_apply_test_cxx(svpp_ircache_cli_reuse_test)
gtest_discover_tests(svpp_ircache_cli_reuse_test)

# Wave B: Clocking-block output packed-struct member drives & commit-time slice skew RMW suite
add_executable(svpp_clocking_struct_drive_test sim/svpp_clocking_struct_drive_test.cpp)
target_link_libraries(svpp_clocking_struct_drive_test PRIVATE
  svpp::frontend svpp::sim GTest::gtest_main)
svpp_apply_test_cxx(svpp_clocking_struct_drive_test)
gtest_discover_tests(svpp_clocking_struct_drive_test)

# Wave B: Paren-less enum method reads & heap ObjectId collision guard suite
add_executable(svpp_enum_parenless_method_test sim/svpp_enum_parenless_method_test.cpp)
target_link_libraries(svpp_enum_parenless_method_test PRIVATE
  svpp::frontend svpp::sim GTest::gtest_main)
svpp_apply_test_cxx(svpp_enum_parenless_method_test)
gtest_discover_tests(svpp_enum_parenless_method_test)

# Wave C: IEEE 1800-2023 §13.5.2 `ref` / `const ref` caller local & `this` binding suite
add_executable(svpp_ref_caller_local_test sim/svpp_ref_caller_local_test.cpp)
target_link_libraries(svpp_ref_caller_local_test PRIVATE
  svpp::frontend svpp::sim GTest::gtest_main)
svpp_apply_test_cxx(svpp_ref_caller_local_test)
gtest_discover_tests(svpp_ref_caller_local_test)

# Wave D Slice 8A: IR memory telemetry, StructFieldInfo interning & JoinHierPath suite
add_executable(svpp_ir_memory_test sim/svpp_ir_memory_test.cpp)
target_link_libraries(svpp_ir_memory_test PRIVATE
  svpp::frontend svpp::sim yyjson::yyjson GTest::gtest_main)
target_compile_definitions(svpp_ir_memory_test PRIVATE
  SVPP_CLI_BIN_PATH="$<TARGET_FILE:svpp>"
)
add_dependencies(svpp_ir_memory_test svpp)
svpp_apply_test_cxx(svpp_ir_memory_test)
gtest_discover_tests(svpp_ir_memory_test)

# Opt-in development-mcp diagnostic server suite (isolated from frozen v1 svpp mcp)
add_executable(svpp_dev_mcp_test
  dev_mcp/svpp_dev_mcp_test.cpp
  dev_mcp/svpp_dev_mcp_rung6_test.cpp)
target_link_libraries(svpp_dev_mcp_test PRIVATE
  svpp::dev_mcp yyjson::yyjson GTest::gtest_main)
target_compile_definitions(svpp_dev_mcp_test PRIVATE
  SVPP_CLI_BIN_PATH="$<TARGET_FILE:svpp>"
)
add_dependencies(svpp_dev_mcp_test svpp)
svpp_apply_test_cxx(svpp_dev_mcp_test)
gtest_discover_tests(svpp_dev_mcp_test)
