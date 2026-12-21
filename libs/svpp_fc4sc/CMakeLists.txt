add_library(svpp_fc4sc STATIC
  src/fc4sc_collector.cpp
  src/fc4sc_intervals.cpp
  src/fc4sc_bins.cpp
  src/fc4sc_iff.cpp
  src/fc4sc_report.cpp
  src/fc4sc_ucis.cpp
)
add_library(svpp::fc4sc ALIAS svpp_fc4sc)

target_include_directories(svpp_fc4sc
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)

target_link_libraries(svpp_fc4sc
  PUBLIC
    svpp::sim
  PRIVATE
    FC4SC::fc4sc
    fmt::fmt
)

target_compile_definitions(svpp_fc4sc PRIVATE FC4SC_NO_GLOBAL_USING)
svpp_apply_adapter_cxx(svpp_fc4sc)
