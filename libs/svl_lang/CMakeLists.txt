add_library(
  svl_lang STATIC
  src/source.cpp
  src/lexer.cpp
  src/preprocessor.cpp
  src/parser_core.cpp
  src/parser_decl.cpp
  src/parser_class.cpp
  src/parser_sva.cpp
  src/parser_crv_cov.cpp
  src/parser_stmt.cpp
  src/parser_expr.cpp
  src/elab.cpp)

add_library(svl::lang ALIAS svl_lang)

target_include_directories(
  svl_lang
  PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
         $<INSTALL_INTERFACE:include>)

target_link_libraries(svl_lang PUBLIC svl::base)
svl_apply_strict_cxx(svl_lang)
