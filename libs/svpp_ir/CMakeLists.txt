add_library(svpp_ir STATIC src/partition.cpp src/partition_fastpath.cpp src/expr_types.cpp
                           src/gls_sdf_parser.cpp src/gls_tfile_hier.cpp src/ir_memory_stats.cpp
                           src/relocate.cpp src/relocate_clone.cpp src/relocate_link.cpp)

add_library(svpp::ir ALIAS svpp_ir)

target_include_directories(
  svpp_ir
  PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
         $<INSTALL_INTERFACE:include>)

target_link_libraries(svpp_ir PUBLIC svpp::base)
svpp_apply_strict_cxx(svpp_ir)
