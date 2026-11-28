add_executable(svl main.cpp)

target_link_libraries(svl PRIVATE svl::frontend svl::sim svl::mcp yyjson::yyjson)
svl_apply_strict_cxx(svl)
