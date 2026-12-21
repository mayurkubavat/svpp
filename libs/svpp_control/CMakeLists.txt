add_library(svpp_control STATIC
  src/wave_dump_manager.cpp
  src/sim_controller.cpp
  src/sim_controller_format.cpp
  src/sim_controller_script.cpp
)
add_library(svpp::control ALIAS svpp_control)

target_include_directories(svpp_control
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

target_link_libraries(svpp_control
  PUBLIC
    svpp::base
    svpp::ir
    svpp::sim
    svpp::wavedb
  PRIVATE
    fmt::fmt
)

svpp_apply_strict_cxx(svpp_control)
