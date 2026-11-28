# =============================================================================
# apps/svl-studio/host/CMakeLists.txt — Zero-Rust Cross-Platform SVL Studio Host
# =============================================================================

set(SVL_STUDIO_HOST_SOURCES
  studio_controller.cpp
  driver_server.cpp
)

add_library(svl_studio_core STATIC ${SVL_STUDIO_HOST_SOURCES})
add_library(svl::studio_core ALIAS svl_studio_core)

target_include_directories(svl_studio_core
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
)

target_link_libraries(svl_studio_core
  PUBLIC
    svl::base
    svl::frontend
    svl::sim
    svl::wavedb
    svl::query
    svl::ai
  PRIVATE
    yyjson::yyjson
    fmt::fmt
)

svl_apply_strict_cxx(svl_studio_core)

set(SVL_STUDIO_BIN_SOURCES main.cpp)
if(APPLE)
  enable_language(OBJCXX)
  list(APPEND SVL_STUDIO_BIN_SOURCES host_macos.mm)
else()
  list(APPEND SVL_STUDIO_BIN_SOURCES host_linux.cpp)
endif()

add_executable(svl-studio ${SVL_STUDIO_BIN_SOURCES})
target_link_libraries(svl-studio PRIVATE svl::studio_core fmt::fmt)

if(APPLE)
  target_link_libraries(svl-studio PRIVATE
    "-framework Cocoa"
    "-framework WebKit"
  )
  set_source_files_properties(host_macos.mm PROPERTIES COMPILE_FLAGS "-fobjc-arc")
else()
  find_package(PkgConfig QUIET)
  if(PkgConfig_FOUND)
    pkg_check_modules(WEBKIT2GTK QUIET webkit2gtk-4.1)
    if(WEBKIT2GTK_FOUND)
      target_compile_definitions(svl-studio PRIVATE SVL_HAS_WEBKITGTK=1)
      target_include_directories(svl-studio SYSTEM PRIVATE ${WEBKIT2GTK_INCLUDE_DIRS})
      target_link_libraries(svl-studio PRIVATE ${WEBKIT2GTK_LIBRARIES})
    endif()
  endif()
endif()
