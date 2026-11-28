add_library(svl_fc4sc STATIC
  src/fc4sc_collector.cpp
  src/fc4sc_bins.cpp
  src/fc4sc_ucis.cpp
)
add_library(svl::fc4sc ALIAS svl_fc4sc)

target_include_directories(svl_fc4sc
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)

target_link_libraries(svl_fc4sc
  PUBLIC
    svl::sim
  PRIVATE
    FC4SC::fc4sc
    fmt::fmt
)

svl_apply_adapter_cxx(svl_fc4sc)
