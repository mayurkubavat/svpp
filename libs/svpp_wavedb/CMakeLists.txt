if(NOT TARGET ZLIB::ZLIB)
  find_package(ZLIB REQUIRED)
endif()

add_library(svpp_wavedb STATIC
  src/wavedb.cpp
  src/wavedb_json.cpp
  src/wavedb_vcd.cpp
  src/wavedb_evidence.cpp
  src/fst_writer.cpp
  src/fst_recorder.cpp
  src/fst_reader.cpp
)
add_library(svpp::wavedb ALIAS svpp_wavedb)

target_include_directories(svpp_wavedb
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

target_link_libraries(svpp_wavedb
  PUBLIC
    svpp::base
    svpp::ir
    svpp::sim
  PRIVATE
    yyjson::yyjson
    fmt::fmt
    ZLIB::ZLIB
)

svpp_apply_strict_cxx(svpp_wavedb)
