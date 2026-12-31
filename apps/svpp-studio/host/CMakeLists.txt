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
  studio_source_files.cpp
  studio_source_index.cpp
  studio_source_trace.cpp
  studio_wcp.cpp
  studio_phase3c.cpp
  copilot_tools.cpp
)
if(NOT (APPLE AND SVPP_MAS_SANDBOX))
  list(APPEND SVPP_STUDIO_HOST_SOURCES driver_server.cpp driver_server_http.cpp)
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

find_package(Threads REQUIRED)

target_link_libraries(svpp_studio_core
  PUBLIC
    svpp::base
    svpp::frontend
    svpp::sim
    svpp::wavedb
    svpp::query
    svpp::ai
    Threads::Threads
  PRIVATE
    sv::query
    yyjson::yyjson
    fmt::fmt
)

if(SVPP_HAS_CRAVE)
  target_link_libraries(svpp_studio_core PRIVATE svpp::crave)
  target_compile_definitions(svpp_studio_core PRIVATE SVPP_HAS_CRAVE=1)
endif()
if(SVPP_HAS_FC4SC)
  target_link_libraries(svpp_studio_core PRIVATE svpp::fc4sc)
  target_compile_definitions(svpp_studio_core PRIVATE SVPP_HAS_FC4SC=1)
endif()
if(WIN32)
  target_link_libraries(svpp_studio_core PRIVATE ws2_32)
endif()

svpp_apply_strict_cxx(svpp_studio_core)

if(NOT SVPP_ENABLE_FUZZERS)
  set(SVPP_STUDIO_BIN_SOURCES main.cpp)
  if(APPLE)
    enable_language(OBJCXX)
    list(APPEND SVPP_STUDIO_BIN_SOURCES host_macos.mm)
  elseif(WIN32)
    list(APPEND SVPP_STUDIO_BIN_SOURCES host_windows.cpp)
    if(EXISTS "${CMAKE_SOURCE_DIR}/packaging/windows/svpp.rc")
      list(APPEND SVPP_STUDIO_BIN_SOURCES "${CMAKE_SOURCE_DIR}/packaging/windows/svpp.rc")
    endif()
  else()
    list(APPEND SVPP_STUDIO_BIN_SOURCES host_linux.cpp)
  endif()

  add_executable(svpp-studio ${SVPP_STUDIO_BIN_SOURCES})
  target_link_libraries(svpp-studio PRIVATE svpp::studio_core fmt::fmt)
  if(SVPP_HAS_CRAVE AND SVPP_CRAVE_RPATH_DIRS)
    set_target_properties(svpp-studio PROPERTIES BUILD_RPATH "${SVPP_CRAVE_RPATH_DIRS}")
  endif()
  if(NOT MSVC)
    set_source_files_properties(main.cpp PROPERTIES COMPILE_FLAGS "-fno-exceptions -fno-rtti")
  endif()

  if(APPLE)
    target_link_libraries(svpp-studio PRIVATE
      "-framework Cocoa"
      "-framework WebKit"
      "-framework UniformTypeIdentifiers"
    )
    set_source_files_properties(host_macos.mm PROPERTIES COMPILE_FLAGS "-fobjc-arc")
  elseif(WIN32)
    svpp_apply_strict_cxx(svpp-studio)
    target_link_libraries(svpp-studio PRIVATE ole32 shell32 user32 gdi32 ws2_32)
    set(SVPP_WEBVIEW2_DIR "" CACHE PATH "Path to extracted Microsoft.Web.WebView2 NuGet package")
    if(SVPP_WEBVIEW2_DIR)
      set(_wv2_arch "x64")
      if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(ARM64|arm64|aarch64)$" OR
         CMAKE_GENERATOR_PLATFORM MATCHES "^(ARM64|arm64)$")
        set(_wv2_arch "arm64")
      endif()
      set(_wv2_inc "${SVPP_WEBVIEW2_DIR}/build/native/include")
      set(_wv2_lib "${SVPP_WEBVIEW2_DIR}/build/native/${_wv2_arch}/WebView2LoaderStatic.lib")
      if(EXISTS "${_wv2_inc}/WebView2.h" AND EXISTS "${_wv2_lib}")
        target_compile_definitions(svpp-studio PRIVATE SVPP_HAS_WEBVIEW2=1)
        target_include_directories(svpp-studio SYSTEM PRIVATE "${_wv2_inc}")
        target_link_libraries(svpp-studio PRIVATE "${_wv2_lib}" advapi32 version)
        set_target_properties(svpp-studio PROPERTIES WIN32_EXECUTABLE TRUE)
        if(MSVC)
          target_link_options(svpp-studio PRIVATE "/ENTRY:mainCRTStartup")
        endif()
        message(STATUS "svpp-studio: Enabled Edge WebView2 (${_wv2_arch}) from ${SVPP_WEBVIEW2_DIR}")
      else()
        message(FATAL_ERROR "SVPP_WEBVIEW2_DIR='${SVPP_WEBVIEW2_DIR}' missing WebView2.h or ${_wv2_arch}/WebView2LoaderStatic.lib")
      endif()
    endif()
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
