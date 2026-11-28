add_library(svl_wavedb STATIC
  src/wavedb.cpp
  src/wavedb_evidence.cpp
)
add_library(svl::wavedb ALIAS svl_wavedb)

target_include_directories(svl_wavedb
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

target_link_libraries(svl_wavedb
  PUBLIC
    svl::base
    svl::ir
    svl::sim
  PRIVATE
    yyjson::yyjson
    fmt::fmt
)

svl_apply_strict_cxx(svl_wavedb)
