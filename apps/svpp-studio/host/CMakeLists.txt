# =============================================================================
# apps/svpp-studio/host/CMakeLists.txt — Zero-Rust Cross-Platform SV++ Studio Host
# =============================================================================

option(SVPP_MAS_SANDBOX "Build SV++ Studio for Mac App Store App Sandbox" OFF)

set(SVPP_STUDIO_HOST_SOURCES
  studio_controller.cpp
  studio_controller_json.cpp
  studio_controller_rpc.cpp
  studio_controller_panels.cpp
  studio_controller_ai.cpp
  studio_wcp.cpp
  studio_phase3c.cpp
  copilot_tools.cpp
)
if(NOT (APPLE AND SVPP_MAS_SANDBOX))
  list(APPEND SVPP_STUDIO_HOST_SOURCES driver_server.cpp)
endif()

add_library(svpp_studio_core STATIC ${SVPP_STUDIO_HOST_SOURCES})
add_library(svpp::studio_core ALIAS svpp_studio_core)

if(SVPP_MAS_SANDBOX)
  target_compile_definitions(svpp_studio_core PUBLIC SVPP_MAS_SANDBOX=1)
endif()

target_include_directories(svpp_studio_core
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
)

target_link_libraries(svpp_studio_core
  PUBLIC
    svpp::base
    svpp::frontend
    svpp::sim
    svpp::wavedb
    svpp::query
    svpp::ai
  PRIVATE
    yyjson::yyjson
    fmt::fmt
)

svpp_apply_strict_cxx(svpp_studio_core)

if(NOT SVPP_ENABLE_FUZZERS)
  set(SVPP_STUDIO_BIN_SOURCES main.cpp)
  if(APPLE)
    enable_language(OBJCXX)
    list(APPEND SVPP_STUDIO_BIN_SOURCES host_macos.mm)
  else()
    list(APPEND SVPP_STUDIO_BIN_SOURCES host_linux.cpp)
  endif()

  add_executable(svpp-studio ${SVPP_STUDIO_BIN_SOURCES})
  target_link_libraries(svpp-studio PRIVATE svpp::studio_core fmt::fmt)
  set_source_files_properties(main.cpp PROPERTIES COMPILE_FLAGS "-fno-exceptions -fno-rtti")

  if(APPLE)
    target_link_libraries(svpp-studio PRIVATE
      "-framework Cocoa"
      "-framework WebKit"
      "-framework UniformTypeIdentifiers"
    )
    set_source_files_properties(host_macos.mm PROPERTIES COMPILE_FLAGS "-fobjc-arc")
  else()
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
      pkg_check_modules(WEBKIT2GTK QUIET webkit2gtk-4.1)
      if(WEBKIT2GTK_FOUND)
        target_compile_definitions(svpp-studio PRIVATE SVPP_HAS_WEBKITGTK=1)
        target_include_directories(svpp-studio SYSTEM PRIVATE ${WEBKIT2GTK_INCLUDE_DIRS})
        target_link_libraries(svpp-studio PRIVATE ${WEBKIT2GTK_LIBRARIES})
      endif()
    endif()
  endif()
endif()
