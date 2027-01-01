// =============================================================================
// svpp/ir/design.hpp — Format-Neutral Immutable Simulation IR (`SimDesign`)
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// `svpp_ir` is the strict architectural seam between the compiler frontend
// (`svlang/c++` `sv::syntax`/`sv::sema` + `svpp_frontend`) and the simulation /
// debug backends (`svpp_sim`, `svpp_wavedb`, `svpp_query`, `svpp_sc`,
// `svpp_vpi`, `svpp_dpi`):
//
//   sv::sema (AST/Elab) ──► svpp_frontend ──► svpp_ir::SimDesign ──► svpp_sim
//                                                 │
//                                                 ├── Zero dependency on sv::syntax/sv::sema!
//                                                 ├── Dense uint32_t IDs everywhere
//                                                 └── Immutable after elaboration
//
// `design.hpp` is the umbrella header re-exporting `types.hpp`, `expr.hpp`,
// `stmt.hpp`, `sva.hpp`, `cov.hpp`, `crv.hpp`, `gate_switch.hpp`, and
// `gls_timing.hpp`, and declaring the top-level runtime containers
// (`SimClockingBlock`, `SimSubprogram`, `SimProcess`, `SimCovergroup`, and
// `SimDesign`).
//
// Because `SimDesign` is completely immutable once constructed, Taskflow worker
// threads in `svpp_sim` read it concurrently with zero synchronization overhead.
// =============================================================================

/// @file design.hpp
/// @brief Top-level umbrella header for `svpp_ir` defining `SimClockingBlock`,
///        `SimSubprogram`, `SimProcess`, `SimCovergroup`, and `SimDesign`.

#pragma once

#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/ids.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/ir/cov.hpp"
#include "svpp/ir/crv.hpp"
#include "svpp/ir/expr.hpp"
#include "svpp/ir/gate_switch.hpp"
#include "svpp/ir/gls_timing.hpp"
#include "svpp/ir/stmt.hpp"
#include "svpp/ir/sva.hpp"
#include "svpp/ir/types.hpp"

namespace svpp::ir {

/// @brief Elaborated IEEE 1800-2023 §14 `clocking` block timing and skew metadata.
struct SimClockingBlock {
  std::string name;                          ///< Clocking block identifier.
  ScopeId owner_scope = ScopeId::Invalid();  ///< Enclosing module/interface/program scope.
  SignalId clock_sig = SignalId::Invalid();  ///< Primary clocking event signal.
  IrEdge clock_edge = IrEdge::kPosedge;      ///< Primary clocking event edge.
  std::shared_ptr<IrExpr> iff_expr;          ///< Optional `clocking cb @(edge clk iff cond)`.
  bool is_default = false;                   ///< True for `default clocking` in `owner_scope`.
  uint64_t input_skew = 0;                   ///< Default positive input skew (0 = `#1step`/`#0`).
  bool default_input_is_zero = false;        ///< True if `default input #0;` (Observed region).
  uint64_t output_skew = 0;                  ///< Default positive output skew (`#0` = 0).
  std::unordered_map<std::string, SignalId> signals;         ///< Member name -> target SignalId.
  std::unordered_map<std::string, ArrayId> arrays;           ///< Member name -> target ArrayId for unpacked array clockvars.
  std::unordered_map<std::string, uint64_t> input_skews;     ///< Per-signal input skew overrides.
  std::unordered_map<std::string, bool> input_is_zero_skew;  ///< Per-signal `#0` input skew flag.
  std::unordered_map<std::string, uint64_t> output_skews;    ///< Per-signal output skew overrides.
  /// Dedicated net driver slot `(NetId, DriverId)` for output/inout clocking signals targeting
  /// nets.
  std::unordered_map<std::string, std::pair<NetId, DriverId>> output_net_drivers;
};

/// @brief Elaborated SystemVerilog `function`/`task` or DPI-C `import` subprogram.
struct SimSubprogram {
  uint32_t id = 0;                           ///< Dense index in `SimDesign::subprograms`.
  std::string full_path;                     ///< Qualified hierarchical or class method name.
  TimescaleInfo timescale{};                 ///< Active timescale for delays inside body.
  bool has_timescale = false;                ///< True when explicit timescale applies.
  bool is_task = false;                      ///< True for `task`, false for `function`.
  bool is_automatic = false;                 ///< True for `automatic` lifetime.
  bool returns_void = true;                  ///< True when return type is `void`.
  uint32_t return_slot = 0;                  ///< Slot `0` holds implicit return variable.
  uint32_t return_width = 1;                 ///< Return value bit width.
  bool return_signed = false;                ///< Return value signedness.
  bool return_four_state = true;             ///< Return value 4-state flag.
  bool return_is_real = false;               ///< True when returning `real`/`realtime`.
  bool return_is_shortreal = false;          ///< True when returning `shortreal`.
  bool is_dpi_import = false;                ///< True for IEEE 1800 §35 `import "DPI-C"`.
  bool dpi_is_context = false;               ///< True for `import "DPI-C" context`.
  std::string dpi_c_name;                    ///< External C symbol name for DPI import.
  ScopeId dpi_scope = ScopeId::Invalid();    ///< Scope bound for `svGetScope()`.
  ScopeId owner_scope = ScopeId::Invalid();  ///< Enclosing declaration scope.
  DpiTypeKind return_dpi_type = DpiTypeKind::kVoid;  ///< DPI-C return ABI category.
  std::vector<SubprogramArgMeta> args;               ///< Ordered formal parameter descriptors.
  std::vector<LocalSlotMeta> locals;                 ///< Local variable slot descriptors.
  std::vector<IrStmtPtr> body;                       ///< Subprogram body statements.
  SourceLoc loc = SourceLoc::Unknown();              ///< Declaration source location.
};

/// @brief IEEE 1800-2023 §35 `export "DPI-C"` binding record.
struct SimDpiExport {
  std::string c_name;                  ///< Exported C linkage name.
  std::string sv_name;                 ///< SystemVerilog function/task identifier.
  uint32_t subprogram_id = 0;          ///< Target index in `SimDesign::subprograms`.
  ScopeId scope = ScopeId::Invalid();  ///< Scope registered for `svGetScopeFromName()`.
};

/// @brief Simulation process category (IEEE 1800-2023 §9 / §10 / §28).
enum class SimProcessKind : uint8_t {
  kInitial,           ///< `initial` procedural block.
  kFinal,             ///< `final` end-of-simulation block.
  kAlways,            ///< General `always` procedural block.
  kAlwaysComb,        ///< Combinational `always_comb` block.
  kAlwaysFf,          ///< Sequential `always_ff` block.
  kAlwaysLatch,       ///< Level-sensitive `always_latch` block.
  kContinuousAssign,  ///< Continuous `assign` statement.
  kGatePrimitive,     ///< Built-in Boolean or tri-state gate primitive.
};

/// @brief Built-in IEEE 1800-2023 §28 gate primitive opcode.
enum class SimGateKind : uint8_t {
  kAnd,     ///< `and`
  kNand,    ///< `nand`
  kOr,      ///< `or`
  kNor,     ///< `nor`
  kXor,     ///< `xor`
  kXnor,    ///< `xnor`
  kBuf,     ///< `buf`
  kNot,     ///< `not`
  kBufif0,  ///< `bufif0` (active-low tri-state buffer)
  kBufif1,  ///< `bufif1` (active-high tri-state buffer)
  kNotif0,  ///< `notif0` (active-low tri-state inverter)
  kNotif1,  ///< `notif1` (active-high tri-state inverter)
};

/// @brief Continuous-assign or tri-state gate driver target into a multi-driver `SimNet`.
struct NetDriverTarget {
  NetId net = NetId::Invalid();           ///< Target resolved net.
  DriverId driver = DriverId::Invalid();  ///< Allocated driver slot on `net`.
  uint32_t slice_lsb = 0;                 ///< Bit slice LSB within `net`.
  uint32_t width = 1;                     ///< Driven slice width in bits.
};

/// @brief Evaluation descriptor for a built-in gate primitive process
/// (`SimProcessKind::kGatePrimitive`).
struct GateEvalSpec {
  SimGateKind kind = SimGateKind::kBufif1;    ///< Gate primitive opcode.
  uint32_t width = 1;                         ///< Output vector width.
  IrExprPtr data_expr;                        ///< Primary input operand.
  IrExprPtr ctrl_expr;                        ///< Control input for `bufif*`/`notif*`.
  std::vector<IrExprPtr> extra_inputs;        ///< Additional inputs for multi-input gates.
  std::optional<NetDriverTarget> net_target;  ///< Target `SimNet` driver (when driving a net).
  std::optional<IrLvalue> direct_target;      ///< Direct signal lvalue (single-driver fast path).
};

/// @brief Type signature metadata for one canonical signal slot referenced by a `ProcessTemplate`.
struct TemplateSigSlotMeta {
  uint32_t slot = 0;       ///< Zero-based index into `SimScope::template_sig_table`.
  uint32_t width = 1;      ///< Expected packed bit width of the bound signal.
  bool is_signed = false;  ///< Expected signedness of the bound signal.
  bool four_state = true;  ///< Expected 4-state storage flag of the bound signal.
};

/// @brief Type signature metadata for one canonical unpacked array slot in a `ProcessTemplate`.
struct TemplateArrSlotMeta {
  uint32_t slot = 0;            ///< Zero-based index into `SimScope::template_arr_table`.
  uint32_t elem_width = 1;      ///< Expected element bit width of the bound array.
  bool elem_signed = false;     ///< Expected element signedness of the bound array.
  bool elem_four_state = true;  ///< Expected element 4-state flag of the bound array.
  uint32_t dim_count = 1;       ///< Expected number of unpacked dimensions.
};

/// @brief Canonical pure-local RTL process body shared across structurally identical instances.
struct ProcessTemplate {
  TemplateId id = TemplateId::Invalid();  ///< Dense index in `SimDesign::process_templates`.
  SimProcessKind kind = SimProcessKind::kAlwaysComb;  ///< Process category of templated instances.
  std::vector<LocalSlotMeta> locals;                  ///< Shared process-local automatic variables.
  IrStmtPtr body;                              ///< Shared procedural body or direct assign stmt.
  IrExprPtr cont_rhs;                          ///< Shared RHS expression for net-driving `assign`.
  std::vector<TemplateSigSlotMeta> sig_slots;  ///< Referenced signal slots and expected types.
  std::vector<TemplateArrSlotMeta> arr_slots;  ///< Referenced array slots and expected types.
  std::vector<uint32_t> read_sig_slots;        ///< Static signal slot fanin (populated in Pass 5).
  std::vector<uint32_t> read_arr_slots;        ///< Static array slot fanin (populated in Pass 5).
  std::vector<uint32_t> write_sig_slots;       ///< Static signal slot fanout (populated in Pass 5).
  std::vector<uint32_t> write_arr_slots;       ///< Static array slot fanout (populated in Pass 5).
  uint32_t cont_net_target_slot = 0;           ///< Target signal slot for net-driving `assign`.
  uint32_t cont_net_slice_lsb = 0;             ///< Driven bit slice LSB for net-driving `assign`.
  uint32_t cont_net_width = 0;                 ///< Driven slice width (`> 0` iff net-driving).
  SourceLoc loc = SourceLoc::Unknown();        ///< Source location of the canonical process.
};

/// @brief Elaborated simulation process scheduled by `svpp_sim::Kernel`.
struct SimProcess {
  ProcessId id = ProcessId::Invalid();             ///< Dense index in `SimDesign::processes`.
  ScopeId scope = ScopeId::Invalid();              ///< Owning hierarchical scope.
  TemplateId template_id = TemplateId::Invalid();  ///< Shared `ProcessTemplate` (`Invalid`=owned).
  SimProcessKind kind = SimProcessKind::kInitial;  ///< Process category.
  bool is_reactive = false;                        ///< True for `program` processes (§4.4 / §24).
  bool is_var_init = false;                        ///< True for §6.8 static variable init blocks.
  std::vector<Sensitivity> sensitivity;            ///< Static wake-up sensitivity list.
  std::vector<LocalSlotMeta> locals;               ///< Process-local automatic variable slots.
  IrStmtPtr body;                                  ///< Procedural body or direct continuous assign.
  IrExprPtr cont_rhs;                              ///< RHS expression for net-driving `assign`.
  std::optional<NetDriverTarget> cont_net_target;  ///< Target net driver for net-driving `assign`.
  std::optional<GateEvalSpec> gate_spec;           ///< Gate specification for `kGatePrimitive`.
  std::vector<SignalId> read_signals;              ///< Static signal read set (fanin).
  std::vector<ArrayId> read_arrays;                ///< Static array read set.
  std::vector<SignalId> write_signals;             ///< Static signal write set (fanout).
  SourceLoc loc = SourceLoc::Unknown();            ///< Source location of the process construct.
};

/// @brief Runtime expression bindings for one coverpoint inside a `SimCovergroup`.
struct SimCoverpointRuntime {
  std::string name;                      ///< Coverpoint identifier matching `CoverpointIR::name`.
  uint32_t width = 32;                   ///< Sample expression bit width.
  bool is_signed = false;                ///< Sample expression signedness.
  IrExprPtr expr;                        ///< Sampled value expression.
  IrExprPtr iff_expr;                    ///< Optional coverpoint-level `iff (cond)` guard.
  std::vector<IrExprPtr> bin_iff_exprs;  ///< Per-bin `iff (cond)` guards aligned with `bins`.
};

/// @brief Runtime `iff` guard bindings for one cross inside a `SimCovergroup`.
struct SimCrossRuntime {
  std::string name;                      ///< Cross identifier matching `CrossIR::name`.
  IrExprPtr iff_expr;                    ///< Optional cross-level `iff (cond)` guard.
  std::vector<IrExprPtr> bin_iff_exprs;  ///< Per-cross-bin `iff` guards aligned with `bins`.
};

/// @brief Elaborated functional `covergroup` definition paired with runtime sample expressions.
struct SimCovergroup {
  uint32_t id = 0;                              ///< Dense index in `SimDesign::covergroups`.
  std::string name;                             ///< Covergroup type name.
  ScopeId owner_scope = ScopeId::Invalid();     ///< Enclosing module/package scope.
  ClassId owner_class = ClassId::Invalid();     ///< Enclosing class (for embedded covergroups).
  CovergroupIR spec;                            ///< Backend-neutral IEEE §19 specification.
  std::vector<Sensitivity> event_sensitivity;   ///< Automatic sampling event triggers.
  std::vector<LocalSlotMeta> sample_arg_slots;  ///< Formal `sample(...)` argument slots.
  std::vector<SimCoverpointRuntime> runtime_coverpoints;  ///< Coverpoint expression bindings.
  std::vector<SimCrossRuntime> runtime_crosses;           ///< Cross `iff` expression bindings.
};

/// @brief Transparent hash functor enabling zero-allocation `std::string_view` lookups.
struct TransparentStringHash {
  using is_transparent = void;  ///< Enables C++20 heterogeneous unordered lookup.

  /// @brief Hashes any string-like key convertible to `std::string_view` without allocation.
  /// @param sv Key string view.
  /// @return Hash value.
  [[nodiscard]] size_t operator()(std::string_view sv) const noexcept {
    return std::hash<std::string_view>{}(sv);
  }
};

/// @brief Transparent equality functor for heterogeneous `std::string_view` map lookups.
struct TransparentStringEqual {
  using is_transparent = void;  ///< Enables C++20 heterogeneous unordered lookup.

  /// @brief Compares two string-like keys without allocation.
  /// @param lhs Left-hand key view.
  /// @param rhs Right-hand key view.
  /// @return True iff both keys are identical.
  [[nodiscard]] bool operator()(std::string_view lhs, std::string_view rhs) const noexcept {
    return lhs == rhs;
  }
};

/// @brief String-keyed unordered map supporting zero-allocation `std::string_view` lookup.
/// @tparam V Value type stored in the map.
template <typename V>
using StringMap = std::unordered_map<std::string, V, TransparentStringHash, TransparentStringEqual>;

/// @brief Compact open-addressed hash table mapping `elems[id].full_path -> id` without duplicating
/// path strings (~8 B/entry at <=50% load factor; reallocation-safe because probes index `elems`).
class PathIdIndex {
 public:
  /// @brief Empty slot sentinel (`UINT32_MAX`).
  static constexpr uint32_t kEmpty = std::numeric_limits<uint32_t>::max();

  /// @brief Returns the number of indexed entries.
  /// @return Count of indexed IDs.
  [[nodiscard]] size_t Size() const noexcept { return count_; }
  /// @brief Returns true when no entries are indexed.
  /// @return True iff `Size() == 0`.
  [[nodiscard]] bool Empty() const noexcept { return count_ == 0u; }

  /// @brief Returns the heap byte capacity currently allocated for hash table slots.
  /// @return Allocated slot buffer size in bytes (`slots_.capacity() * sizeof(uint32_t)`).
  [[nodiscard]] uint64_t HeapBytes() const noexcept {
    return static_cast<uint64_t>(slots_.capacity()) * sizeof(uint32_t);
  }

  /// @brief Removes all indexed entries and releases slot storage.
  void Clear() noexcept {
    slots_.clear();
    count_ = 0u;
  }

  /// @brief Pre-sizes slot storage to hold @p expected_entries at `<= 50%` load factor.
  /// @tparam ElemVec Backing element vector type exposing `.full_path`.
  /// @param elems Backing vector of elements referenced by ID.
  /// @param expected_entries Anticipated number of inserted entries.
  template <typename ElemVec>
  void Reserve(const ElemVec& elems, size_t expected_entries) {
    if (expected_entries == 0u) {
      return;
    }
    size_t cap = 16u;
    while (cap < expected_entries * 2u) {
      cap <<= 1u;
    }
    if (cap > slots_.size()) {
      Rehash(elems, cap);
    }
  }

  /// @brief Inserts @p id keyed by `elems[id].full_path`.
  /// @tparam ElemVec Backing element vector type exposing `.full_path`.
  /// @param elems Backing vector of elements referenced by ID.
  /// @param id Dense index in @p elems to register.
  /// @param overwrite True to replace an existing entry with the same path; false keeps first.
  template <typename ElemVec>
  void Insert(const ElemVec& elems, uint32_t id, bool overwrite = false) {
    if (id >= elems.size()) {
      return;
    }
    if (slots_.empty()) {
      slots_.assign(16u, kEmpty);
    } else if ((count_ + 1u) * 2u > slots_.size()) {
      Rehash(elems, slots_.size() * 2u);
    }
    const std::string_view key(elems[id].full_path);
    const size_t mask = slots_.size() - 1u;
    size_t idx = HashPath(key) & mask;
    while (true) {
      const uint32_t cur = slots_[idx];
      if (cur == kEmpty) {
        slots_[idx] = id;
        ++count_;
        return;
      }
      if (cur < elems.size() && elems[cur].full_path == key) {
        if (overwrite) {
          slots_[idx] = id;
        }
        return;
      }
      idx = (idx + 1u) & mask;
    }
  }

  /// @brief Looks up the dense ID matching @p key without heap allocation.
  /// @tparam ElemVec Backing element vector type exposing `.full_path`.
  /// @param elems Backing vector of elements referenced by ID.
  /// @param key Full hierarchical path to locate.
  /// @return Matching dense index in @p elems, or `std::nullopt` if absent.
  template <typename ElemVec>
  [[nodiscard]] std::optional<uint32_t> Find(const ElemVec& elems,
                                             std::string_view key) const noexcept {
    if (slots_.empty() || count_ == 0u) {
      return std::nullopt;
    }
    const size_t mask = slots_.size() - 1u;
    size_t idx = HashPath(key) & mask;
    while (true) {
      const uint32_t cur = slots_[idx];
      if (cur == kEmpty) {
        return std::nullopt;
      }
      if (cur < elems.size() && elems[cur].full_path == key) {
        return cur;
      }
      idx = (idx + 1u) & mask;
    }
  }

 private:
  static size_t HashPath(std::string_view key) noexcept {
    uint64_t h = 14695981039346656037ULL;
    for (const char c : key) {
      h ^= static_cast<uint64_t>(static_cast<unsigned char>(c));
      h *= 1099511628211ULL;
    }
    h ^= h >> 33u;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33u;
    h *= 0xc4ceb9fe1a85ec53ULL;
    h ^= h >> 33u;
    return static_cast<size_t>(h);
  }

  template <typename ElemVec>
  void Rehash(const ElemVec& elems, size_t new_cap) {
    std::vector<uint32_t> next(new_cap, kEmpty);
    const size_t mask = new_cap - 1u;
    for (const uint32_t id : slots_) {
      if (id == kEmpty || id >= elems.size()) {
        continue;
      }
      size_t idx = HashPath(elems[id].full_path) & mask;
      while (next[idx] != kEmpty) {
        idx = (idx + 1u) & mask;
      }
      next[idx] = id;
    }
    slots_ = std::move(next);
  }

  std::vector<uint32_t> slots_;
  size_t count_ = 0u;
};

/// @brief Disjoint itemized memory footprint breakdown and diagnostic counts for `SimDesign`.
struct IrMemoryStats {
  uint64_t signals_bytes = 0;    ///< `signals` + `signal_aliases` structs & local names.
  uint64_t arrays_bytes = 0;     ///< `arrays` structs, dimension metadata & local names.
  uint64_t scopes_bytes = 0;     ///< `scopes` structs, children, localparams & maps.
  uint64_t processes_bytes = 0;  ///< `processes` structs, sensitivities, locals & fanin/out.
  uint64_t process_templates_bytes = 0;  ///< Shared canonical process template storage.
  uint64_t expr_nodes_bytes = 0;         ///< All `IrExpr` nodes, strings, vectors & boxed payloads.
  uint64_t stmt_nodes_bytes = 0;         ///< All `IrStmt` nodes, lvalues, strings & boxed payloads.
  uint64_t subprograms_bytes = 0;        ///< `subprograms` structs, arg/local metadata & paths.
  uint64_t struct_fields_bytes = 0;      ///< Deduplicated shared `StructFieldInfo` tables.
  uint64_t paths_bytes = 0;              ///< Full hierarchical path strings & `PathIdIndex` tables.
  uint64_t other_bytes = 0;              ///< Remaining IR (`SimDesign`, nets, classes, SVA, etc.).
  uint64_t total_bytes = 0;              ///< Strict sum of all 11 disjoint byte buckets above.

  uint64_t expr_nodes_count = 0;          ///< Total walked `IrExpr` node instances.
  uint64_t stmt_nodes_count = 0;          ///< Total walked `IrStmt` node instances.
  uint64_t unique_struct_layouts = 0;     ///< Distinct non-empty `StructFieldInfo` tables.
  uint64_t unique_process_templates = 0;  ///< Distinct shared process body templates.
  uint64_t templated_processes = 0;       ///< Processes sharing a canonical process template.
  uint64_t signal_full_path_bytes = 0;    ///< Heap bytes of `SimSignal::full_path` strings.
  uint64_t array_full_path_bytes = 0;     ///< Heap bytes of `SimArray::full_path` strings.
  uint64_t alias_full_path_bytes = 0;     ///< Heap bytes of `SimSignalAlias::full_path` strings.
  uint64_t scope_full_path_bytes = 0;     ///< Heap bytes of `SimScope::full_path` strings.
};

/// @brief Immutable, dense-indexed design representation consumed by `svpp_sim` & `svpp_wavedb`.
struct SimDesign {
  TimescaleInfo timescale{};                   ///< Global finest simulation timescale.
  std::vector<SourceFileInfo> files;           ///< Registered source files (`FileId`).
  std::vector<SimScope> scopes;                ///< Hierarchical scopes (`ScopeId`).
  std::vector<SimSignal> signals;              ///< Packed/HVL signals (`SignalId`).
  /// Sparse `(msb, lsb)` packed dims (outer-to-inner) keyed by `SignalId::raw` (`size >= 2`).
  std::unordered_map<uint32_t, std::vector<std::pair<int32_t, int32_t>>> signal_packed_dims;
  /// Sparse unpacked HVL dimension descriptors (outer-to-inner) keyed by `SignalId::raw`.
  std::unordered_map<uint32_t, std::vector<ClassFieldDim>> signal_unpacked_dims;
  std::vector<SimSignalAlias> signal_aliases;  ///< Collapsed port aliases (`SimSignalAlias`).
  std::vector<SimArray> arrays;                ///< Fixed unpacked arrays (`ArrayId`).
  std::vector<SimNet> nets;                    ///< Multi-driver nets (`NetId`).
  std::vector<SimEnumDef> enums;               ///< Enum definitions.
  std::vector<SimClassDef> classes;            ///< OOP class definitions (`ClassId`).
  std::vector<ConstraintClassIR> constraint_classes;  ///< CRV class metadata.
  std::vector<SimCovergroup> covergroups;             ///< Functional coverage definitions.
  std::vector<SimClockingBlock> clockings;            ///< Clocking block definitions.
  std::vector<SimSubprogram> subprograms;             ///< Functions, tasks, and DPI imports.
  std::vector<SimDpiExport> dpi_exports;              ///< DPI-C exported subprograms.
  std::vector<SimConcurrentAssert> assertions;        ///< Concurrent SVA monitors & expects.
  std::vector<ProcessTemplate> process_templates;     ///< Shared canonical RTL process templates.
  std::vector<SimProcess> processes;                  ///< Simulation processes (`ProcessId`).
  GlsTimingIR gls;                                    ///< GLS UDP, specify, and timing IR.
  GateSwitchIR gate_switch;                           ///< Switch, strength, and alias IR.

  PathIdIndex signal_path_index;           ///< Compact `full_path` -> `SignalId` index.
  PathIdIndex alias_path_index;            ///< Compact `full_path` -> `signal_aliases` index.
  PathIdIndex array_path_index;            ///< Compact `full_path` -> `ArrayId` index.
  PathIdIndex scope_path_index;            ///< Compact `full_path` -> `ScopeId` index.
  StringMap<ClassId> class_by_name;        ///< Class name -> `ClassId`.
  StringMap<uint32_t> covergroup_by_name;  ///< Covergroup name -> index.

  /// @brief Indexes `signals[id.Index()].full_path` for O(1) `FindSignal` lookup.
  /// @param id Valid `SignalId` into `signals`.
  /// @param overwrite True to overwrite an existing entry for the same path.
  void InsertSignalPath(SignalId id, bool overwrite = false) {
    if (id.IsValid()) {
      signal_path_index.Insert(signals, id.raw, overwrite);
    }
  }

  /// @brief Indexes `signal_aliases[alias_idx].full_path` for O(1) `FindSignalAlias` lookup.
  /// @param alias_idx Dense index into `signal_aliases`.
  /// @param overwrite True to overwrite an existing entry for the same path.
  void InsertSignalAliasPath(uint32_t alias_idx, bool overwrite = false) {
    if (alias_idx < signal_aliases.size()) {
      alias_path_index.Insert(signal_aliases, alias_idx, overwrite);
    }
  }

  /// @brief Indexes `arrays[id.Index()].full_path` for O(1) `FindArray` lookup.
  /// @param id Valid `ArrayId` into `arrays`.
  /// @param overwrite True to overwrite an existing entry for the same path.
  void InsertArrayPath(ArrayId id, bool overwrite = false) {
    if (id.IsValid()) {
      array_path_index.Insert(arrays, id.raw, overwrite);
    }
  }

  /// @brief Indexes `scopes[id.Index()].full_path` for O(1) `FindScope` lookup.
  /// @param id Valid `ScopeId` into `scopes`.
  /// @param overwrite True to overwrite an existing entry for the same path.
  void InsertScopePath(ScopeId id, bool overwrite = false) {
    if (id.IsValid()) {
      scope_path_index.Insert(scopes, id.raw, overwrite);
    }
  }

  /// @brief Rebuilds all compact path lookup indices from `signals`, `signal_aliases`, `arrays`,
  ///        and `scopes`.
  void RebuildPathIndices() {
    signal_path_index.Clear();
    signal_path_index.Reserve(signals, signals.size());
    for (uint32_t i = 0u; i < static_cast<uint32_t>(signals.size()); ++i) {
      signal_path_index.Insert(signals, i, /*overwrite=*/true);
    }
    alias_path_index.Clear();
    alias_path_index.Reserve(signal_aliases, signal_aliases.size());
    for (uint32_t i = 0u; i < static_cast<uint32_t>(signal_aliases.size()); ++i) {
      alias_path_index.Insert(signal_aliases, i, /*overwrite=*/true);
    }
    array_path_index.Clear();
    array_path_index.Reserve(arrays, arrays.size());
    for (uint32_t i = 0u; i < static_cast<uint32_t>(arrays.size()); ++i) {
      array_path_index.Insert(arrays, i, /*overwrite=*/true);
    }
    scope_path_index.Clear();
    scope_path_index.Reserve(scopes, scopes.size());
    for (uint32_t i = 0u; i < static_cast<uint32_t>(scopes.size()); ++i) {
      scope_path_index.Insert(scopes, i, /*overwrite=*/true);
    }
  }

  /// @brief Looks up a collapsed port alias index by its dot-delimited hierarchical path without
  ///        heap allocation.
  /// @param path Full hierarchical alias path (e.g. `"top.u_dut.in_port"`).
  /// @return Matching index into `signal_aliases`, or `std::nullopt` if not found.
  [[nodiscard]] std::optional<uint32_t> FindSignalAlias(std::string_view path) const noexcept {
    return alias_path_index.Find(signal_aliases, path);
  }

  /// @brief Looks up a signal by its dot-delimited hierarchical path without heap allocation,
  ///        resolving collapsed port aliases to their canonical backing `SignalId`.
  /// @param path Full hierarchical signal path (e.g. `"top.u_dut.clk"`).
  /// @return Matching `SignalId`, or `std::nullopt` if not found.
  [[nodiscard]] std::optional<SignalId> FindSignal(std::string_view path) const noexcept {
    if (const auto idx = signal_path_index.Find(signals, path); idx.has_value()) {
      return SignalId(*idx);
    }
    if (const auto aidx = alias_path_index.Find(signal_aliases, path);
        aidx.has_value() && *aidx < signal_aliases.size()) {
      return signal_aliases[*aidx].target;
    }
    return std::nullopt;
  }

  /// @brief Looks up an unpacked array by its dot-delimited hierarchical path without allocation.
  /// @param path Full hierarchical array path.
  /// @return Matching `ArrayId`, or `std::nullopt` if not found.
  [[nodiscard]] std::optional<ArrayId> FindArray(std::string_view path) const noexcept {
    if (const auto idx = array_path_index.Find(arrays, path); idx.has_value()) {
      return ArrayId(*idx);
    }
    return std::nullopt;
  }

  /// @brief Looks up a hierarchical scope by its dot-delimited full path without allocation.
  /// @param path Full hierarchical scope path.
  /// @return Matching `ScopeId`, or `std::nullopt` if not found.
  [[nodiscard]] std::optional<ScopeId> FindScope(std::string_view path) const noexcept {
    if (const auto idx = scope_path_index.Find(scopes, path); idx.has_value()) {
      return ScopeId(*idx);
    }
    return std::nullopt;
  }

  /// @brief Returns true if @p sc is a valid IEEE 1735-2014 protected scope.
  /// @param sc Hierarchical scope identifier.
  /// @return True iff @p sc is in bounds and marked `ip_protected`.
  [[nodiscard]] bool IsScopeProtected(ScopeId sc) const noexcept {
    return sc.IsValid() && sc.Index() < scopes.size() && scopes[sc.Index()].ip_protected;
  }

  /// @brief Checks whether signal @p sid may be dumped to waveforms under IEEE 1735-2014 rights.
  ///
  /// Fails closed (`false`) when `s.ip_protected` is set and the owning scope is invalid or out
  /// of range.
  ///
  /// @param sid Packed/HVL signal identifier.
  /// @return True iff waveform visibility is permitted.
  [[nodiscard]] bool IsSignalWaveformAllowed(SignalId sid) const noexcept {
    if (!sid.IsValid() || sid.Index() >= signals.size()) {
      return false;
    }
    const SimSignal& s = signals[sid.Index()];
    if (!s.ip_protected) {
      return true;
    }
    if (!s.scope.IsValid() || s.scope.Index() >= scopes.size()) {
      return false;
    }
    const SimScope& sc = scopes[s.scope.Index()];
    return !sc.ip_protected || sc.ip_rights.allow_waveform || sc.ip_rights.IsViewportSignal(s.name);
  }

  /// @brief Checks whether signal @p sid may be introspected via VPI under IEEE 1735-2014 rights.
  ///
  /// Fails closed (`false`) when `s.ip_protected` is set and the owning scope is invalid or out
  /// of range.
  ///
  /// @param sid Packed/HVL signal identifier.
  /// @return True iff VPI visibility is permitted.
  [[nodiscard]] bool IsSignalVpiAllowed(SignalId sid) const noexcept {
    if (!sid.IsValid() || sid.Index() >= signals.size()) {
      return false;
    }
    const SimSignal& s = signals[sid.Index()];
    if (!s.ip_protected) {
      return true;
    }
    if (!s.scope.IsValid() || s.scope.Index() >= scopes.size()) {
      return false;
    }
    const SimScope& sc = scopes[s.scope.Index()];
    return !sc.ip_protected || sc.ip_rights.allow_vpi || sc.ip_rights.IsViewportSignal(s.name);
  }

  /// @brief Checks whether signal @p sid may be debugged/forced under IEEE 1735-2014 rights.
  ///
  /// Fails closed (`false`) when `s.ip_protected` is set and the owning scope is invalid or out
  /// of range.
  ///
  /// @param sid Packed/HVL signal identifier.
  /// @return True iff interactive debug/force visibility is permitted.
  [[nodiscard]] bool IsSignalDebugAllowed(SignalId sid) const noexcept {
    if (!sid.IsValid() || sid.Index() >= signals.size()) {
      return false;
    }
    const SimSignal& s = signals[sid.Index()];
    if (!s.ip_protected) {
      return true;
    }
    if (!s.scope.IsValid() || s.scope.Index() >= scopes.size()) {
      return false;
    }
    const SimScope& sc = scopes[s.scope.Index()];
    return !sc.ip_protected || sc.ip_rights.allow_debug || sc.ip_rights.IsViewportSignal(s.name);
  }

  /// @brief Checks whether unpacked array @p aid may be dumped to waveforms under IEEE 1735 rights.
  ///
  /// Fails closed (`false`) when `a.ip_protected` is set and the owning scope is invalid or out
  /// of range.
  ///
  /// @param aid Unpacked array identifier.
  /// @return True iff waveform visibility is permitted.
  [[nodiscard]] bool IsArrayWaveformAllowed(ArrayId aid) const noexcept {
    if (!aid.IsValid() || aid.Index() >= arrays.size()) {
      return false;
    }
    const SimArray& a = arrays[aid.Index()];
    if (!a.ip_protected) {
      return true;
    }
    if (!a.scope.IsValid() || a.scope.Index() >= scopes.size()) {
      return false;
    }
    const SimScope& sc = scopes[a.scope.Index()];
    return !sc.ip_protected || sc.ip_rights.allow_waveform || sc.ip_rights.IsViewportSignal(a.name);
  }

  /// @brief Checks whether unpacked array @p aid may be introspected via VPI under IEEE 1735.
  ///
  /// Fails closed (`false`) when `a.ip_protected` is set and the owning scope is invalid or out
  /// of range.
  ///
  /// @param aid Unpacked array identifier.
  /// @return True iff VPI visibility is permitted.
  [[nodiscard]] bool IsArrayVpiAllowed(ArrayId aid) const noexcept {
    if (!aid.IsValid() || aid.Index() >= arrays.size()) {
      return false;
    }
    const SimArray& a = arrays[aid.Index()];
    if (!a.ip_protected) {
      return true;
    }
    if (!a.scope.IsValid() || a.scope.Index() >= scopes.size()) {
      return false;
    }
    const SimScope& sc = scopes[a.scope.Index()];
    return !sc.ip_protected || sc.ip_rights.allow_vpi || sc.ip_rights.IsViewportSignal(a.name);
  }

  /// @brief Checks whether scope @p sc permits VPI traversal under IEEE 1735-2014 rights.
  /// @param sc Hierarchical scope identifier.
  /// @return True iff VPI traversal into @p sc is permitted.
  [[nodiscard]] bool IsScopeVpiAllowed(ScopeId sc) const noexcept {
    if (!sc.IsValid() || sc.Index() >= scopes.size()) {
      return true;
    }
    return !scopes[sc.Index()].ip_protected || scopes[sc.Index()].ip_rights.allow_vpi;
  }

  /// @brief Checks whether scope @p sc permits interactive debugging under IEEE 1735-2014 rights.
  /// @param sc Hierarchical scope identifier.
  /// @return True iff debug inspection of @p sc is permitted.
  [[nodiscard]] bool IsScopeDebugAllowed(ScopeId sc) const noexcept {
    if (!sc.IsValid() || sc.Index() >= scopes.size()) {
      return true;
    }
    return !scopes[sc.Index()].ip_protected || scopes[sc.Index()].ip_rights.allow_debug;
  }

  /// @brief Returns the effective IR body statement for @p proc (owned or shared template).
  /// @param proc Simulation process descriptor.
  /// @return Non-owning pointer to the process body statement, or `nullptr` if absent.
  [[nodiscard]] const IrStmt* ProcessBody(const SimProcess& proc) const noexcept {
    if (proc.template_id.IsValid() && proc.template_id.Index() < process_templates.size()) {
      return process_templates[proc.template_id.Index()].body.get();
    }
    return proc.body.get();
  }

  /// @brief Returns the effective continuous-assign RHS expression for @p proc (owned or template).
  /// @param proc Simulation process descriptor.
  /// @return Non-owning pointer to the RHS expression, or `nullptr` if absent.
  [[nodiscard]] const IrExpr* ProcessContRhs(const SimProcess& proc) const noexcept {
    if (proc.template_id.IsValid() && proc.template_id.Index() < process_templates.size()) {
      return process_templates[proc.template_id.Index()].cont_rhs.get();
    }
    return proc.cont_rhs.get();
  }

  /// @brief Returns the effective process-local variable slot metadata table for @p proc.
  /// @param proc Simulation process descriptor.
  /// @return Reference to owned or shared template local slot metadata.
  [[nodiscard]] const std::vector<LocalSlotMeta>& ProcessLocals(
      const SimProcess& proc) const noexcept {
    if (proc.template_id.IsValid() && proc.template_id.Index() < process_templates.size()) {
      return process_templates[proc.template_id.Index()].locals;
    }
    return proc.locals;
  }

  /// @brief Returns the per-scope template signal slot table active for @p proc.
  /// @param proc Simulation process descriptor.
  /// @return Non-empty span for templated processes; empty span for unshared processes.
  [[nodiscard]] std::span<const SignalId> ProcessSigTable(const SimProcess& proc) const noexcept {
    if (!proc.template_id.IsValid() || !proc.scope.IsValid() ||
        proc.scope.Index() >= scopes.size()) {
      return {};
    }
    return scopes[proc.scope.Index()].template_sig_table;
  }

  /// @brief Returns the per-scope template array slot table active for @p proc.
  /// @param proc Simulation process descriptor.
  /// @return Non-empty span for templated processes; empty span for unshared processes.
  [[nodiscard]] std::span<const ArrayId> ProcessArrTable(const SimProcess& proc) const noexcept {
    if (!proc.template_id.IsValid() || !proc.scope.IsValid() ||
        proc.scope.Index() >= scopes.size()) {
      return {};
    }
    return scopes[proc.scope.Index()].template_arr_table;
  }

  /// @brief Resolves a concrete or template-slot signal ID in the context of @p proc.
  /// @param proc Simulation process descriptor.
  /// @param sig Concrete `SignalId` or tagged template signal slot.
  /// @return Concrete `SignalId` in `signals`, or `SignalId::Invalid()` if out of bounds.
  [[nodiscard]] SignalId ResolveProcessSignal(const SimProcess& proc, SignalId sig) const noexcept {
    return IsTemplateSignalSlot(sig) ? ResolveTemplateSignal(sig, ProcessSigTable(proc)) : sig;
  }

  /// @brief Resolves a concrete or template-slot array ID in the context of @p proc.
  /// @param proc Simulation process descriptor.
  /// @param arr Concrete `ArrayId` or tagged template array slot.
  /// @return Concrete `ArrayId` in `arrays`, or `ArrayId::Invalid()` if out of bounds.
  [[nodiscard]] ArrayId ResolveProcessArray(const SimProcess& proc, ArrayId arr) const noexcept {
    return IsTemplateArraySlot(arr) ? ResolveTemplateArray(arr, ProcessArrTable(proc)) : arr;
  }

  /// @brief Computes an itemized memory footprint breakdown across all IR arenas and metadata.
  /// @return Disjoint byte buckets summing strictly to `total_bytes`, plus diagnostic counts.
  [[nodiscard]] IrMemoryStats ComputeIrMemoryStats() const;
};

}  // namespace svpp::ir
