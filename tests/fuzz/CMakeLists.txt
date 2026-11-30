# =============================================================================
# tests/fuzz/CMakeLists.txt — LibFuzzer Targets (ASan + UBSan)
# =============================================================================

function(svpp_add_fuzz_target target_name source_file)
  add_executable(${target_name} ${source_file})
  svpp_apply_strict_cxx(${target_name})
  target_link_options(${target_name} PRIVATE -fsanitize=fuzzer,address,undefined)
endfunction()

svpp_add_fuzz_target(svpp_fuzz_lexer_pp fuzz_lexer_pp.cpp)
target_link_libraries(svpp_fuzz_lexer_pp PRIVATE sv::syntax svpp::base)

svpp_add_fuzz_target(svpp_fuzz_parser_elab fuzz_parser_elab.cpp)
target_link_libraries(svpp_fuzz_parser_elab PRIVATE svpp::frontend svpp::base)

svpp_add_fuzz_target(svpp_fuzz_vcd_loader fuzz_vcd_loader.cpp)
target_link_libraries(svpp_fuzz_vcd_loader PRIVATE svpp::wavedb svpp::base)

svpp_add_fuzz_target(svpp_fuzz_ui_command fuzz_ui_command.cpp)
target_link_libraries(svpp_fuzz_ui_command PRIVATE svpp::base svpp::studio_core)

svpp_add_fuzz_target(svpp_fuzz_sim_short fuzz_sim_short.cpp)
target_link_libraries(svpp_fuzz_sim_short PRIVATE svpp::frontend svpp::sim svpp::wavedb svpp::base)

if(SVPP_HAS_LP)
  svpp_add_fuzz_target(svpp_fuzz_upf_loader fuzz_upf_loader.cpp)
  target_link_libraries(svpp_fuzz_upf_loader PRIVATE svpp::frontend svpp::sim svpp::lp svpp::base)
  if(SVPP_LP_RPATH_DIRS)
    set_target_properties(svpp_fuzz_upf_loader PROPERTIES BUILD_RPATH "${SVPP_LP_RPATH_DIRS}")
  endif()
endif()
