add_library(
  svpp_ir STATIC
  src/partition.cpp
  src/partition_fastpath.cpp
  src/expr_types.cpp
  src/gls_sdf_parser.cpp
  src/gls_tfile_hier.cpp
  src/ir_memory_stats.cpp
  src/ir_pack_writer_core.cpp
  src/ir_pack_writer_expr.cpp
  src/ir_pack_writer_stmt.cpp
  src/ir_pack_writer_hvl.cpp
  src/ir_pack_writer_crv_sva.cpp
  src/ir_pack_writer_gls.cpp
  src/ir_pack_mapped_view.cpp
  src/ir_pack_reader_core.cpp
  src/ir_pack_reader_lval.cpp
  src/ir_pack_reader_expr.cpp
  src/ir_pack_reader_stmt.cpp
  src/ir_pack_reader_hvl.cpp
  src/ir_pack_reader_crv.cpp
  src/ir_pack_reader_sva_cov.cpp
  src/ir_pack_reader_gls.cpp
  src/ir_pack_validate_gls.cpp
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

target_link_libraries(svpp_ir PUBLIC svpp::base svpp::cache)
if(SVPP_ENABLE_PARALLEL)
  target_link_libraries(svpp_ir PRIVATE Taskflow::Taskflow)
  target_compile_definitions(svpp_ir PRIVATE SVPP_HAS_TASKFLOW=1)
endif()
svpp_apply_strict_cxx(svpp_ir)
