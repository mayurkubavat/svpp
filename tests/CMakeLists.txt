include(GoogleTest)

add_executable(svl_base_test base/svl_base_test.cpp)
target_link_libraries(svl_base_test PRIVATE svl::base GTest::gtest_main)
if(SVL_ENABLE_PARALLEL)
  target_link_libraries(svl_base_test PRIVATE Taskflow::Taskflow)
  target_compile_definitions(svl_base_test PRIVATE SVL_HAS_TASKFLOW=1)
endif()
svl_apply_test_cxx(svl_base_test)
gtest_discover_tests(svl_base_test)

add_executable(svl_lang_test lang/svl_lang_test.cpp)
target_link_libraries(svl_lang_test PRIVATE svl::lang GTest::gtest_main)
target_compile_definitions(svl_lang_test PRIVATE SVL_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
svl_apply_test_cxx(svl_lang_test)
gtest_discover_tests(svl_lang_test)

add_executable(svl_sim_test sim/svl_sim_test.cpp)
target_link_libraries(svl_sim_test PRIVATE svl::frontend svl::sim GTest::gtest_main)
svl_apply_test_cxx(svl_sim_test)
gtest_discover_tests(svl_sim_test)

add_executable(svl_hvl_test sim/svl_hvl_test.cpp)
target_link_libraries(svl_hvl_test PRIVATE svl::frontend svl::sim GTest::gtest_main)
svl_apply_test_cxx(svl_hvl_test)
gtest_discover_tests(svl_hvl_test)

add_executable(svl_sva_test sim/svl_sva_test.cpp)
target_link_libraries(svl_sva_test PRIVATE svl::frontend svl::sim svl::wavedb GTest::gtest_main)
svl_apply_test_cxx(svl_sva_test)
gtest_discover_tests(svl_sva_test)

add_executable(svl_c4_test wavedb/svl_c4_test.cpp)
target_link_libraries(svl_c4_test PRIVATE svl::frontend svl::sim svl::wavedb svl::query svl::mcp svl::ai GTest::gtest_main)
svl_apply_test_cxx(svl_c4_test)
gtest_discover_tests(svl_c4_test)

# Milestone C5: compiled-C DPI-C & VPI shared library fixtures + co-sim GoogleTest suite
add_library(svl_dpi_sample_lib MODULE cosim/dpi_sample_lib.c)
target_include_directories(svl_dpi_sample_lib PRIVATE "${CMAKE_SOURCE_DIR}/libs/svl_dpi/include")
if(APPLE)
  target_link_options(svl_dpi_sample_lib PRIVATE "-Wl,-undefined,dynamic_lookup")
endif()

add_library(svl_vpi_sample_plugin MODULE cosim/vpi_sample_plugin.c)
target_include_directories(svl_vpi_sample_plugin PRIVATE "${CMAKE_SOURCE_DIR}/libs/svl_vpi/include")
if(APPLE)
  target_link_options(svl_vpi_sample_plugin PRIVATE "-Wl,-undefined,dynamic_lookup")
endif()

add_executable(svl_c5_test cosim/svl_c5_test.cpp)
target_link_libraries(svl_c5_test PRIVATE svl::frontend svl::sim svl::sc svl::dpi svl::vpi GTest::gtest_main)
set_target_properties(svl_c5_test PROPERTIES ENABLE_EXPORTS ON)
target_compile_definitions(svl_c5_test PRIVATE
  SVL_DPI_SAMPLE_LIB_PATH="$<TARGET_FILE:svl_dpi_sample_lib>"
  SVL_VPI_SAMPLE_PLUGIN_PATH="$<TARGET_FILE:svl_vpi_sample_plugin>"
)
add_dependencies(svl_c5_test svl_dpi_sample_lib svl_vpi_sample_plugin)
svl_apply_test_cxx(svl_c5_test)
gtest_discover_tests(svl_c5_test)

add_executable(svl_hvl_v06_test sim/svl_hvl_v06_test.cpp)
target_link_libraries(svl_hvl_v06_test PRIVATE svl::frontend svl::sim GTest::gtest_main)
svl_apply_test_cxx(svl_hvl_v06_test)
gtest_discover_tests(svl_hvl_v06_test)

add_executable(svl_c6_studio_test studio/svl_c6_studio_test.cpp)
target_link_libraries(svl_c6_studio_test PRIVATE svl::studio_core GTest::gtest_main)
target_compile_definitions(svl_c6_studio_test PRIVATE
  SVL_STUDIO_DIST_DIR="${CMAKE_SOURCE_DIR}/apps/svl-studio/dist"
)
svl_apply_test_cxx(svl_c6_studio_test)
gtest_discover_tests(svl_c6_studio_test)

add_executable(svl_cli_test cli/svl_cli_test.cpp)
target_link_libraries(svl_cli_test PRIVATE svl::vpi GTest::gtest_main)
target_compile_definitions(svl_cli_test PRIVATE
  SVL_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
  SVL_CLI_BIN_PATH="$<TARGET_FILE:svl>"
  SVL_DPI_SAMPLE_LIB_PATH="$<TARGET_FILE:svl_dpi_sample_lib>"
  SVL_VPI_SAMPLE_PLUGIN_PATH="$<TARGET_FILE:svl_vpi_sample_plugin>"
)
if(SVL_HAS_CRAVE)
  target_compile_definitions(svl_cli_test PRIVATE SVL_HAS_CRAVE=1)
endif()
if(SVL_HAS_FC4SC)
  target_compile_definitions(svl_cli_test PRIVATE SVL_HAS_FC4SC=1)
endif()
add_dependencies(svl_cli_test svl svl_dpi_sample_lib svl_vpi_sample_plugin)
svl_apply_test_cxx(svl_cli_test)
gtest_discover_tests(svl_cli_test)

if(SVL_HAS_CRAVE)
  add_executable(svl_crave_test crv_cov/svl_crave_test.cpp)
  target_link_libraries(svl_crave_test PRIVATE svl::frontend svl::sim svl::crave GTest::gtest_main)
  if(SVL_CRAVE_RPATH_DIRS)
    set_target_properties(svl_crave_test PROPERTIES BUILD_RPATH "${SVL_CRAVE_RPATH_DIRS}")
  endif()
  svl_apply_test_cxx(svl_crave_test)
  gtest_discover_tests(svl_crave_test)

  add_executable(svl_crave_diff_test crv_cov/svl_crave_diff_test.cpp)
  target_link_libraries(svl_crave_diff_test PRIVATE svl::frontend svl::sim svl::crave GTest::gtest_main)
  if(SVL_CRAVE_RPATH_DIRS)
    set_target_properties(svl_crave_diff_test PROPERTIES BUILD_RPATH "${SVL_CRAVE_RPATH_DIRS}")
  endif()
  svl_apply_test_cxx(svl_crave_diff_test)
  gtest_discover_tests(svl_crave_diff_test)
endif()

if(SVL_HAS_FC4SC)
  add_executable(svl_fc4sc_test crv_cov/svl_fc4sc_test.cpp)
  target_link_libraries(svl_fc4sc_test PRIVATE svl::frontend svl::sim svl::fc4sc GTest::gtest_main)
  svl_apply_test_cxx(svl_fc4sc_test)
  gtest_discover_tests(svl_fc4sc_test)

  add_executable(svl_fc4sc_oracle_test crv_cov/svl_fc4sc_oracle_test.cpp)
  target_link_libraries(svl_fc4sc_oracle_test PRIVATE svl::sim svl::fc4sc GTest::gtest_main)
  svl_apply_test_cxx(svl_fc4sc_oracle_test)
  gtest_discover_tests(svl_fc4sc_oracle_test)
endif()

if(SVL_HAS_CRAVE AND SVL_HAS_FC4SC)
  add_executable(svl_cdg_test crv_cov/svl_cdg_test.cpp)
  target_link_libraries(svl_cdg_test PRIVATE
    svl::frontend svl::sim svl::wavedb svl::mcp svl::crave svl::fc4sc
    crave::crave FC4SC::fc4sc GTest::gtest_main
  )
  target_compile_definitions(svl_cdg_test PRIVATE
    SVL_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    SC_CPLUSPLUS=201703L
  )
  if(SVL_CRAVE_RPATH_DIRS)
    set_target_properties(svl_cdg_test PROPERTIES BUILD_RPATH "${SVL_CRAVE_RPATH_DIRS}")
  endif()
  svl_apply_adapter_cxx(svl_cdg_test)
  gtest_discover_tests(svl_cdg_test)
endif()

if(SVL_HAS_LP)
  add_executable(svl_lp_test lp/svl_lp_test.cpp)
  target_link_libraries(svl_lp_test PRIVATE svl::frontend svl::sim svl::lp GTest::gtest_main)
  if(SVL_LP_RPATH_DIRS)
    set_target_properties(svl_lp_test PROPERTIES BUILD_RPATH "${SVL_LP_RPATH_DIRS}")
  endif()
  svl_apply_test_cxx(svl_lp_test)
  gtest_discover_tests(svl_lp_test)

  add_executable(svl_lp_evidence_test lp/svl_lp_evidence_test.cpp)
  target_link_libraries(svl_lp_evidence_test PRIVATE
    svl::frontend svl::sim svl::wavedb svl::mcp svl::lp GTest::gtest_main
  )
  target_compile_definitions(svl_lp_evidence_test PRIVATE SVL_CLI_BIN="$<TARGET_FILE:svl>")
  if(SVL_LP_RPATH_DIRS)
    set_target_properties(svl_lp_evidence_test PROPERTIES BUILD_RPATH "${SVL_LP_RPATH_DIRS}")
  endif()
  svl_apply_test_cxx(svl_lp_evidence_test)
  gtest_discover_tests(svl_lp_evidence_test)
endif()

if(SVL_HAS_LP AND SVL_HAS_UVM_SYSTEMC AND SVL_HAS_FC4SC AND SVL_HAS_CRAVE)
  add_executable(svl_lp_uvm_cosim_test cosim/svl_lp_uvm_cosim_test.cpp)
  target_link_libraries(svl_lp_uvm_cosim_test PRIVATE
    svl::frontend svl::sim svl::wavedb svl::lp
    SystemCLP::systemc-lp UVMSystemC::uvm-systemc SystemC::systemc
    FC4SC::fc4sc crave::crave
  )
  target_compile_definitions(svl_lp_uvm_cosim_test PRIVATE SC_CPLUSPLUS=201703L)
  set(_lp_uvm_rpaths ${SVL_LP_RPATH_DIRS} ${SVL_UVM_RPATH_DIRS} ${SVL_CRAVE_RPATH_DIRS})
  if(_lp_uvm_rpaths)
    list(REMOVE_DUPLICATES _lp_uvm_rpaths)
    set_target_properties(svl_lp_uvm_cosim_test PROPERTIES BUILD_RPATH "${_lp_uvm_rpaths}")
  endif()
  svl_apply_adapter_cxx(svl_lp_uvm_cosim_test)
  # Workaround for Fork Issue `UVMSC-01`: `libuvm-systemc` (C++17) emits
  # `uvm::uvm_queue<T>::type_name` in writable `__DATA` with a dynamic initializer, whereas C++23
  # (`constexpr std::string`) emits it in read-only `__TEXT,__const`, causing macOS dyld weak
  # coalescing to SIGBUS before `main()`. Hiding executable template statics prevents coalescing.
  target_compile_options(svl_lp_uvm_cosim_test PRIVATE -fvisibility=hidden)
  add_test(NAME SvlLpUvmCosimFullStack COMMAND svl_lp_uvm_cosim_test)
endif()

# Optional zero-FFI Accellera SystemC 3.0 + TLM-2.0 in-process co-sim test (when installed on host)
if(NOT SVL_ENABLE_ASAN_UBSAN AND NOT SVL_ENABLE_TSAN)
  set(_sc_candidates
    "$ENV{SYSTEMC_HOME}"
    "$ENV{HOME}/.local/opt/accellera/systemc"
    "/usr/local/systemc-3.0.0"
  )
  set(_sc_root "")
  foreach(_cand IN LISTS _sc_candidates)
    if(_cand AND EXISTS "${_cand}/include/systemc.h")
      set(_sc_root "${_cand}")
      break()
    endif()
  endforeach()
  if(_sc_root)
    find_library(_sc_lib NAMES systemc HINTS "${_sc_root}/lib" "${_sc_root}/lib-macosxarm64" "${_sc_root}/lib-linux64" NO_DEFAULT_PATH)
    if(_sc_lib)
      message(STATUS "svl: Found Accellera SystemC 3.0 at ${_sc_root} (${_sc_lib})")
      add_executable(svl_sc_accellera_test cosim/svl_sc_accellera_test.cpp)
      target_include_directories(svl_sc_accellera_test SYSTEM PRIVATE
        "${_sc_root}/include"
        "${CMAKE_SOURCE_DIR}/tests/fixtures/systemc/axi_lite_regbank/sc"
        "${CMAKE_SOURCE_DIR}/tests/fixtures/systemc/cdc_async_rst_multiclk/sc"
        "${CMAKE_SOURCE_DIR}/tests/fixtures/systemc/comb_alu/sc"
        "${CMAKE_SOURCE_DIR}/tests/fixtures/systemc/dma_quantum_tlm/sc"
        "${CMAKE_SOURCE_DIR}/tests/fixtures/systemc/pipelined_alu/sc"
        "${CMAKE_SOURCE_DIR}/tests/fixtures/systemc/rr_arbiter/sc"
        "${CMAKE_SOURCE_DIR}/tests/fixtures/systemc/sig_types_probe/sc"
        "${CMAKE_SOURCE_DIR}/tests/fixtures/systemc/sync_fifo/sc"
        "${CMAKE_SOURCE_DIR}/tests/fixtures/systemc/wide_crypto_delta/sc"
        "${CMAKE_SOURCE_DIR}/tests/fixtures/systemc/x_leak_guard/sc"
      )
      target_link_libraries(svl_sc_accellera_test PRIVATE svl::frontend svl::sc "${_sc_lib}")
      target_compile_definitions(svl_sc_accellera_test PRIVATE
        SVL_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
        SC_CPLUSPLUS=201703L
      )
      get_filename_component(_sc_lib_dir "${_sc_lib}" DIRECTORY)
      set_target_properties(svl_sc_accellera_test PROPERTIES BUILD_RPATH "${_sc_lib_dir}")
      add_test(NAME SvlScAccelleraNativeCosim COMMAND svl_sc_accellera_test)
    endif()
  endif()
endif()
