#pragma once

#include "svpp/base/error.hpp"
#include "svpp/lang/ast.hpp"
#include "svpp/lang/elab.hpp"

namespace svpp::lang::detail {

/// Normalizes elaborated `program` (§24) and `checker` (§17) instances:
/// - Propagates `is_program` and `is_checker` metadata onto `ElaboratedInstance`.
/// - Defaults directionless `checker` formal ports to `PortDir::kInput`.
Status NormalizeProgramAndCheckerInstance(const ModuleDecl& mod, ElaboratedInstance& out);

}  // namespace svpp::lang::detail
