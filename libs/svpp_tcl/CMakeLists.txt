add_library(svpp_tcl STATIC
  src/tcl_engine.cpp
  src/tcl_commands.cpp
  src/tcl_commands_debug.cpp
  src/tcl_commands_wave.cpp
  src/tcl_shims.cpp
)
add_library(svpp::tcl ALIAS svpp_tcl)

target_include_directories(svpp_tcl
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_include_directories(svpp_tcl SYSTEM PRIVATE ${SVPP_TCL_INCLUDE_DIRS})

target_link_libraries(svpp_tcl
  PUBLIC
    svpp::base
    svpp::ir
    svpp::sim
    svpp::wavedb
    svpp::control
  PRIVATE
    fmt::fmt
    ${SVPP_TCL_LIBRARIES}
)

svpp_apply_strict_cxx(svpp_tcl)
