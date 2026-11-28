add_library(svl_ai STATIC
  src/ollama.cpp
)
add_library(svl::ai ALIAS svl_ai)

target_include_directories(svl_ai
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

target_link_libraries(svl_ai
  PUBLIC
    svl::base
    svl::wavedb
  PRIVATE
    yyjson::yyjson
    fmt::fmt
)

svl_apply_strict_cxx(svl_ai)
