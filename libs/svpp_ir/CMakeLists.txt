add_library(
  svpp_ir STATIC
  src/partition.cpp
  src/partition_fastpath.cpp
  src/expr_types.cpp
  src/gls_sdf_parser.cpp
  src/gls_tfile_hier.cpp
  src/ir_memory_stats.cpp
  src/ir_cache_expr_codec.cpp
  src/ir_cache_hvl_expr_codec.cpp
  src/ir_cache_stmt_codec.cpp
  src/ir_cache_hvl_stmt_codec.cpp
  src/ir_cache_crv_class_codec.cpp
  src/ir_cache_crv_codec.cpp
  src/ir_cache_sva_cov_codec.cpp
  src/ir_cache_gls_gateswitch_codec.cpp
  src/ir_cache_validate.cpp
  src/ir_codec.cpp
  src/relocate.cpp
  src/relocate_clone.cpp
  src/relocate_link.cpp
  src/relocate_partition_globals.cpp
  src/relocate_partition_link.cpp)

add_library(svpp::ir ALIAS svpp_ir)

target_include_directories(
  svpp_ir
  PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
         $<INSTALL_INTERFACE:include>)

target_link_libraries(svpp_ir PUBLIC svpp::base)
if(SVPP_ENABLE_PARALLEL)
  target_link_libraries(svpp_ir PRIVATE Taskflow::Taskflow)
  target_compile_definitions(svpp_ir PRIVATE SVPP_HAS_TASKFLOW=1)
endif()
svpp_apply_strict_cxx(svpp_ir)
