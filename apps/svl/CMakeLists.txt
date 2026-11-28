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
set_target_properties(svl PROPERTIES ENABLE_EXPORTS ON)
svl_apply_strict_cxx(svl)
