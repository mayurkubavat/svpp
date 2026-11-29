#pragma once

#include <string>
#include <unordered_map>

#include "elab_eval.hpp"
#include "svpp/lang/elab.hpp"

namespace svpp::lang::detail {

/// Discovers and transitively expands all parameterized class specializations across
/// packages, `$unit`, modules, class `extends Base#(T)`, class `typedef`s, fields,
/// method signatures/bodies, and scoped expressions (`uvm_config_db#(virtual if)::set`).
void DiscoverAllClassSpecializations(const CompilationUnit& unit,
                                     const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
                                     const ElabScopeEnv& unit_scope,
                                     std::unordered_map<std::string, ClassSpecialization>& specs);

}  // namespace svpp::lang::detail
