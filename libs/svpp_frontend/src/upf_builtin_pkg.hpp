// =============================================================================
// upf_builtin_pkg.hpp — Built-In IEEE 1801 §7.4 `package UPF;` Injector
// =============================================================================
//
// Automatically injects the IEEE 1801-2018 §7.4 SystemVerilog `package UPF;`
// declarations into a compilation unit whenever `UPF` is referenced (e.g. via
// `import UPF::*;` or `UPF::supply_on(...)`) and the user has not already
// provided an explicit `package UPF;` definition.
// =============================================================================

#pragma once

#include <span>

#include "svpp/base/diagnostic.hpp"
#include "svpp/base/error.hpp"
#include "svpp/frontend/lower.hpp"

namespace svpp::frontend::detail {

/// Injects the built-in IEEE 1801 §7.4 `package UPF;` into `cu` if `UPF` is
/// referenced in `tokens` and not already defined in `cu.packages`.
[[nodiscard]] Status InjectBuiltinUpfPackageIfNeeded(lang::SourceManager& sources,
                                                     lang::CompilationUnit& cu,
                                                     std::span<const lang::Token> tokens,
                                                     const lang::PreprocessOptions& pp_opts,
                                                     const lang::FeatureFlags& parse_features,
                                                     DiagnosticBag& diags);

}  // namespace svpp::frontend::detail
