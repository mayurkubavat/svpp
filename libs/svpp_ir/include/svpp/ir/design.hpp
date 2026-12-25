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
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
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
  std::unordered_map<std::string, uint64_t> input_skews;     ///< Per-signal input skew overrides.
  std::unordered_map<std::string, bool> input_is_zero_skew;  ///< Per-signal `#0` input skew flag.
  std::unordered_map<std::string, uint64_t> output_skews;    ///< Per-signal output skew overrides.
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

/// @brief Elaborated simulation process scheduled by `svpp_sim::Kernel`.
struct SimProcess {
  ProcessId id = ProcessId::Invalid();             ///< Dense index in `SimDesign::processes`.
  ScopeId scope = ScopeId::Invalid();              ///< Owning hierarchical scope.
  SimProcessKind kind = SimProcessKind::kInitial;  ///< Process category.
  bool is_reactive = false;                        ///< True for `program` processes (§4.4 / §24).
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

/// @brief Immutable, dense-indexed design representation consumed by `svpp_sim` & `svpp_wavedb`.
struct SimDesign {
  TimescaleInfo timescale{};                          ///< Global finest simulation timescale.
  std::vector<SourceFileInfo> files;                  ///< Registered source files (`FileId`).
  std::vector<SimScope> scopes;                       ///< Hierarchical scopes (`ScopeId`).
  std::vector<SimSignal> signals;                     ///< Packed/HVL signals (`SignalId`).
  std::vector<SimArray> arrays;                       ///< Fixed unpacked arrays (`ArrayId`).
  std::vector<SimNet> nets;                           ///< Multi-driver nets (`NetId`).
  std::vector<SimEnumDef> enums;                      ///< Enum definitions.
  std::vector<SimClassDef> classes;                   ///< OOP class definitions (`ClassId`).
  std::vector<ConstraintClassIR> constraint_classes;  ///< CRV class metadata.
  std::vector<SimCovergroup> covergroups;             ///< Functional coverage definitions.
  std::vector<SimClockingBlock> clockings;            ///< Clocking block definitions.
  std::vector<SimSubprogram> subprograms;             ///< Functions, tasks, and DPI imports.
  std::vector<SimDpiExport> dpi_exports;              ///< DPI-C exported subprograms.
  std::vector<SimConcurrentAssert> assertions;        ///< Concurrent SVA monitors & expects.
  std::vector<SimProcess> processes;                  ///< Simulation processes (`ProcessId`).
  GlsTimingIR gls;                                    ///< GLS UDP, specify, and timing IR.
  GateSwitchIR gate_switch;                           ///< Switch, strength, and alias IR.

  StringMap<SignalId> signal_by_path;      ///< Full path -> `SignalId`.
  StringMap<ArrayId> array_by_path;        ///< Full path -> `ArrayId`.
  StringMap<ScopeId> scope_by_path;        ///< Full path -> `ScopeId`.
  StringMap<ClassId> class_by_name;        ///< Class name -> `ClassId`.
  StringMap<uint32_t> covergroup_by_name;  ///< Covergroup name -> index.

  /// @brief Looks up a signal by its dot-delimited hierarchical path without heap allocation.
  /// @param path Full hierarchical signal path (e.g. `"top.u_dut.clk"`).
  /// @return Matching `SignalId`, or `std::nullopt` if not found.
  [[nodiscard]] std::optional<SignalId> FindSignal(std::string_view path) const {
    const auto it = signal_by_path.find(path);
    return it != signal_by_path.end() ? std::optional<SignalId>(it->second) : std::nullopt;
  }

  /// @brief Looks up an unpacked array by its dot-delimited hierarchical path without allocation.
  /// @param path Full hierarchical array path.
  /// @return Matching `ArrayId`, or `std::nullopt` if not found.
  [[nodiscard]] std::optional<ArrayId> FindArray(std::string_view path) const {
    const auto it = array_by_path.find(path);
    return it != array_by_path.end() ? std::optional<ArrayId>(it->second) : std::nullopt;
  }

  /// @brief Looks up a hierarchical scope by its dot-delimited full path without allocation.
  /// @param path Full hierarchical scope path.
  /// @return Matching `ScopeId`, or `std::nullopt` if not found.
  [[nodiscard]] std::optional<ScopeId> FindScope(std::string_view path) const {
    const auto it = scope_by_path.find(path);
    return it != scope_by_path.end() ? std::optional<ScopeId>(it->second) : std::nullopt;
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
};

}  // namespace svpp::ir
