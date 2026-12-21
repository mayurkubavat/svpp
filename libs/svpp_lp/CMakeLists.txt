add_library(svpp_lp STATIC
  src/lp_engine.cpp
  src/lp_report.cpp
  src/lp_expr.cpp
  src/lp_bind.cpp
  src/lp_bind_strategies.cpp
  src/lp_iso_ret.cpp
  src/lp_eval.cpp
  src/lp_eval_domain.cpp
  src/lp_upf_ext.cpp
  src/lp_level_shifter.cpp
  src/lp_checkpoint.cpp
)
add_library(svpp::lp ALIAS svpp_lp)

target_include_directories(svpp_lp
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)

target_link_libraries(svpp_lp
  PUBLIC
    svpp::sim
  PRIVATE
    sv::ir_power
    SystemCLP::systemc-lp
    SystemC::systemc
    fmt::fmt
    yyjson::yyjson
)

# Locate installed `systemc_lp_upf_pkg.sv` for auto-include / SV `import UPF::*;` support.
get_target_property(_sclp_inc SystemCLP::systemc-lp INTERFACE_INCLUDE_DIRECTORIES)
set(_sclp_upf_pkg_sv "")
foreach(_d IN LISTS _sclp_inc)
  if(EXISTS "${_d}/sysc_lp/sv/systemc_lp_upf_pkg.sv")
    set(_sclp_upf_pkg_sv "${_d}/sysc_lp/sv/systemc_lp_upf_pkg.sv")
    break()
  endif()
endforeach()

target_compile_definitions(svpp_lp PRIVATE
  SVPP_SYSTEMC_LP_UPF_PKG_SV="${_sclp_upf_pkg_sv}"
)
svpp_apply_adapter_cxx(svpp_lp)
