#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "elab_eval.hpp"
#include "svpp/lang/elab.hpp"

namespace svpp::lang::detail {

struct ResolvedArrayIndices {
  int32_t left = 0;
  int32_t right = 0;
  std::vector<int32_t> indices;
};

/// Callback invoked by `ApplyBindDirectives` to elaborate each bound module instance.
using ElaborateBoundModuleFn = std::function<Result<ElaboratedInstance>(
    const ModuleDecl& mod, std::string inst_name, std::string full_path,
    const std::unordered_map<std::string, ConstValue>& overrides, const ModuleInstDecl* inst_ast,
    uint32_t depth)>;

/// Strips any `#(...)` parameter specialization suffix from a canonical virtual interface type.
[[nodiscard]] std::string StripInterfaceParamSuffix(std::string_view type_name);

/// Canonicalizes a parameterized `virtual interface` type name against the interface's declared
/// parameters (so `my_if#(32)` and `my_if#(.DATA_W(32))` produce identical canonical names).
[[nodiscard]] std::string FormatVirtualInterfaceTypeName(
    std::string_view base_name, const std::vector<ClassParamArg>& ast_args,
    const std::unordered_map<std::string, const ModuleDecl*>& modules, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs);

/// Evaluates an instance-array `RangeDim` (`[4]`, `[0:3]`, `[3:0]`) into concrete element indices.
[[nodiscard]] Result<ResolvedArrayIndices> ResolveInstanceArrayIndices(
    const RangeDim& range, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs, SourceLoc loc);

/// Elaborates an instance array (`my_if #(.W(8)) ifs[4](clk);`) into `out.children` &
/// `out.instance_arrays`.
[[nodiscard]] Status ElaborateInstanceArray(
    const ModuleInstDecl& node, const ModuleDecl& child_mod, const std::string& base_cname,
    const std::unordered_map<std::string, ConstValue>& child_overrides, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
    const std::shared_ptr<GenerateContext>& gen_ctx, uint32_t depth, ElaboratedInstance& out,
    const ElaborateBoundModuleFn& elab_fn);

/// Non-intrusively elaborates and attaches all IEEE 1800-2023 §23.11 `bind` statements
/// (both module-type targets and hierarchical instance targets) into `design.roots`.
[[nodiscard]] Status ApplyBindDirectives(
    ElaboratedDesign& design, const std::unordered_map<std::string, const ModuleDecl*>& modules,
    const ElabScopeEnv& unit_scope, const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
    const ElaborateBoundModuleFn& elab_fn);

/// Validates `.modport` references on elaborated ports/variables and `default clocking` refs.
[[nodiscard]] Status ValidateModportAndClockingRefs(
    const ElaboratedDesign& design,
    const std::unordered_map<std::string, const ModuleDecl*>& modules);

/// Discovers class specializations carrying parameterized `virtual interface` type arguments
/// (e.g. `uvm_config_db#(virtual my_if#(32))` or `uvm_config_db#(virtual my_if#(W))`).
void DiscoverParameterizedVifClassSpecs(
    const CompilationUnit& unit, const std::unordered_map<std::string, const ModuleDecl*>& modules,
    const ElabScopeEnv& unit_scope, const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
    std::unordered_map<std::string, ClassSpecialization>& specs);

}  // namespace svpp::lang::detail
