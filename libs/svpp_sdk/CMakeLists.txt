add_library(svpp_sdk STATIC src/sdk.cpp)
add_library(svpp::sdk ALIAS svpp_sdk)

target_include_directories(svpp_sdk
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)

target_link_libraries(svpp_sdk
  PRIVATE
    svpp::base
    svpp::frontend
    svpp::ir
    svpp::sim
    svpp::wavedb
)

svpp_apply_strict_cxx(svpp_sdk)
