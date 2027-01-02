add_library(svpp_dpi STATIC
  src/dpi.cpp
  src/dpi_checkpoint.cpp
  src/dpi_open_array.cpp
  src/dpi_open_array_abi.cpp
  src/dpi_fiber_abi.cpp
  src/dpi_export_shims.cpp
  src/dpi_export_stub_gen.cpp
  src/dpi_struct_abi.cpp
  src/native_exec_host.cpp
  src/native_so_cache.cpp
)
add_library(svpp::dpi ALIAS svpp_dpi)

target_include_directories(svpp_dpi
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

target_link_libraries(svpp_dpi
  PUBLIC
    svpp::base
    svpp::ir
    svpp::sim
  PRIVATE
    svpp::cache
    fmt::fmt
    yyjson::yyjson
    ${CMAKE_DL_LIBS}
)

svpp_apply_strict_cxx(svpp_dpi)

if(SVPP_MAS_SANDBOX)
  target_compile_definitions(svpp_dpi PRIVATE SVPP_MAS_SANDBOX=1)
endif()
