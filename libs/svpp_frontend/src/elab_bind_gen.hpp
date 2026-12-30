/**
 * @file elab_bind_gen.hpp
 * @brief Declarations for AST deep-cloning, unnamed `genblkN` naming, generate-nested `bind`, and
 * `defparam` hoisting.
 */
#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "svpp/frontend/lower.hpp"

namespace svpp::frontend::detail {

/// Deep-clones a `RangeDim`, optionally substituting integer constants in bounds.
[[nodiscard]] lang::RangeDim CloneRangeDim(
    const lang::RangeDim& rd, const std::unordered_map<std::string, int64_t>* subst_ints = nullptr);

/// Deep-clones a `NamedConn`, optionally substituting integer constants in its expression.
[[nodiscard]] lang::NamedConn CloneNamedConn(
    const lang::NamedConn& nc,
    const std::unordered_map<std::string, int64_t>* subst_ints = nullptr);

/// Deep-clones an AST expression, optionally substituting integer constants for
/// identifiers listed in `subst_ints` (e.g., active `genvar` loop variables).
[[nodiscard]] lang::ExprPtr CloneAstExpr(
    const lang::Expr* expr, const std::unordered_map<std::string, int64_t>* subst_ints = nullptr);

/// Deep-clones a `BindDecl`, optionally substituting integer constants in parameter
/// overrides and port connections.
[[nodiscard]] lang::BindDecl CloneBindDecl(
    const lang::BindDecl& bd, const std::unordered_map<std::string, int64_t>* subst_ints = nullptr);

/// Stashed generate-nested `bind` items removed prior to Pass 1 elaboration and
/// expanded into concrete unit-level `BindDecl`s once instance parameters are resolved.
struct StashedGenerateBinds {
  struct LocalParamInit {
    std::string name;
    lang::ExprPtr init_expr;
  };
  struct GenStep {
    bool is_for = false;
    bool is_else = false;  ///< For `GenerateIfDecl`: `false` = then branch, `true` = else branch.
    std::string label;
    std::string var_name;
    lang::ExprPtr cond;
    lang::ExprPtr init_expr;
    lang::ExprPtr step_expr;
    std::vector<LocalParamInit> local_params;
  };
  struct Entry {
    std::string owner_module_name;
    std::vector<GenStep> gen_chain;
    lang::BindDecl bind_decl;
  };
  std::vector<Entry> entries;

  [[nodiscard]] bool Empty() const noexcept { return entries.empty(); }
};

/// Assigns IEEE 1800-2023 §27.6 `genblk1`, `genblk2`, ... labels to unnamed
/// `generate for` (and unnamed `generate if` containing child instances or nested
/// generates) inside every module of `cu`.
void NormalizeUnnamedGenerateBlocks(lang::CompilationUnit& cu);

/// Extracts any `BindDecl` nested inside `generate if` / `generate for` blocks from
/// `cu.modules` into `stashed` so Pass 1 elaboration resolves all parameters first.
void ExtractGenerateNestedBinds(lang::CompilationUnit& cu, StashedGenerateBinds& stashed);

/// Evaluates each stashed generate-nested `bind` against the elaborated hierarchy `elab`,
/// substituting active `genvar`s and enclosing module parameters, and appends the
/// concrete resolved `BindDecl`s to `cu.unit_items`. Returns `true` if any bind was added.
[[nodiscard]] bool MaterializeGenerateNestedBinds(const lang::ElaboratedDesign& elab,
                                                  const StashedGenerateBinds& stashed,
                                                  lang::CompilationUnit& cu);

/// Hoists rooted `defparam` statements declared in non-top modules or inside generate
/// blocks so IEEE 1800-2023 §23.10.4 precedence applies even across sibling subtrees.
/// Returns `true` if any additional `defparam` was hoisted onto a root module.
[[nodiscard]] bool HoistCrossBranchDefparams(const lang::ElaboratedDesign& elab,
                                             lang::CompilationUnit& cu);

}  // namespace svpp::frontend::detail
