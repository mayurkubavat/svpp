add_library(
  svl_lang STATIC
  src/source.cpp
  src/lexer.cpp
  src/preprocessor.cpp
  src/parser.cpp
  src/elab.cpp)

add_library(svl::lang ALIAS svl_lang)

target_include_directories(
  svl_lang
  PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
         $<INSTALL_INTERFACE:include>)

target_link_libraries(svl_lang PUBLIC svl::base)
svl_apply_strict_cxx(svl_lang)
