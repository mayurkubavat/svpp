add_executable(svl main.cpp)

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
if(SVL_HAS_CRAVE)
  target_link_libraries(svl PRIVATE svl::crave)
  target_compile_definitions(svl PRIVATE SVL_HAS_CRAVE=1)
  if(SVL_CRAVE_RPATH_DIRS)
    set_target_properties(svl PROPERTIES BUILD_RPATH "${SVL_CRAVE_RPATH_DIRS}")
  endif()
endif()
if(SVL_HAS_FC4SC)
  target_link_libraries(svl PRIVATE svl::fc4sc)
  target_compile_definitions(svl PRIVATE SVL_HAS_FC4SC=1)
endif()
set_target_properties(svl PROPERTIES ENABLE_EXPORTS ON)
svl_apply_strict_cxx(svl)
