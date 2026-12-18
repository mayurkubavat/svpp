add_library(
  svpp_frontend STATIC
  src/lower_scope.cpp
  src/config_libmap.cpp
  src/elab_bind_gen.cpp
  src/lower_xmr_ports.cpp
  src/lower_array.cpp
  src/lower_system_queries.cpp
  src/lower_clocking_bind.cpp
  src/lower_modport_ifarray.cpp
  src/lower_behavior.cpp
  src/lower_class.cpp
  src/lower_class_constants.cpp
  src/lower_class_check.cpp
  src/lower_class_ctor.cpp
  src/lower_uvm_class.cpp
  src/lower_crv.cpp
  src/lower_crv_ext.cpp
  src/lower_cov.cpp
  src/lower_cov_ext.cpp
  src/lower_stmt.cpp
  src/lower_process_ipc.cpp
  src/lower_lvalue.cpp
  src/lower_io_format.cpp
  src/directive_check.cpp
  src/timescale_unit.cpp
  src/lower_enum_check.cpp
  src/lower_assignment_expr.cpp
  src/lower_expr.cpp
  src/lower_expr_width.cpp
  src/lower_rnm.cpp
  src/lower_types_ext.cpp
  src/lower_stream_ext.cpp
  src/lower_array_methods.cpp
  src/lower_sva.cpp
  src/lower_sva_ext.cpp
  src/lower_sva_control.cpp
  src/normalize_sva_tokens.cpp
  src/normalize_sva_checker.cpp
  src/lower_real_ip.cpp
  src/lower_conformance.cpp
  src/lower_helpers.cpp
  src/upf_builtin_pkg.cpp
  src/gls_udp_lower.cpp
  src/gls_sdf_timing.cpp
  src/lower_gate_switch.cpp
  src/ip_protect_1735.cpp
  src/ip_protect_crypto.cpp
  src/separate_compile.cpp
  src/incremental_elab.cpp)

add_library(svpp::frontend ALIAS svpp_frontend)

target_include_directories(
  svpp_frontend
  PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
         $<INSTALL_INTERFACE:include>)

target_link_libraries(svpp_frontend PUBLIC sv::sema sv::syntax svpp::ir PRIVATE yyjson::yyjson)
svpp_apply_strict_cxx(svpp_frontend)
