add_executable(svl cli_args.cpp cli_evidence.cpp main.cpp)

target_link_libraries(svl PRIVATE
  svl::frontend
  svl::sim
  svl::wavedb
  svl::query
  svl::mcp
  svl::ai
  svl::sc
  svl::dpi
  svl::vpi
  yyjson::yyjson
)
set(_svl_rpath_dirs "")
if(SVL_HAS_CRAVE)
  target_link_libraries(svl PRIVATE svl::crave)
  target_compile_definitions(svl PRIVATE SVL_HAS_CRAVE=1)
  if(SVL_CRAVE_RPATH_DIRS)
    list(APPEND _svl_rpath_dirs ${SVL_CRAVE_RPATH_DIRS})
  endif()
endif()
if(SVL_HAS_FC4SC)
  target_link_libraries(svl PRIVATE svl::fc4sc)
  target_compile_definitions(svl PRIVATE SVL_HAS_FC4SC=1)
endif()
if(SVL_HAS_LP)
  target_link_libraries(svl PRIVATE svl::lp)
  target_compile_definitions(svl PRIVATE SVL_HAS_LP=1)
  if(SVL_LP_RPATH_DIRS)
    list(APPEND _svl_rpath_dirs ${SVL_LP_RPATH_DIRS})
  endif()
endif()
if(_svl_rpath_dirs)
  list(REMOVE_DUPLICATES _svl_rpath_dirs)
  set_target_properties(svl PROPERTIES BUILD_RPATH "${_svl_rpath_dirs}")
endif()
set_target_properties(svl PROPERTIES ENABLE_EXPORTS ON)
svl_apply_strict_cxx(svl)
