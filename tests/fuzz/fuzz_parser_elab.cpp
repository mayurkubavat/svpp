#include <cstddef>
#include <cstdint>
#include <string>

#include "svpp/base/diagnostic.hpp"
#include "svpp/frontend/lower.hpp"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  if (size > 16384u) {
    return 0;
  }

  std::string input(reinterpret_cast<const char*>(data), size);
  svpp::frontend::CompileOptions opts;
  svpp::frontend::CompileResult res =
      svpp::frontend::CompileStringWithDiagnostics("fuzz.sv", std::move(input), opts);

  const svpp::SourceLookup lookup =
      res.sources != nullptr ? res.sources->MakeSourceLookup() : svpp::SourceLookup{};
  if (!res.diagnostics.Empty()) {
    (void)svpp::RenderHuman(res.diagnostics, lookup, false);
    (void)svpp::RenderJson(res.diagnostics, lookup);
    (void)svpp::RenderSarif(res.diagnostics, lookup);
  }
  (void)res.CliExitCode();

  return 0;
}
