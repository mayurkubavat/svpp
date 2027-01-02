add_library(svpp_cache STATIC src/cas_store.cpp src/mapped_file.cpp src/primary_snapshot_store.cpp
                              src/ir_partition_store.cpp src/derived_exec_store.cpp)

add_library(svpp::cache ALIAS svpp_cache)

target_include_directories(
  svpp_cache
  PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
         $<INSTALL_INTERFACE:include>)

target_link_libraries(
  svpp_cache
  PUBLIC svpp::base svpp_flatbuffers svpp_blake3
  PRIVATE svpp_zstd)

svpp_apply_strict_cxx(svpp_cache)
