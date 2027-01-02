add_executable(svpp
  cli_args.cpp
  cli_batch_junit.cpp
  cli_build_stages.cpp
  cli_compat.cpp
  cli_compat_helpers.cpp
  cli_cosim_cocotb.cpp
  cli_dep_manifest.cpp
  cli_dev_mcp.cpp
  cli_diag.cpp
  cli_evidence.cpp
  cli_format.cpp
  cli_interactive.cpp
  cli_ir_cache.cpp
  cli_junit.cpp
  cli_kdb.cpp
  cli_log.cpp
  cli_log_stream.cpp
  cli_msie.cpp
  cli_scale.cpp
  cli_scale_simulate.cpp
  cli_sim_setup.cpp
  cli_studio.cpp
  cli_studio_diagram.cpp
  cli_tcl.cpp
  runtime_limits.cpp
  main.cpp
)

target_link_libraries(svpp PRIVATE
  sv::ir_rtl
  sv::ir_power
  sv::kdb
  sv::query
  svpp::cache
  svpp::frontend
  svpp::sim
  svpp::wavedb
  svpp::control
  svpp::query
  svpp::mcp
  svpp::dev_mcp
  svpp::ai
  svpp::sc
  svpp::dpi
  svpp::vpi
  yyjson::yyjson
)
set(_svpp_rpath_dirs "")
if(SVPP_HAS_CRAVE)
  target_link_libraries(svpp PRIVATE svpp::crave)
  target_compile_definitions(svpp PRIVATE SVPP_HAS_CRAVE=1)
  if(SVPP_CRAVE_RPATH_DIRS)
    list(APPEND _svpp_rpath_dirs ${SVPP_CRAVE_RPATH_DIRS})
  endif()
endif()
if(SVPP_HAS_FC4SC)
  target_link_libraries(svpp PRIVATE svpp::fc4sc)
  target_compile_definitions(svpp PRIVATE SVPP_HAS_FC4SC=1)
endif()
if(SVPP_HAS_LP)
  target_link_libraries(svpp PRIVATE svpp::lp)
  target_compile_definitions(svpp PRIVATE SVPP_HAS_LP=1)
  if(SVPP_LP_RPATH_DIRS)
    list(APPEND _svpp_rpath_dirs ${SVPP_LP_RPATH_DIRS})
  endif()
endif()
if(SVPP_HAS_TCL)
  target_link_libraries(svpp PRIVATE svpp::tcl)
  target_compile_definitions(svpp PRIVATE SVPP_HAS_TCL=1)
  if(SVPP_TCL_RPATH_DIRS)
    list(APPEND _svpp_rpath_dirs ${SVPP_TCL_RPATH_DIRS})
  endif()
endif()
if(_svpp_rpath_dirs)
  list(REMOVE_DUPLICATES _svpp_rpath_dirs)
  set_target_properties(svpp PROPERTIES BUILD_RPATH "${_svpp_rpath_dirs}")
endif()
set_target_properties(svpp PROPERTIES ENABLE_EXPORTS ON)
target_compile_definitions(svpp PRIVATE SVPP_SHARE_DIR="${CMAKE_SOURCE_DIR}/share")
if(WIN32)
  target_link_libraries(svpp PRIVATE ws2_32)
endif()
svpp_apply_strict_cxx(svpp)

# Provide user-facing `sv++` command symlink right beside canonical `svpp` binary (POSIX).
if(NOT WIN32)
  add_custom_command(
    TARGET svpp
    POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E create_symlink svpp "$<TARGET_FILE_DIR:svpp>/sv++"
    COMMENT "Creating sv++ -> svpp symlink"
  )
endif()
