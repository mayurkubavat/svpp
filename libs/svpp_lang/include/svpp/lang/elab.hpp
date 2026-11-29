// =============================================================================
// svpp/lang/elab.hpp — Compile-Time Constant Evaluator & Hierarchy Elaborator
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// `Elaborate(CompilationUnit, ElaborateOptions)` transforms a parsed AST into
// a concrete, flattened-ready hierarchy (`ElaboratedDesign`):
//
//   CompilationUnit (modules, interfaces, packages, classes, $unit)
//        │
//        ├─ 1. Index packages, typedefs, enums, packed struct bit layouts
//        ├─ 2. Resolve top module(s) (explicit `--top` or uninstantiated root)
//        ├─ 3. Bind `-G` & `#(...)` parameter overrides (Logic4 + string params)
//        ├─ 4. Evaluate `localparam` & enum constants via `EvalConstExpr`
//        ├─ 5. Unroll `generate if` / `generate for` blocks recursively
//        └─ 6. Recursively instantiate child modules & interfaces, resolving
//              port directions, bit widths, unpacked dimensions, and `DidYouMean`
//              diagnostics on unknown modules/parameters/ports.
//
// Downstream `libs/svpp_frontend` lowers `ElaboratedDesign` into immutable
// `svpp_ir::SimDesign` without ever re-parsing or re-evaluating parameters.
// =============================================================================

#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

#include "svpp/base/diagnostic.hpp"
#include "svpp/base/error.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/lang/ast.hpp"
#include "svpp/lang/source.hpp"

namespace svpp::lang {

/// Compile-time parameter value (either arbitrary-width 4-state `Logic4` or `std::string`).
using ConstValue = std::variant<Logic4, std::string>;

/// Lexical scope bindings captured for items elaborated inside a `generate` block
/// (enclosing generate block prefix + active `genvar` / generate-local parameter values).
struct GenerateContext {
  std::string prefix;
  std::unordered_map<std::string, ConstValue> params;
  std::unordered_map<std::string, std::vector<ConstValue>> array_params;
};

/// Resolved bit layout of a single packed struct or union field (LSB-zero bit offset).
struct ResolvedStructField {
  std::string name;
  uint32_t lsb_offset = 0;  ///< Bit offset from LSB of enclosing packed struct/union.
  uint32_t width = 1;
  bool is_signed = false;
  bool four_state = true;
  bool is_void = false;
  uint32_t tag_index = 0;          ///< Member tag index for `union tagged`.
  uint32_t packed_elem_width = 0;  ///< Non-zero for multi-dim packed arrays (`[3:0][7:0]`).
  std::vector<ResolvedStructField> sub_fields;  ///< Non-empty for nested packed structs/unions.
};

/// Resolved SystemVerilog signal/variable data type with concrete bit widths & bounds.
struct ResolvedType {
  BaseTypeKind kind = BaseTypeKind::kLogic;
  NetKind net_kind = NetKind::kNone;
  uint32_t width = 1;
  int32_t msb = 0;
  int32_t lsb = 0;
  bool is_signed = false;
  bool four_state = true;
  bool is_union = false;
  bool is_tagged_union = false;
  uint32_t tag_width = 0;
  uint32_t tag_lsb = 0;
  uint32_t packed_elem_width = 0;  ///< Non-zero for multi-dim packed vectors (`logic [3:0][7:0]`).
  std::string
      type_name;  ///< Preserved for `class`, `interface`, `semaphore`, `mailbox`, `process`.
  std::string modport_name;
  std::vector<ResolvedStructField> struct_fields;
  std::vector<std::pair<std::string, Logic4>> enum_members;
};

/// Resolved compile-time argument for a parameterized class specialization (`Box #(int, 8)`).
struct ClassSpecArg {
  std::string param_name;  ///< Empty if positional.
  bool is_type = false;
  bool is_string = false;
  ResolvedType type_val;
  Logic4 value_val = Logic4::Zero(32, true);
  std::string string_val;
};

/// Canonical mangled name formatter for parameterized class specializations (shared by elab/lower).
[[nodiscard]] std::string FormatClassSpecMangledName(std::string_view base_name,
                                                     const std::vector<ClassSpecArg>& args);

/// Parameterized class specialization discovered during elaboration.
struct ClassSpecialization {
  std::string mangled_name;
  std::string base_class_name;
  std::vector<ClassSpecArg> args;
};

/// Resolved unpacked dimension (`[left:right]`, dynamic `[]`, queue `[$]`, or associative).
struct ResolvedUnpackedDim {
  RangeDim::Kind kind = RangeDim::Kind::kRange;
  int32_t left = 0;
  int32_t right = 0;
  uint32_t count = 0;  ///< `|left - right| + 1` for fixed-size unpacked arrays.
  std::string assoc_key_type;
};

/// Concrete variable or net declared inside an elaborated scope.
struct ElaboratedSignal {
  std::string name;
  PortDir port_dir = PortDir::kNone;
  ResolvedType type;
  std::vector<ResolvedUnpackedDim> unpacked_dims;
  const Expr* init_expr = nullptr;  ///< Non-owning pointer into `CompilationUnit` AST.
  bool is_static = false;
  bool is_untyped = false;                         ///< True for untyped `checker` formal ports.
  std::shared_ptr<const GenerateContext> gen_ctx;  ///< Non-null inside `generate` blocks.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Metadata for an elaborated module or interface instance array (`my_if #(.W(8)) ifs[4](clk);`).
struct InstanceArrayInfo {
  std::string base_name;
  int32_t left = 0;
  int32_t right = 0;
  bool is_interface = false;
  std::vector<std::string> elem_inst_names;  ///< Elaborated child `inst_name`s in `[left..right]`.
};

/// Concrete elaborated module or interface instance node.
struct ElaboratedInstance {
  std::string inst_name;
  std::string full_path;  ///< Dot-separated hierarchical path (e.g. `"top.u_mid.u_leaf"`).
  std::string module_name;
  bool is_interface = false;
  bool is_program = false;
  bool is_checker = false;
  const ModuleDecl* decl = nullptr;  ///< Non-owning pointer into `CompilationUnit`.

  std::unordered_map<std::string, ConstValue> params;
  std::unordered_map<std::string, std::vector<ConstValue>> array_params;
  std::unordered_map<std::string, ResolvedType> param_types;
  std::unordered_map<std::string, ResolvedType> typedefs;
  std::unordered_map<std::string, Logic4> enum_constants;

  std::vector<ElaboratedSignal> ports;
  std::vector<ElaboratedSignal> signals;
  std::vector<const ContinuousAssignDecl*> assigns;
  std::vector<std::shared_ptr<const GenerateContext>> assign_gen_ctxs;
  std::vector<const ProcessDecl*> processes;
  std::vector<std::shared_ptr<const GenerateContext>> process_gen_ctxs;
  std::vector<const GateInstDecl*> gates;
  std::vector<std::shared_ptr<const GenerateContext>> gate_gen_ctxs;
  std::vector<const SubprogramDecl*> subprograms;
  std::vector<const DpiImportDecl*> dpi_decls;
  std::vector<const ModportDecl*> modports;
  std::vector<const ClockingDecl*> clockings;
  std::vector<const BindDecl*> binds;
  std::vector<InstanceArrayInfo> instance_arrays;
  std::vector<const ClassDecl*> classes;
  std::vector<const ConstraintDecl*> out_of_block_constraints;
  std::vector<const CovergroupDecl*> covergroups;
  std::vector<const SvaNamedDecl*> sva_decls;
  std::vector<const ConcurrentAssertDecl*> concurrent_asserts;
  std::vector<std::shared_ptr<GenerateContext>> concurrent_assert_gen_ctxs;

  /// Child instances (including `generate` unrolled, instance-array, and `bind` instances).
  std::vector<ElaboratedInstance> children;
  /// Port connections binding this instance's ports to its parent scope (`nullptr` for top).
  const ModuleInstDecl* inst_ast = nullptr;
  /// Element index when this instance was expanded from a module/interface instance array.
  std::optional<int32_t> array_elem_index;
  uint32_t array_total_elems = 0;
  /// Generate block context in the parent scope where this instance was elaborated.
  std::shared_ptr<const GenerateContext> gen_ctx;
  SourceLoc loc = SourceLoc::Unknown();
};

/// Top-level elaboration options (mirrors CLI `--top` and `-G NAME=VAL`).
struct ElaborateOptions {
  std::optional<std::string> top_module;
  std::unordered_map<std::string, std::string> param_overrides;
  uint32_t max_hierarchy_depth = 64;
  uint32_t max_generate_iters = 4096;
  bool allow_no_modules = false;  ///< Permit module-less $unit (package/class/directive check).
  const SourceManager* sources = nullptr;  ///< Optional source table for span/macro enrichment.
  DiagnosticBag* diagnostics = nullptr;    ///< Optional multi-diagnostic collector.
};

/// Result of elaborating a `CompilationUnit` from its top module(s).
struct ElaboratedDesign {
  Timescale timescale{};
  std::vector<ElaboratedInstance> roots;
  std::unordered_map<std::string, const PackageDecl*> packages;
  std::unordered_map<std::string, std::unordered_map<std::string, ConstValue>> package_params;
  std::unordered_map<std::string, std::unordered_map<std::string, Logic4>> package_enums;
  std::unordered_map<std::string, const ModuleDecl*> module_decls;
  std::unordered_map<std::string, const ClassDecl*> unit_classes;
  std::vector<const ConstraintDecl*> unit_constraints;
  std::unordered_map<std::string, const CovergroupDecl*> unit_covergroups;
  std::unordered_map<std::string, const SubprogramDecl*> unit_subprograms;
  std::unordered_map<std::string, const DpiImportDecl*> unit_dpi_decls;
  std::unordered_map<std::string, Logic4> unit_enums;
  std::vector<const BindDecl*> unit_binds;
  std::vector<ImportDecl> unit_imports;
  std::unordered_map<std::string, ClassSpecialization> class_specializations;

  /// Returns the total elaborated instance count across all roots.
  [[nodiscard]] size_t TotalInstances() const noexcept;
  /// Returns the total elaborated signal count across all roots.
  [[nodiscard]] size_t TotalSignals() const noexcept;
};

/// Elaborates `unit` into a concrete `ElaboratedDesign`.
///
/// NOTE: `ElaboratedDesign` holds non-owning pointers into `unit`, so `unit`
/// must outlive the returned `ElaboratedDesign`.
[[nodiscard]] Result<ElaboratedDesign> Elaborate(const CompilationUnit& unit,
                                                 const ElaborateOptions& options = {});

}  // namespace svpp::lang
