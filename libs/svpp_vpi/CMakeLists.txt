add_library(svpp_vpi STATIC
  src/vpi_session.cpp
  src/vpi_value_codec.cpp
  src/vpi_cocotb.cpp
  src/vpi_gen_hierarchy.cpp
  src/vpi_handles.cpp
  src/vpi_props.cpp
  src/vpi_abi.cpp
  src/vpi_delays.cpp
  src/vpi_assertion.cpp
  src/vpi_checkpoint.cpp
  src/vpi_uvm_hdl.cpp
)
add_library(svpp::vpi ALIAS svpp_vpi)

target_include_directories(svpp_vpi
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

target_link_libraries(svpp_vpi
  PUBLIC
    svpp::base
    svpp::ir
    svpp::sim
  PRIVATE
    fmt::fmt
    ${CMAKE_DL_LIBS}
)

svpp_apply_strict_cxx(svpp_vpi)
