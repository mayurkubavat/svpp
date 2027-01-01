/**
 * @file lower_context.hpp
 * @brief Shared lowering context, scope/frame builders, and helper records for `svpp_frontend`.
 *
 * Factors out the per-scope, per-frame, class-parameter, and pending-work records used across
 * all `Lowerer` translation units so `lower_internal.hpp` remains focused on the `Lowerer`
 * pass interface and member state.
 */
#pragma once

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "lower_port_conn_util.hpp"
#include "svpp/frontend/lower.hpp"

namespace svpp::frontend::detail {

struct UnitDirectiveInfo;

/// Returns the thread-local lowering context mutation epoch used to invalidate `expr_resolve_memo_`.
[[nodiscard]] inline uint64_t& ExprMemoContextEpochSlot() noexcept {
  static thread_local uint64_t epoch = 1u;
  return epoch;
}

/// Reads the current thread-local lowering context mutation epoch.
[[nodiscard]] inline uint64_t CurrentExprMemoContextEpoch() noexcept {
  return ExprMemoContextEpochSlot();
}

/// Monotonically advances the thread-local lowering context mutation epoch.
inline uint64_t BumpExprMemoContextEpoch() noexcept {
  return ++ExprMemoContextEpochSlot();
}

/// Resolves compile-time class `localparam`/`parameter` constants before lowering.
Status ResolveClassConstants(lang::CompilationUnit& unit, std::span<const lang::Token> tokens);

/// Normalizes sequence event expressions into canonical AST nodes prior to lowering.
void NormalizeSequenceEvents(lang::CompilationUnit& unit);

/// Converts a frontend AST unary operator to its simulation IR equivalent.
ir::IrUnaryOp ConvertUnaryOp(lang::UnaryOp op) noexcept;

/// Converts a frontend AST binary operator to its simulation IR equivalent.
ir::IrBinaryOp ConvertBinaryOp(lang::BinaryOp op) noexcept;

/// Converts a frontend AST gate primitive kind to its simulation IR equivalent.
ir::SimGateKind ConvertGateKind(lang::GateKind k) noexcept;

/// Converts a frontend AST net kind to its simulation IR net kind.
NetKind ConvertNetKind(lang::NetKind nk) noexcept;

/// Merges two net kinds on an aliased or connected net using IEEE 1800 dominance rules.
NetKind MergeNetKind(NetKind a, NetKind b) noexcept;

/// Returns the default IEEE 1800 initial value for a resolved data type.
Logic4 DefaultInitForType(const lang::ResolvedType& rt);

/// Idempotently normalizes unpacked-struct storage layout (recursive nested structs + multi-dim
/// fixed unpacked array field widths and reverse field LSB offsets).
void NormalizeUnpackedStructLayout(lang::ResolvedType& rt) noexcept;

/// Returns true when two resolved struct field lists have identical structure, types, and dims.
[[nodiscard]] bool StructFieldsMatch(const std::vector<lang::ResolvedStructField>& a,
                                     const std::vector<lang::ResolvedStructField>& b) noexcept;

/// Returns the HVL container kind for a dynamic/queue/assoc unpacked struct field (`kNone` else).
[[nodiscard]] inline ir::HvlKind StructFieldContainerHvlKind(
    const lang::ResolvedStructField& sf) noexcept {
  if (!sf.unpacked_dims.empty()) {
    const auto k = sf.unpacked_dims[0].kind;
    if (k == lang::RangeDim::Kind::kQueue)
      return ir::HvlKind::kQueue;
    if (k == lang::RangeDim::Kind::kDynamic)
      return ir::HvlKind::kDynArray;
    if (k == lang::RangeDim::Kind::kAssociative)
      return ir::HvlKind::kAssocArray;
  }
  return sf.is_string ? ir::HvlKind::kString : ir::HvlKind::kNone;
}

/// Recursively collects 64-bit embedded handle bit offsets (for GC) and parallel container kinds
/// (non-`kNone` ONLY for queue/dynarray/assoc-array fields that require deep value cloning).
inline void CollectEmbeddedStructHandles(const std::vector<lang::ResolvedStructField>& fields,
                                         uint32_t base_lsb, std::vector<uint32_t>& offsets,
                                         std::vector<ir::HvlKind>& kinds) {
  for (const lang::ResolvedStructField& sf : fields) {
    const uint32_t lsb = base_lsb + sf.lsb_offset;
    if (!sf.unpacked_dims.empty()) {
      const ir::HvlKind ck = StructFieldContainerHvlKind(sf);
      if (ck == ir::HvlKind::kQueue || ck == ir::HvlKind::kDynArray ||
          ck == ir::HvlKind::kAssocArray) {
        offsets.push_back(lsb);
        kinds.push_back(ck);
        continue;
      }
      const uint32_t stride = sf.packed_elem_width;
      if (stride == 0u) {
        continue;
      }
      uint64_t total = 1u;
      bool valid_fixed = true;
      for (const lang::ResolvedUnpackedDim& d : sf.unpacked_dims) {
        if ((d.kind != lang::RangeDim::Kind::kRange && d.kind != lang::RangeDim::Kind::kSize) ||
            d.count == 0u || total > 65536u / d.count) {
          valid_fixed = false;
          break;
        }
        total *= d.count;
      }
      if (!valid_fixed) {
        continue;
      }
      for (uint64_t ei = 0u; ei < total; ++ei) {
        const uint32_t elem_lsb = lsb + static_cast<uint32_t>(ei * stride);
        if (!sf.sub_fields.empty()) {
          CollectEmbeddedStructHandles(sf.sub_fields, elem_lsb, offsets, kinds);
        } else if (stride == 64u && !sf.is_real && !sf.is_void &&
                   (sf.is_string ||
                    (!sf.is_packed && !sf.is_signed && !sf.four_state && sf.packed_dims.empty()))) {
          offsets.push_back(elem_lsb);
          kinds.push_back(sf.is_string ? ir::HvlKind::kString : ir::HvlKind::kNone);
        }
      }
      continue;
    }
    if (!sf.sub_fields.empty()) {
      CollectEmbeddedStructHandles(sf.sub_fields, lsb, offsets, kinds);
    } else if (sf.width == 64u && !sf.is_real && !sf.is_void &&
               (sf.is_string ||
                (!sf.is_packed && !sf.is_signed && !sf.four_state && sf.packed_dims.empty()))) {
      offsets.push_back(lsb);
      kinds.push_back(sf.is_string ? ir::HvlKind::kString : ir::HvlKind::kNone);
    }
  }
}

/// Returns true when `raw` begins with a SystemVerilog built-in / aggregate type keyword so
/// `TryResolveAssocKeyDim` never falls through to a 1-bit `kNamed` lookup if parsing fails.
[[nodiscard]] inline bool IsBuiltinAssocKeyPrefix(std::string_view raw,
                                                  bool& default_signed) noexcept {
  while (!raw.empty() && (raw.front() == ' ' || raw.front() == '\t'))
    raw.remove_prefix(1u);
  size_t end = 0u;
  while (end < raw.size() &&
         ((raw[end] >= 'a' && raw[end] <= 'z') || (raw[end] >= 'A' && raw[end] <= 'Z') ||
          (raw[end] >= '0' && raw[end] <= '9') || raw[end] == '_'))
    ++end;
  const std::string_view w = raw.substr(0u, end);
  if (w == "bit" || w == "logic" || w == "reg" || w == "time" || w == "unsigned") {
    default_signed = (raw.find("signed") != std::string_view::npos &&
                      raw.find("unsigned") == std::string_view::npos);
    return true;
  }
  if (w == "byte" || w == "shortint" || w == "int" || w == "integer" || w == "longint" ||
      w == "signed" || w == "var" || w == "struct" || w == "union" || w == "enum") {
    default_signed = (raw.find("unsigned") == std::string_view::npos);
    return true;
  }
  return false;
}

/// Returns the static subprogram ID when `method` is a non-virtual instance method on `cdef`
/// (IEEE 1800-2023 §8.20), or `std::nullopt` when dynamic virtual dispatch is required.
[[nodiscard]] inline std::optional<uint32_t> ResolveStaticMethodTarget(const ir::SimClassDef& cdef,
                                                                       const std::string& method) {
  const auto vit = cdef.vtable.find(method);
  if (vit == cdef.vtable.end()) {
    return std::nullopt;
  }
  const auto ait = cdef.method_access.find(method);
  if (ait != cdef.method_access.end() && ait->second.is_virtual) {
    return std::nullopt;
  }
  return vit->second;
}

/// Returns true when every non-localparam parameter of `cls` declares a default type or value.
[[nodiscard]] inline bool AllClassParamsHaveDefaults(const lang::ClassDecl& cls) noexcept {
  for (const lang::ParamDecl& p : cls.params) {
    if (p.is_localparam) {
      continue;
    }
    const bool has_default = p.is_type_param ? p.has_default_type : (p.default_value != nullptr);
    if (!has_default) {
      return false;
    }
  }
  return true;
}

/// Returns true when `cls` inherits directly from one of its own type parameters
/// (mixin template pattern, e.g. `class Mixin #(type BASE = int) extends BASE;`).
[[nodiscard]] inline bool IsMixinTypeParamTemplate(const lang::ClassDecl& cls) noexcept {
  if (cls.base_name.empty()) {
    return false;
  }
  const std::string_view base_sv(cls.base_name);
  for (const lang::ParamDecl& p : cls.params) {
    if (p.is_type_param && p.name == base_sv) {
      return true;
    }
  }
  return false;
}

/// Pre-indexed package `import` and `export` declarations for O(1) graph traversal.
struct PkgImportExportIndex {
  std::vector<const lang::ImportDecl*> imports;
  std::vector<const lang::PackageExportDecl*> exports;
};

/// One physical slice backing a child `inout` port (ordered MSB-first).
struct InoutSlice {
  SignalId phys_sig = SignalId::Invalid();
  uint32_t phys_lsb = 0;   ///< 0-based LSB bit offset in `phys_sig`.
  uint32_t child_lsb = 0;  ///< 0-based LSB bit offset in the child port.
  uint32_t width = 1;
};

/// Runtime lowering metadata for a module/interface instance array (`my_if ifs[4](clk);`).
struct InstanceArrayCtx {
  int32_t left = 0;
  int32_t right = 0;
  bool is_interface = false;
  std::vector<size_t> elem_scope_indices;
};

/// Per-elaborated-instance lowering table mapping AST names to IR IDs and aliases.
struct ScopeContext {
  ScopeId scope_id = ScopeId::Invalid();
  std::optional<size_t> parent_ctx_idx;
  const lang::ElaboratedInstance* elab = nullptr;
  std::unordered_map<std::string, SignalId> signals;
  std::unordered_map<std::string, ArrayId> arrays;
  std::unordered_map<std::string, const lang::ResolvedType*> signal_types;
  std::unordered_map<std::string, const lang::ResolvedType*> array_elem_types;
  /// Non-empty when a child `inout` port is aliased directly to parent physical net slices.
  std::unordered_map<std::string, std::vector<InoutSlice>> inout_aliases;
  /// Child instance name -> `ScopeContext` index.
  std::unordered_map<std::string, size_t> child_scopes;
  /// Instance array base name -> element scope indices (`ifs` -> `ifs[0..N-1]`).
  std::unordered_map<std::string, InstanceArrayCtx> instance_arrays;
  /// Interface port name -> active `modport` name (from port decl or connection `.modport`).
  std::unordered_map<std::string, std::string> interface_port_modports;
  /// Scope's default clocking block index into `design_.clockings` (for `##N` cycle delays).
  std::optional<uint32_t> default_clocking_idx;
  /// Local or imported subprogram name -> subprogram ID.
  std::unordered_map<std::string, uint32_t> subprograms;
  /// Instance-local classes declared directly inside this module/interface (`class C ...`).
  std::unordered_map<std::string, ClassId> local_classes;
  /// `ref` port names aliased directly to parent signals or arrays (IEEE 1800-2023 §23.3.2.2).
  std::unordered_set<std::string> ref_ports;
  /// `input`/`output` port names collapsed directly onto parent `SimSignal`s.
  std::unordered_set<std::string> collapsed_ports;
  /// Parent `SignalId::raw` already claimed by one child's collapsed `output` port.
  std::unordered_set<uint32_t> collapsed_output_claimed;
  /// Local signal name -> count of elaborated child non-input port connections referencing it.
  std::unordered_map<std::string, uint32_t> child_non_input_port_writers;
  /// Local signal/port names that carry a declaration `init_expr` in this scope.
  std::unordered_set<std::string> signals_with_init;
  /// Local `kVar` names with a declaration `init_expr` -> t=0 transition edge bitmask
  /// (`kPortEventPosedge`/`kPortEventNegedge`/`kPortEventAny`) suppressed if an input port
  /// collapses directly onto this pre-initialized variable.
  std::unordered_map<std::string, uint8_t> init_var_edge_mask;
  /// Cached port connection map built during `AllocateScopeTree` and consumed in
  /// `LowerScopeBehavior` so `BuildPortConnMap` runs once per instance.
  std::optional<std::unordered_map<std::string, PortConnEntry>> cached_port_conn_map;
  /// Lazily populated O(1) index from instance-array element/base names to `InstanceArrayInfo*`.
  mutable bool instance_array_index_built = false;
  mutable std::unordered_map<std::string_view, const lang::InstanceArrayInfo*>
      instance_array_by_elem;
  mutable std::unordered_map<std::string_view, const lang::InstanceArrayInfo*>
      instance_array_by_base;

  [[nodiscard]] const lang::InstanceArrayInfo* FindInstanceArrayInfo(
      std::string_view inst_name) const {
    if (elab == nullptr) {
      return nullptr;
    }
    const auto& arrs = elab->InstanceArrays();
    if (arrs.empty()) {
      return nullptr;
    }
    if (!instance_array_index_built) {
      instance_array_index_built = true;
      instance_array_by_base.reserve(arrs.size());
      size_t total_elems = 0u;
      for (const lang::InstanceArrayInfo& arr : arrs) {
        total_elems += arr.elem_inst_names.size();
      }
      instance_array_by_elem.reserve(total_elems);
      for (const lang::InstanceArrayInfo& arr : arrs) {
        instance_array_by_base.try_emplace(arr.base_name, &arr);
        for (const std::string& ename : arr.elem_inst_names) {
          instance_array_by_elem.try_emplace(ename, &arr);
        }
      }
    }
    if (const auto it = instance_array_by_elem.find(inst_name);
        it != instance_array_by_elem.end()) {
      return it->second;
    }
    if (const size_t br = inst_name.rfind('['); br != std::string::npos) {
      const std::string_view base = inst_name.substr(0, br);
      if (const auto it = instance_array_by_base.find(base); it != instance_array_by_base.end()) {
        return it->second;
      }
    }
    return nullptr;
  }

  [[nodiscard]] std::optional<SignalId> FindDirectSignal(const std::string& key) const {
    if (const auto it = signals.find(key); it != signals.end()) {
      return it->second;
    }
    return std::nullopt;
  }
  [[nodiscard]] std::optional<ArrayId> FindDirectArray(const std::string& key) const {
    if (const auto it = arrays.find(key); it != arrays.end()) {
      return it->second;
    }
    return std::nullopt;
  }
  [[nodiscard]] const lang::ResolvedType* FindDirectSignalType(const std::string& key) const {
    if (const auto it = signal_types.find(key); it != signal_types.end()) {
      return it->second;
    }
    return nullptr;
  }
  [[nodiscard]] const lang::ResolvedType* FindDirectArrayElemType(const std::string& key) const {
    if (const auto it = array_elem_types.find(key); it != array_elem_types.end()) {
      return it->second;
    }
    return nullptr;
  }
  [[nodiscard]] bool HasDirectBinding(const std::string& key) const {
    return signals.contains(key) || arrays.contains(key) || inout_aliases.contains(key);
  }
};

/// Constant unpacked array localparam stored in a class or local frame environment.
struct ClassConstArrayParam {
  std::vector<lang::ConstValue> elems;
  int64_t left = 0;
  int64_t right = 0;
  std::vector<std::pair<int64_t, int64_t>> dims;  ///< Outer-to-inner `(left, right)` bounds when N-D.
  bool is_four_state = false;
  lang::ResolvedType elem_type;
};

/// Active procedural/subprogram local-slot builder for stack frames and static locals.
struct LocalFrameBuilder {
  const lang::SubprogramDecl* subprogram = nullptr;
  bool assignment_forbidden = false;
  bool inside_fork = false;
  uint64_t frame_id = BumpExprMemoContextEpoch();
  std::vector<ir::LocalSlotMeta>* slots = nullptr;
  std::unordered_map<std::string, uint32_t> slot_by_name;
  std::unordered_map<std::string, lang::ResolvedType> type_by_name;
  /// Static locals inside a non-automatic/static subprogram map to real `SignalId`s.
  std::unordered_map<std::string, SignalId> static_signals;
  std::unordered_map<std::string, ArrayId> static_arrays;
  std::unordered_map<std::string, lang::ResolvedType> static_types;
  /// Compile-time `localparam` / `parameter` bindings declared inside a function/task/block.
  std::unordered_map<std::string, Logic4> local_val_params;
  std::unordered_map<std::string, double> local_real_params;
  std::unordered_map<std::string, std::string> local_str_params;
  std::unordered_map<std::string, ClassConstArrayParam> local_array_params;
  /// Active `import pkg::*;` / `import pkg::sym;` declarations inside this function/task/block.
  std::vector<lang::ImportDecl> local_imports;
  /// `const ref` formal argument names rejected as write targets (IEEE 1800 §13.5.2).
  std::unordered_set<std::string> const_ref_names;
  /// Active §7.12 `with (...)` iterator name -> local slot holding `item.index`.
  std::unordered_map<std::string, uint32_t> array_with_index_slots;
  /// Total unpacked dimension count per local slot index (including typedef unpacked dims).
  std::unordered_map<uint32_t, uint32_t> slot_unpacked_dims;
  /// AST `DataType` pointer per local slot index for struct leaf HVL-handle resolution.
  std::unordered_map<uint32_t, const lang::DataType*> slot_ast_types;
  /// Total unpacked dimension count per static local `SignalId::raw`.
  std::unordered_map<uint32_t, uint32_t> static_sig_unpacked_dims;

  /// Removes any shadowed `localparam` binding for @p name from this frame.
  void EraseLocalParam(std::string_view name) {
    (void)BumpExprMemoContextEpoch();
    const std::string key(name);
    local_val_params.erase(key);
    local_real_params.erase(key);
    local_str_params.erase(key);
    local_array_params.erase(key);
  }

  /// Removes all local slot, static, and localparam bindings for @p name.
  void EraseAllLocalBindings(const std::string& name) {
    (void)BumpExprMemoContextEpoch();
    slot_by_name.erase(name);
    type_by_name.erase(name);
    static_signals.erase(name);
    static_types.erase(name);
    static_arrays.erase(name);
    local_val_params.erase(name);
    local_real_params.erase(name);
    local_str_params.erase(name);
    local_array_params.erase(name);
  }

  void SetLocalValParam(const std::string& name, Logic4 val) {
    (void)BumpExprMemoContextEpoch();
    local_val_params.insert_or_assign(name, std::move(val));
  }

  void SetLocalRealParam(const std::string& name, double val) {
    (void)BumpExprMemoContextEpoch();
    local_real_params.insert_or_assign(name, val);
  }

  void SetLocalStrParam(const std::string& name, std::string val) {
    (void)BumpExprMemoContextEpoch();
    local_str_params.insert_or_assign(name, std::move(val));
  }

  void SetLocalArrayParam(const std::string& name, ClassConstArrayParam val) {
    (void)BumpExprMemoContextEpoch();
    local_array_params.insert_or_assign(name, std::move(val));
  }

  void RestoreLocalValParams(std::unordered_map<std::string, Logic4>&& prev) {
    (void)BumpExprMemoContextEpoch();
    local_val_params = std::move(prev);
  }

  void EraseStaticArray(const std::string& name) {
    (void)BumpExprMemoContextEpoch();
    static_arrays.erase(name);
  }

  void BindStaticArray(const std::string& name, ArrayId id, lang::ResolvedType type) {
    (void)BumpExprMemoContextEpoch();
    slot_by_name.erase(name);
    type_by_name.erase(name);
    static_signals.erase(name);
    static_arrays.insert_or_assign(name, id);
    static_types.insert_or_assign(name, std::move(type));
  }

  void BindStaticSignal(const std::string& name, SignalId ssid, const lang::ResolvedType& type,
                        std::optional<uint32_t> udims = std::nullopt) {
    EraseLocalParam(name);
    slot_by_name.erase(name);
    type_by_name.erase(name);
    static_arrays.erase(name);
    static_signals.insert_or_assign(name, ssid);
    static_types.insert_or_assign(name, type);
    if (udims.has_value()) {
      static_sig_unpacked_dims[ssid.raw] = *udims;
    }
  }

  void InsertStaticSignal(const std::pair<const std::string, SignalId>& entry) {
    (void)BumpExprMemoContextEpoch();
    static_signals.insert(entry);
  }

  void SetSlotUnpackedDims(uint32_t slot, uint32_t udims) {
    (void)BumpExprMemoContextEpoch();
    slot_unpacked_dims[slot] = udims;
  }

  void SetSlotMeta(uint32_t slot, uint32_t udims, const lang::DataType* ast_dt) {
    (void)BumpExprMemoContextEpoch();
    slot_unpacked_dims[slot] = udims;
    slot_ast_types[slot] = ast_dt;
  }

  /// Appends a local slot to `slots` and records its name/type bindings.
  uint32_t AddSlot(std::string name, const lang::ResolvedType& rt, Logic4 init,
                   ir::HvlKind hk = ir::HvlKind::kNone, ClassId cid = ClassId::Invalid(),
                   std::optional<uint32_t> enum_id = std::nullopt,
                   std::optional<uint32_t> covergroup_id = std::nullopt) {
    (void)BumpExprMemoContextEpoch();
    const auto idx = static_cast<uint32_t>(slots->size());
    slots->push_back(ir::LocalSlotMeta{
        .name = name,
        .width = (hk != ir::HvlKind::kNone) ? 64u : rt.width,
        .is_signed = rt.is_signed,
        .four_state = (hk != ir::HvlKind::kNone) ? false : rt.four_state,
        .hvl_kind = hk,
        .class_id = cid,
        .covergroup_id = covergroup_id,
        .enum_id = enum_id,
        .init_val = (hk != ir::HvlKind::kNone) ? Logic4::Zero(64, false) : std::move(init),
    });
    EraseLocalParam(name);
    slot_by_name.insert_or_assign(name, idx);
    type_by_name.insert_or_assign(std::move(name), rt);
    return idx;
  }
};

/// Deferred covergroup body queued during Pass 0 and lowered in Pass 1c.
struct PendingCovergroup {
  uint32_t id = 0;
  const lang::CovergroupDecl* decl = nullptr;
  const lang::ElaboratedInstance* owner_inst = nullptr;
  ClassId owner_class = ClassId::Invalid();
};

/// Deferred subprogram body queued during Pass 2 and lowered in Pass 3.
struct PendingSubprogram {
  uint32_t id = 0;
  std::optional<size_t> scope_idx;  ///< `std::nullopt` for package/class subprogram.
  std::string pkg_name;
  ClassId owner_class = ClassId::Invalid();
  const lang::SubprogramDecl* decl = nullptr;
  const lang::SubprogramDecl* proto_decl = nullptr;  ///< Class `extern` prototype (if out-of-body).
  std::shared_ptr<const lang::GenerateContext> gen_ctx;
};

/// One unpacked array-field index hop along a struct member chain (`s.attr[i][j].x`).
struct StructArrayIndexHop {
  const lang::ResolvedStructField* field = nullptr;
  std::vector<const lang::Expr*> indices;
};

/// Result of flattening one or more `StructArrayIndexHop` steps into a bit offset.
struct FlattenedStructOffset {
  bool static_oob = false;
  uint32_t static_lsb = 0;       ///< Valid when `dyn_lsb == nullptr && !static_oob`.
  ir::IrExprPtr dyn_lsb;         ///< Non-null when any index is dynamic (64-bit signed offset).
  ir::IrExprPtr in_bounds_cond;  ///< Known 1-bit (`=== 1'b1`) guard when any index is dynamic.
};

/// Resolved packed/unpacked struct/union member chain from root expression down to a leaf field.
struct StructFieldChain {
  const lang::Expr* root_expr = nullptr;
  uint32_t lsb_offset = 0;
  uint32_t width = 1;
  bool is_signed = false;
  bool four_state = true;
  bool static_oob = false;
  std::vector<StructArrayIndexHop> index_hops;
  ir::IrExprPtr dyn_lsb_offset;
  ir::IrExprPtr in_bounds_cond;
  const lang::ResolvedStructField* leaf_field = nullptr;
  std::unique_ptr<ir::TaggedMemberCheck> tag_check;
};

/// Constant unpacked array localparam stored in a class specialization environment.
/// Type/value/real/string/array parameter bindings and local typedefs for a specialized class.
struct ClassParamEnv {
  std::unordered_map<std::string, lang::ResolvedType> type_params;
  std::unordered_map<std::string, const lang::CompactVector<lang::RangeDim>*>
      type_param_unpacked_dims;
  std::unordered_map<std::string, Logic4> val_params;
  std::unordered_map<std::string, double> real_params;
  std::unordered_map<std::string, std::string> str_params;
  std::unordered_map<std::string, ClassConstArrayParam> array_params;
  std::unordered_map<std::string, std::shared_ptr<const sv::sema::AggregateConstValue>>
      aggregate_params;
  std::unordered_map<std::string, lang::ResolvedType> typedefs;
};

/// Resolved base-class target after dereferencing class/package/`$unit`/scope typedef chains.
struct ResolvedBaseTypedef {
  std::string base_name;
  std::string def_pkg;
  const lang::CompactVector<lang::ClassParamArg>* param_args = nullptr;
};

/// Raw class declaration collected from packages or elaborated module/interface instances.
struct CollectedClass {
  const lang::ClassDecl* decl = nullptr;
  const lang::ElaboratedInstance* owner_inst = nullptr;
  std::string pkg_name;
  std::string qualified_name;  ///< Non-empty for nested classes (`Outer::Nested`).
  const lang::ClassDecl* enclosing_decl = nullptr;  ///< Enclosing class AST for nested classes.
};

/// Active array-reduction iterator context inside a CRV constraint expression.
struct ConstraintReduceCtx {
  std::string iter_name;
  std::string index_var;
  std::string array_name;
  uint32_t elem_width = 32;
  bool elem_signed = false;
  ClassId elem_class_id = ClassId::Invalid();
};

/// Key/element classification for an associative array dimension or expression.
struct AssocKeyInfo {
  bool is_string = false;
  uint32_t key_width = 0;
  bool key_signed = true;
  ClassId key_class_id = ClassId::Invalid();
  std::optional<uint32_t> key_enum_id;
  ir::HvlKind elem_kind = ir::HvlKind::kNone;
};

/// Paired fixed-array lvalue/rvalue operands for aggregate array assignments or comparisons.
struct FixedArrayPair {
  ir::IrLvalue target;
  ir::IrExprPtr left;
  ir::IrExprPtr right;
};

/// Parsed SystemVerilog time literal scaled into the active scope's simulation precision.
struct ParsedTimeLiteral {
  uint64_t int_units = 0;
  double real_units = 0.0;
  bool is_real = false;
  bool is_step = false;
};

/// Deferred package/unit/class-static variable initializer lowered in Pass 3b.
struct PendingGlobalInit {
  const lang::VarDecl* decl = nullptr;
  SignalId signal = SignalId::Invalid();
  ArrayId array = ArrayId::Invalid();
  std::string pkg_name;
  ClassId owner_class = ClassId::Invalid();
  std::optional<size_t> scope_idx;
  std::shared_ptr<const lang::GenerateContext> gen_ctx;
  std::unordered_map<std::string, SignalId> local_static_signals;
  std::unordered_map<std::string, lang::ResolvedType> local_static_types;
  std::unordered_map<std::string, Logic4> local_val_params;
};

/// Auto-synthesized default `new()` constructor record for classes lacking an explicit one.
struct SynthesizedCtor {
  uint32_t sub_id = 0;
  ClassId class_id = ClassId::Invalid();
  std::optional<size_t> scope_idx;
  std::string pkg_name;
  std::optional<uint32_t> forward_base_ctor;
};

/// Generic non-copyable, non-movable RAII guard that saves a slot and restores it on exit.
template <typename T>
class ScopedValue {
 public:
  /// Saves `slot` by move, assigns `next`, and restores the previous value on destruction.
  ScopedValue(T& slot, T next) noexcept(std::is_nothrow_move_constructible_v<T> &&
                                        std::is_nothrow_move_assignable_v<T>)
      : slot_(slot), prev_(std::move(slot)) {
    slot_ = std::move(next);
    (void)BumpExprMemoContextEpoch();
  }
  /// Saves a copy of `slot` without modifying it, restoring the snapshot on destruction.
  explicit ScopedValue(T& slot) noexcept(std::is_nothrow_copy_constructible_v<T>)
      : slot_(slot), prev_(slot) {
    (void)BumpExprMemoContextEpoch();
  }
  ~ScopedValue() noexcept(std::is_nothrow_move_assignable_v<T>) {
    slot_ = std::move(prev_);
    (void)BumpExprMemoContextEpoch();
  }
  ScopedValue(const ScopedValue&) = delete;
  ScopedValue& operator=(const ScopedValue&) = delete;
  ScopedValue(ScopedValue&&) = delete;
  ScopedValue& operator=(ScopedValue&&) = delete;

 private:
  T& slot_;
  T prev_;
};

/// RAII guard pushing and restoring `Lowerer::active_gen_ctx_` and `Lowerer::active_gen_scope_`.
class ScopedGenCtx {
 public:
  ScopedGenCtx(const lang::GenerateContext*& ctx_slot, std::optional<size_t>& scope_slot,
               const lang::GenerateContext* next_ctx, std::optional<size_t> next_scope) noexcept
      : ctx_slot_(ctx_slot), scope_slot_(scope_slot), prev_ctx_(ctx_slot), prev_scope_(scope_slot) {
    ctx_slot_ = next_ctx;
    scope_slot_ = (next_ctx != nullptr) ? next_scope : std::nullopt;
    (void)BumpExprMemoContextEpoch();
  }
  ~ScopedGenCtx() noexcept {
    ctx_slot_ = prev_ctx_;
    scope_slot_ = prev_scope_;
    (void)BumpExprMemoContextEpoch();
  }
  ScopedGenCtx(const ScopedGenCtx&) = delete;
  ScopedGenCtx& operator=(const ScopedGenCtx&) = delete;

 private:
  const lang::GenerateContext*& ctx_slot_;
  std::optional<size_t>& scope_slot_;
  const lang::GenerateContext* prev_ctx_;
  std::optional<size_t> prev_scope_;
};

/// Result of innermost-first generate-scoped signal/array binding lookup.
struct ScopeBinding {
  std::optional<SignalId> signal;
  std::optional<ArrayId> array;
  const lang::ResolvedType* type = nullptr;
};

/// Collects all plain unqualified identifiers appearing anywhere in an arbitrary AST expression,
/// and optionally records all `MemberExpr::member` leaf names into @p member_out.
void CollectAllPlainIdents(const lang::Expr* expr, std::unordered_set<std::string>& out,
                           std::unordered_set<std::string>* member_out = nullptr);

/// Bitmask flags for event-control edge sensitivity on local signals/ports (time-0 init guard).
inline constexpr uint8_t kPortEventPosedge = 1u << 0;
inline constexpr uint8_t kPortEventNegedge = 1u << 1;
inline constexpr uint8_t kPortEventAny = 1u << 2;

/// Category of a hierarchical XMR target recorded during port-collapse AST pre-scan.
enum class PortCollapseXmrKind : uint8_t {
  kForce = 0,     ///< `force`/`release`/`assign`/`deassign` target (also implies write).
  kWrite = 1,     ///< Hierarchical procedural/continuous/port/call write target.
  kClocking = 2,  ///< Hierarchical event or signal referenced by a `ClockingDecl`.
};

/// One segment of a recorded hierarchical XMR path (e.g., `g[0]`, `g[i]`, `u_dut`, `clk`).
struct RecordedXmrSegment {
  std::string name;
  std::optional<int64_t> index;
  bool has_dynamic_index = false;

  [[nodiscard]] bool operator==(const RecordedXmrSegment&) const noexcept = default;
  [[nodiscard]] bool operator<(const RecordedXmrSegment& rhs) const noexcept {
    if (name != rhs.name) {
      return name < rhs.name;
    }
    if (index != rhs.index) {
      return index < rhs.index;
    }
    return has_dynamic_index < rhs.has_dynamic_index;
  }
};

/// Structured XMR target collected during O(AST) pre-scan and resolved against `elab_.roots`.
struct RecordedXmrTarget {
  const lang::ModuleDecl* owner_mod = nullptr;
  std::vector<RecordedXmrSegment> segments;
  bool is_rooted = false;
  bool has_dynamic_index = false;
  bool in_generate = false;
  PortCollapseXmrKind kind = PortCollapseXmrKind::kWrite;

  [[nodiscard]] bool operator==(const RecordedXmrTarget&) const noexcept = default;
  [[nodiscard]] bool operator<(const RecordedXmrTarget& rhs) const noexcept {
    if (owner_mod != rhs.owner_mod) {
      return std::less<const lang::ModuleDecl*>{}(owner_mod, rhs.owner_mod);
    }
    if (kind != rhs.kind) {
      return kind < rhs.kind;
    }
    if (is_rooted != rhs.is_rooted) {
      return is_rooted < rhs.is_rooted;
    }
    if (in_generate != rhs.in_generate) {
      return in_generate < rhs.in_generate;
    }
    if (has_dynamic_index != rhs.has_dynamic_index) {
      return has_dynamic_index < rhs.has_dynamic_index;
    }
    return segments < rhs.segments;
  }
};

/// O(AST) pre-scan summary guarding input/output port feedthrough collapsing.
struct PortCollapseAnalysis {
  /// Per-module local names targeted by `force`/`release`/`assign`/`deassign`.
  std::unordered_map<const lang::ModuleDecl*, std::unordered_set<std::string>> forced_local_names;
  /// Instance-scoped signals targeted by hierarchical `force`/`release`/`assign`/`deassign`.
  std::unordered_map<const lang::ElaboratedInstance*, std::unordered_set<std::string>>
      forced_inst_signals;
  /// Instance-scoped signals written via XMR or child non-input port connections.
  std::unordered_map<const lang::ElaboratedInstance*, std::unordered_set<std::string>>
      xmr_written_inst_signals;
  /// Instance-scoped signals referenced in a `ClockingDecl` event or target.
  std::unordered_map<const lang::ElaboratedInstance*, std::unordered_set<std::string>>
      clocking_inst_signals;
  /// Instance-scoped signals driven by a clocking `output`/`inout` (directly or transitively).
  std::unordered_map<const lang::ElaboratedInstance*, std::unordered_set<std::string>>
      clocking_driven_inst_signals;
  /// Conservative fallback terminal leaf names for unresolved `ForceReleaseStmt` XMR paths.
  std::unordered_set<std::string> forced_xmr_leaf_names;
  /// Conservative fallback terminal leaf names for unresolved XMR write paths.
  std::unordered_set<std::string> xmr_written_leaf_names;
  /// Conservative fallback terminal leaf names for unresolved `ClockingDecl` XMR paths.
  std::unordered_set<std::string> clocking_xmr_leaf_names;
  /// Per-module local names written directly in the module body (assign/proc/gate/alias/init/etc.).
  std::unordered_map<const lang::ModuleDecl*, std::unordered_set<std::string>>
      body_written_local_names;
  /// Per-module local names written via child instance non-input ports in AST.
  std::unordered_map<const lang::ModuleDecl*, std::unordered_set<std::string>>
      child_written_local_names;
  /// Per-module local names referenced in a `ClockingDecl`.
  std::unordered_map<const lang::ModuleDecl*, std::unordered_set<std::string>> clocking_local_names;
  /// Per-module local names declared with explicit drive strength or charge strength.
  std::unordered_map<const lang::ModuleDecl*, std::unordered_set<std::string>>
      has_strength_or_delay;
  /// Modules containing a `SpecifyBlockDecl`, UDP primitive, or delayed gate timing path.
  std::unordered_set<const lang::ModuleDecl*> modules_with_specify;
  /// Per-module local signal names appearing in `@(...)` event controls -> edge sensitivity mask.
  std::unordered_map<const lang::ModuleDecl*, std::unordered_map<std::string, uint8_t>>
      event_sensitive_local_edges;
  /// Modules containing an `@*` / `@(*)` implicit event control.
  std::unordered_set<const lang::ModuleDecl*> modules_with_star_event;
  /// Subprogram names declaring at least one `output`/`inout`/`ref` formal argument.
  std::unordered_set<std::string> subprograms_with_writable_args;
  /// Structured XMR targets collected during AST pre-scan and resolved against `elab_.roots`.
  std::vector<RecordedXmrTarget> recorded_xmrs;
  /// Set when `$sdf_annotate` or UVM HDL backdoor write DPI calls/imports are detected.
  bool disable_all_collapse = false;
};

/// Resolves `analysis.recorded_xmrs` against `elab.roots` into instance-scoped exclusion sets
/// (falling back to terminal leaf names only when a path cannot be statically resolved).
void ResolvePortCollapseXmrs(const lang::ElaboratedDesign& elab, PortCollapseAnalysis& analysis);

/// Returns true if any `ClockingDecl` directly on `inst` references `name`.
[[nodiscard]] bool ClockingRefsName(const lang::ElaboratedInstance& inst,
                                    std::string_view name) noexcept;

/// Returns true if any `ClockingDecl` directly on `inst` drives `name` (`output` or `inout`).
[[nodiscard]] bool ClockingDrivesName(const lang::ElaboratedInstance& inst,
                                      std::string_view name) noexcept;

/// Propagates clocking port references and clocking-driven input wires upward through hierarchy.
void PropagateClockingPortRefs(const lang::ElaboratedDesign& elab, PortCollapseAnalysis& analysis);

/// Parses a static integer literal (with optional unary +/- and SV base prefix) for XMR indexing.
[[nodiscard]] inline std::optional<int64_t> TryParsePortCollapseIndex(
    const lang::Expr* expr) noexcept {
  if (expr == nullptr) {
    return std::nullopt;
  }
  if (const auto* un = std::get_if<lang::UnaryExpr>(&expr->node); un != nullptr) {
    if (un->op == lang::UnaryOp::kPlus) {
      return TryParsePortCollapseIndex(un->operand.get());
    }
    if (un->op == lang::UnaryOp::kMinus) {
      const auto v = TryParsePortCollapseIndex(un->operand.get());
      return (v && *v != std::numeric_limits<int64_t>::min()) ? std::optional<int64_t>(-*v)
                                                              : std::nullopt;
    }
    return std::nullopt;
  }
  const auto* lit = std::get_if<lang::IntLiteralExpr>(&expr->node);
  if (lit == nullptr || lit->raw.empty()) {
    return std::nullopt;
  }
  std::string_view s(lit->raw);
  int base = 10;
  if (const size_t tick = s.find('\''); tick != std::string_view::npos) {
    s.remove_prefix(tick + 1u);
    if (!s.empty() && (s[0] == 's' || s[0] == 'S')) {
      s.remove_prefix(1u);
    }
    if (s.empty()) {
      return std::nullopt;
    }
    const char b = s[0];
    s.remove_prefix(1u);
    base = (b == 'd' || b == 'D')   ? 10
           : (b == 'h' || b == 'H') ? 16
           : (b == 'b' || b == 'B') ? 2
           : (b == 'o' || b == 'O') ? 8
                                    : 0;
    if (base == 0) {
      return std::nullopt;
    }
  }
  char buf[64];
  size_t n = 0u;
  for (char c : s) {
    if (c != '_' && c != ' ' && c != '\t') {
      if (n >= sizeof(buf)) {
        return std::nullopt;
      }
      if (c >= 'A' && c <= 'Z') {
        c = static_cast<char>(c - 'A' + 'a');
      }
      buf[n++] = c;
    }
  }
  if (n == 0u) {
    return std::nullopt;
  }
  int64_t val = 0;
  const auto [ptr, ec] = std::from_chars(buf, buf + n, val, base);
  return (ec == std::errc{} && ptr == buf + n) ? std::optional<int64_t>(val) : std::nullopt;
}

/// Returns the terminal `.member` leaf name if `expr` is a `MemberExpr` (possibly wrapped by
/// trailing `IndexExpr` / `SliceExpr`), or empty string_view otherwise.
[[nodiscard]] inline std::string_view FindTerminalXmrLeaf(const lang::Expr* expr) noexcept {
  while (expr != nullptr) {
    if (const auto* mem = std::get_if<lang::MemberExpr>(&expr->node); mem != nullptr) {
      return mem->member;
    }
    if (const auto* ix = std::get_if<lang::IndexExpr>(&expr->node); ix != nullptr) {
      expr = ix->base.get();
    } else if (const auto* sl = std::get_if<lang::SliceExpr>(&expr->node); sl != nullptr) {
      expr = sl->base.get();
    } else {
      break;
    }
  }
  return {};
}

/// Peels a hierarchical `MemberExpr`/`IndexExpr`/`SliceExpr` chain into `out.segments`.
[[nodiscard]] inline bool ExtractPortCollapseXmrChain(const lang::Expr* expr,
                                                      RecordedXmrTarget& out) {
  if (expr == nullptr) {
    return false;
  }
  if (const auto* id = std::get_if<lang::IdentExpr>(&expr->node); id != nullptr) {
    if (!id->package_scope.empty() || !id->scope_chain.empty() || id->name.empty()) {
      return false;
    }
    if (id->name == "$root") {
      out.is_rooted = true;
      return true;
    }
    out.segments.push_back(RecordedXmrSegment{.name = id->name});
    return true;
  }
  if (const auto* mem = std::get_if<lang::MemberExpr>(&expr->node); mem != nullptr) {
    if (mem->member.empty() || !ExtractPortCollapseXmrChain(mem->base.get(), out)) {
      return false;
    }
    out.segments.push_back(RecordedXmrSegment{.name = mem->member});
    return true;
  }
  if (const auto* ix = std::get_if<lang::IndexExpr>(&expr->node); ix != nullptr) {
    if (!ExtractPortCollapseXmrChain(ix->base.get(), out) || out.segments.empty()) {
      return false;
    }
    RecordedXmrSegment& last = out.segments.back();
    const auto val = TryParsePortCollapseIndex(ix->index.get());
    if (val.has_value() && !last.index.has_value() && !last.has_dynamic_index) {
      last.index = *val;
    } else {
      last.index = std::nullopt;
      last.has_dynamic_index = true;
      out.has_dynamic_index = true;
    }
    return true;
  }
  if (const auto* sl = std::get_if<lang::SliceExpr>(&expr->node); sl != nullptr) {
    return ExtractPortCollapseXmrChain(sl->base.get(), out) && !out.segments.empty();
  }
  return false;
}

/// Static bit-slice range summary for `always_ff` single-driver validation (§9.2.2.4).
struct FfSliceRange {
  uint32_t lo = 0;
  uint32_t hi = 0;
  uint32_t stride = 0;
  uint32_t in_lo = 0;
  uint32_t in_hi = 0;
};

/// One signal bit-range write recorded for `always_ff` multi-driver checking.
struct FfBitRangeWrite {
  uint32_t proc_idx = 0;
  ir::SimProcessKind kind = ir::SimProcessKind::kInitial;
  FfSliceRange slice;
  SourceLoc loc = SourceLoc::Unknown();
};

/// One unpacked array element write recorded for `always_ff` multi-driver checking.
struct FfArrayElemWrite {
  uint32_t proc_idx = 0;
  ir::SimProcessKind kind = ir::SimProcessKind::kInitial;
  std::vector<std::optional<int64_t>> const_indices;
  FfSliceRange elem_slice;
  SourceLoc loc = SourceLoc::Unknown();
};

/// Discriminator distinguishing continuous assigns from procedural processes in template cache
/// keys.
enum class TemplateItemKind : uint8_t {
  kContinuousAssign = 0,
  kProcess = 1,
};

/// Cache key uniquely identifying one shareable canonical RTL process template.
struct ProcessTemplateKey {
  const lang::CanonicalInstanceBody* body = nullptr;
  TemplateItemKind kind = TemplateItemKind::kProcess;
  uint32_t item_index = 0;
  int32_t ts_unit_exp = -9;
  int32_t ts_prec_exp = -9;
  bool has_timescale = false;
  bool is_net_target = false;

  bool operator==(const ProcessTemplateKey&) const noexcept = default;
};

/// Hash functor for `ProcessTemplateKey`.
struct ProcessTemplateKeyHash {
  [[nodiscard]] size_t operator()(const ProcessTemplateKey& k) const noexcept {
    uint64_t h = reinterpret_cast<std::uintptr_t>(k.body);
    auto mix = [&](uint64_t v) noexcept { h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6u) + (h >> 2u); };
    mix(static_cast<uint64_t>(k.kind));
    mix(k.item_index);
    mix(static_cast<uint64_t>(static_cast<uint32_t>(k.ts_unit_exp)));
    mix(static_cast<uint64_t>(static_cast<uint32_t>(k.ts_prec_exp)));
    mix((k.has_timescale ? 1ULL : 0ULL) | (k.is_net_target ? 2ULL : 0ULL));
    return static_cast<size_t>(h);
  }
};

/// Cached canonical port+signal name layout for one `CanonicalInstanceBody`.
struct BodyTemplateSlotLayout {
  std::vector<std::string> sig_names;
  std::vector<std::string> arr_names;
};

/// Validates pure-local RTL eligibility for a prototype `SimProcess` without mutating it.
[[nodiscard]] bool ValidateProcessTemplateCandidate(
    const ir::SimDesign& design, const ir::SimProcess& proc,
    const std::unordered_map<uint32_t, uint32_t>& sig_to_slot,
    const std::unordered_map<uint32_t, uint32_t>& arr_to_slot,
    const std::function<bool(uint32_t)>& is_pure_sub, std::unordered_set<uint32_t>& used_sig_slots,
    std::unordered_set<uint32_t>& used_arr_slots, uint32_t& net_target_slot,
    uint32_t& net_slice_lsb, uint32_t& net_width);

/// Extracts the conservative written bit range (including aligned strided dynamic slices)
/// for an `always_ff` single-driver check, optionally resolving template signal slot widths.
[[nodiscard]] FfSliceRange ExtractWriteSliceRange(
    const ir::SimDesign& design, const ir::OptionalBox<ir::BitSliceTarget>& slice,
    uint32_t full_width, const ir::ProcessTemplate* tmpl = nullptr) noexcept;

/// Rewrites concrete `SignalId`/`ArrayId` references in `proc` into tagged template slots in place.
void RewriteProcessTemplateSlots(ir::SimProcess& proc,
                                 const std::unordered_map<uint32_t, uint32_t>& sig_to_slot,
                                 const std::unordered_map<uint32_t, uint32_t>& arr_to_slot);

/// RAII guard pushing and restoring `Lowerer::current_pkg_ctx_`.
using ScopedPkgCtx = ScopedValue<std::string>;

/// RAII guard pushing and restoring `Lowerer::current_class_`.
using ScopedClassCtx = ScopedValue<ClassId>;

/// RAII guard saving/restoring `block_typedefs_` and merging or resetting
/// `active_local_imports_` across lexical blocks, subprograms, and pure-function inlining.
class ScopedScopeState {
 public:
  ScopedScopeState(const std::vector<lang::ImportDecl>*& imp_slot,
                   const lang::CompactVector<lang::ImportDecl>& add_imports,
                   std::unordered_map<std::string, lang::ResolvedType>& td_slot,
                   bool reset_outer = false)
      : imp_slot_(imp_slot),
        prev_imp_(imp_slot),
        td_slot_(td_slot),
        prev_tds_(reset_outer ? std::move(td_slot) : td_slot) {
    if (reset_outer) {
      td_slot_.clear();
      owned_imps_.assign(add_imports.begin(), add_imports.end());
      imp_slot_ = owned_imps_.empty() ? nullptr : &owned_imps_;
    } else if (!add_imports.empty()) {
      if (prev_imp_ != nullptr) {
        owned_imps_ = *prev_imp_;
      }
      owned_imps_.insert(owned_imps_.end(), add_imports.begin(), add_imports.end());
      imp_slot_ = &owned_imps_;
    }
    (void)BumpExprMemoContextEpoch();
  }
  ~ScopedScopeState() {
    imp_slot_ = prev_imp_;
    td_slot_ = std::move(prev_tds_);
    (void)BumpExprMemoContextEpoch();
  }
  ScopedScopeState(const ScopedScopeState&) = delete;
  ScopedScopeState& operator=(const ScopedScopeState&) = delete;
  ScopedScopeState(ScopedScopeState&&) = delete;
  ScopedScopeState& operator=(ScopedScopeState&&) = delete;

 private:
  const std::vector<lang::ImportDecl>*& imp_slot_;
  const std::vector<lang::ImportDecl>* prev_imp_;
  std::vector<lang::ImportDecl> owned_imps_;
  std::unordered_map<std::string, lang::ResolvedType>& td_slot_;
  std::unordered_map<std::string, lang::ResolvedType> prev_tds_;
};

}  // namespace svpp::frontend::detail
