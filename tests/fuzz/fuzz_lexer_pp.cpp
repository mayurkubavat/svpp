#include <cstddef>
#include <cstdint>
#include <string>

#include "svpp/base/diagnostic.hpp"
#include "svpp/lang/lexer.hpp"
#include "svpp/lang/preprocessor.hpp"
#include "svpp/lang/source.hpp"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  if (size > 16384u) {
    return 0;
  }

  std::string input(reinterpret_cast<const char*>(data), size);
  svpp::lang::SourceManager sources;
  const uint32_t file_id = sources.AddBuffer("fuzz.sv", input);

  svpp::DiagnosticBag lex_diags;
  lex_diags.SetMaxErrors(32);
  (void)svpp::lang::LexBuffer(sources, file_id, 0, 0, &lex_diags);

  svpp::DiagnosticBag snip_diags;
  snip_diags.SetMaxErrors(16);
  const svpp::SourceLoc origin{.file = file_id, .line = 1, .column = 1};
  (void)svpp::lang::LexSnippet(input, origin, &snip_diags, &sources, 0);

  svpp::DiagnosticBag pp_diags;
  pp_diags.SetMaxErrors(32);
  svpp::lang::PreprocessOptions pp_opts;
  pp_opts.max_include_depth = 8;
  pp_opts.max_macro_depth = 16;
  pp_opts.diagnostics = &pp_diags;
  svpp::lang::Preprocessor pp(sources, pp_opts);
  (void)pp.PreprocessFiles({file_id});

  const svpp::SourceLookup lookup = sources.MakeSourceLookup();
  if (!lex_diags.Empty()) {
    (void)svpp::RenderHuman(lex_diags, lookup, false);
    (void)svpp::RenderJson(lex_diags, lookup);
    (void)svpp::RenderSarif(lex_diags, lookup);
  }
  if (!pp_diags.Empty()) {
    (void)svpp::RenderHuman(pp_diags, lookup, false);
    (void)svpp::RenderJson(pp_diags, lookup);
    (void)svpp::RenderSarif(pp_diags, lookup);
  }

  return 0;
}
