add_library(
  svpp_lang STATIC
  src/source.cpp
  src/lexer.cpp
  src/preprocessor.cpp
  src/preprocessor_macro.cpp
  src/parser_core.cpp
  src/parser_decl.cpp
  src/parser_clocking_bind.cpp
  src/parser_class.cpp
  src/parser_sva.cpp
  src/parser_sva_ext.cpp
  src/parser_crv_cov.cpp
  src/parser_stmt.cpp
  src/parser_expr.cpp
  src/parser_types_ext.cpp
  src/parser_clauses.cpp
  src/elab.cpp
  src/elab_eval.cpp
  src/elab_eval_ops.cpp
  src/elab_const_func.cpp
  src/elab_class.cpp
  src/elab_clocking_bind.cpp
  src/elab_program_checker.cpp)

add_library(svpp::lang ALIAS svpp_lang)

target_include_directories(
  svpp_lang
  PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
         $<INSTALL_INTERFACE:include>)

target_link_libraries(svpp_lang PUBLIC svpp::base)
svpp_apply_strict_cxx(svpp_lang)
