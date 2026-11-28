add_library(svl_ir STATIC src/partition.cpp)

add_library(svl::ir ALIAS svl_ir)

target_include_directories(
  svl_ir
  PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
         $<INSTALL_INTERFACE:include>)

target_link_libraries(svl_ir PUBLIC svl::base)
svl_apply_strict_cxx(svl_ir)
