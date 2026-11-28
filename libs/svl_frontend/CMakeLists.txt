add_library(svl_frontend STATIC src/lower.cpp)

add_library(svl::frontend ALIAS svl_frontend)

target_include_directories(
  svl_frontend
  PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
         $<INSTALL_INTERFACE:include>)

target_link_libraries(svl_frontend PUBLIC svl::lang svl::ir)
svl_apply_strict_cxx(svl_frontend)
