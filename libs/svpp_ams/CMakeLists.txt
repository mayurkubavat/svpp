add_library(svpp_ams STATIC
  src/sca_adapter.cpp
)
add_library(svpp::ams ALIAS svpp_ams)

target_include_directories(svpp_ams
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)

target_link_libraries(svpp_ams
  PUBLIC
    svpp::sc
    SystemC::systemc-ams
    SystemC::systemc
)

svpp_apply_adapter_cxx(svpp_ams)
