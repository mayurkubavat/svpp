// =============================================================================
// svpp/sim/kernel.hpp — IEEE 1800-2023 §4.4 Stratified Event-Driven Kernel
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// `Kernel` executes an immutable `svpp::ir::SimDesign` over a planar 4-state
// `StateBuffer` following the exact IEEE 1800-2023 §4.4 scheduling regions:
//
//   Time Wheel (min-ordered map<SimTime, TimeSlot>)
//     └─ At current time `now_`:
//          ┌──────────────────────────────────────────────────────┐
//          │  1. ACTIVE REGION                                    │
//          │     - Procedural processes, blocking `=`, `$display` │
//          │     - Continuous assigns & tri-state gates           │
//          │       (evaluated in parallel via Taskflow + 128B     │
//          │        PartitionWriteLog when BackendKind::Parallel) │
//          │     - Multi-driver `SimNet` `ResolveTri` updates     │
//          ├──────────────────────────────────────────────────────┤
//          │  2. INACTIVE REGION (`#0` delayed resumptions)       │
//          ├──────────────────────────────────────────────────────┤
//          │  3. NBA REGION (non-blocking `<=` commits)           │
//          │     └─ Any signal change wakes sensitive processes   │
//          │        back into Active (delta-cycle loop!)          │
//          ├──────────────────────────────────────────────────────┤
//          │  4. POSTPONED REGION (`$strobe`, VCD, PhaseHook)     │
//          └──────────────────────────────────────────────────────┘
//
// Determinism invariant:
//   `BackendKind::kCpuScalar` and `BackendKind::kCpuParallel` ALWAYS produce
//   bit-identical stdout, final `StateBuffer`, and `end_time`.
// =============================================================================

#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/ids.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/base/state_buffer.hpp"
#include "svpp/ir/design.hpp"
#include "svpp/ir/partition.hpp"
#include "svpp/sim/checkpoint.hpp"
#include "svpp/sim/code_coverage.hpp"
#include "svpp/sim/cov_port.hpp"
#include "svpp/sim/crv_port.hpp"
#include "svpp/sim/debug_control.hpp"
#include "svpp/sim/gls_timing.hpp"
#include "svpp/sim/hvl_heap.hpp"
#include "svpp/sim/lp_port.hpp"
#include "svpp/sim/profiler_debug.hpp"

namespace svpp::sim {

/// Complete copyable simulation state snapshot (supports `what_if` speculative rollback
/// across packed RTL `StateBuffer`, dynamic HVL/OOP `HvlHeap`, solver PRNG/`randc`,
/// and functional coverage hit counts).
struct KernelSnapshot {
  uint64_t time = 0;
  StateBuffer state;
  HvlHeap hvl_heap;
  std::vector<std::string> string_signals;
  std::vector<std::vector<Logic4>> net_drivers;
  std::shared_ptr<const SolverSnapshotData> solver_snapshot;
  std::shared_ptr<const CoverageSnapshotData> coverage_snapshot;
};

enum class BackendKind : uint8_t {
  kCpuScalar,
  kCpuParallel,
};

/// X-propagation mode (IEEE 1800-2023 standard vs value-preserving `tmerge` vs pessimistic
/// `xmerge`).
enum class XPropMode : uint8_t {
  kOff = 0,
  kTMerge,
  kXMerge,
};

[[nodiscard]] constexpr std::string_view XPropModeName(XPropMode mode) noexcept {
  switch (mode) {
    case XPropMode::kOff:
      return "off";
    case XPropMode::kTMerge:
      return "tmerge";
    case XPropMode::kXMerge:
      return "xmerge";
  }
  return "off";
}

[[nodiscard]] inline std::optional<XPropMode> ParseXPropMode(std::string_view s) noexcept {
  if (s == "off" || s == "OFF" || s == "ieee" || s == "none") {
    return XPropMode::kOff;
  }
  if (s == "tmerge" || s == "TMERGE") {
    return XPropMode::kTMerge;
  }
  if (s == "xmerge" || s == "XMERGE") {
    return XPropMode::kXMerge;
  }
  return std::nullopt;
}

struct XPropOptions {
  XPropMode mode = XPropMode::kOff;
  bool clock_edges = true;      ///< Merge ambiguous clock/reset edge transitions (`0->x`, `x->1`).
  bool warn_two_state = false;  ///< Warn & count 4-state X/Z -> 2-state truncation.
  std::vector<std::string> scopes;   ///< Include instance path globs (empty = all non-excluded).
  std::vector<std::string> modules;  ///< Include module name globs (empty = all non-excluded).
  std::vector<std::string> exclude;  ///< Exclude instance path or module name globs.
};

struct RunOptions {
  BackendKind backend = BackendKind::kCpuScalar;
  uint32_t threads = 4;
  std::optional<uint64_t> max_time;
  bool strict_time_limit = false;
  uint64_t max_deltas_per_time = 100'000;
  uint64_t max_loop_iters = 10'000'000;            ///< 0 = unlimited; procedural loop watchdog.
  uint32_t max_recursion_depth = 256;              ///< 0 = unlimited; function/task call-stack cap.
  uint64_t max_mem_mb = 0;                         ///< 0 = unlimited; HvlHeap cap in MiB.
  std::optional<uint64_t> max_mem_bytes_override;  ///< Optional exact byte cap (tests/embedders).
  const std::atomic<bool>* stop_flag = nullptr;    ///< Optional async-signal-safe external stop.
  std::optional<std::filesystem::path> vcd_path;
  std::filesystem::path work_dir = std::filesystem::current_path();
  std::vector<std::string> plusargs;  ///< CLI `+ARG` values (without leading `+`).
  uint64_t prng_seed = 1;             ///< Deterministic kernel PRNG seed.
  /// Allow simulated $fopen and $readmemh/b. Does not restrict compiler includes or host I/O.
  bool allow_sv_file_io = true;
  bool enable_hvl_gc = true;  ///< Automatic mark-and-sweep GC for HVL heap objects/containers.
  uint32_t hvl_gc_threshold = 512;  ///< Trigger automatic GC after N allocations (0 = manual only).
  XPropOptions xprop;
  GlsTimingOptions gls;
  ProfileOptions profile;  ///< Also auto-enabled via `+svpp_profile` / `+svpp_profile_json=<path>`.
};

using KernelConfig = RunOptions;
using SimOptions = RunOptions;

/// Runtime `if`/`else`/`case` branch decision recorded for causal cone & X-origin provenance.
struct BranchDecision {
  uint64_t time = 0;
  uint32_t delta = 0;
  ProcessId process = ProcessId::Invalid();
  SourceLoc loc = SourceLoc::Unknown();
  std::string kind;           ///< `"if"`, `"case"`, `"casex"`, `"casez"`
  std::string condition;      ///< Source expression text (e.g. `"!rst_n"`)
  std::string evaluated;      ///< Runtime evaluated value (e.g. `"1'b0"`)
  bool taken = false;         ///< True if `then` arm or matched `case` arm was taken
  bool xprop_merged = false;  ///< True if X-prop merged multiple paths at this branch
  int32_t arm_index =
      -1;  ///< `0`=then/`1`=else for `if`; matched arm index (`-1`=default) for `case`
};

/// Outcome of an IEEE 1800-2023 immediate or concurrent SVA assertion evaluation.
enum class AssertionOutcome : uint8_t {
  kPass,
  kFail,
  kVacuous,
  kCover,
  kDisabled,
};

/// Structured assertion event emitted into `WaveDb`, `RunResult`, `svpp_mcp`, and Studio.
struct AssertionEvent {
  uint64_t time = 0;
  uint32_t cycle = 0;
  std::string label;
  std::string kind;  ///< `"assert"` | `"assume"` | `"cover"`
  AssertionOutcome outcome = AssertionOutcome::kPass;
  bool is_concurrent = false;
  SourceLoc loc = SourceLoc::Unknown();
  std::string message;
};

/// Optional observation/co-simulation hook (used by `svpp_wavedb`, `svpp_sc`, `svpp_vpi`).
class PhaseHook {
 public:
  virtual ~PhaseHook() = default;
  virtual void OnValueChange(uint64_t time, uint32_t delta, SignalId sig, const Logic4& value,
                             ProcessId driver) {
    (void)time;
    (void)delta;
    (void)sig;
    (void)value;
    (void)driver;
  }
  virtual void OnArrayValueChange(uint64_t time, uint32_t delta, ArrayId arr, uint32_t linear_idx,
                                  const Logic4& value, ProcessId driver) {
    (void)time;
    (void)delta;
    (void)arr;
    (void)linear_idx;
    (void)value;
    (void)driver;
  }
  virtual void OnBranchDecision(const BranchDecision& decision) { (void)decision; }
  virtual void OnAssertionEvent(const AssertionEvent& event) { (void)event; }
  virtual void OnIllegalBinHit(const IllegalBinHit& hit) { (void)hit; }
  virtual void OnPowerDomainEvent(const PowerDomainEvent& event) { (void)event; }
  virtual void OnPstTransitionEvent(const PstTransitionEvent& event) { (void)event; }
  virtual void OnDumpControl(const DumpControlEvent& event) { (void)event; }
  virtual void OnTransactionEvent(const TransactionEvent& event) { (void)event; }
  virtual void OnPostponed(uint64_t time, const StateBuffer& state) {
    (void)time;
    (void)state;
  }
};

/// Per-assertion summary statistics (IEEE 1800-2023 §16.14.8 & §20.11).
struct AssertionStats {
  std::string label;
  std::string kind;  ///< `"assert"` | `"assume"` | `"cover"` | `"expect"`
  bool is_concurrent = false;
  uint64_t attempts = 0;
  uint64_t nonvacuous_pass_count = 0;
  uint64_t vacuous_pass_count = 0;
  uint64_t fail_count = 0;
  uint64_t cover_count = 0;
  uint64_t disabled_count = 0;
  uint64_t killed_count = 0;
  uint64_t pass_action_count = 0;
  uint64_t fail_action_count = 0;
};

struct RunResult {
  uint64_t end_time = 0;
  uint64_t delta_count = 0;
  uint64_t wall_us = 0;
  bool finished_by_system_task = false;
  bool hit_time_limit = false;
  bool stopped_externally = false;
  std::string stdout_text;
  uint64_t assertions_passed = 0;
  uint64_t assertions_failed = 0;
  uint64_t assertions_vacuous = 0;
  uint64_t assertions_covered = 0;
  uint64_t assertions_disabled = 0;
  uint64_t assertions_killed = 0;
  uint64_t error_count = 0;
  uint64_t fatal_count = 0;
  uint64_t xprop_merges = 0;
  uint64_t xprop_2state_losses = 0;
  std::vector<AssertionEvent> assertion_events;
  std::vector<AssertionStats> assertion_stats;
  std::vector<IllegalBinHit> illegal_bin_hits;
  std::vector<PowerDomainEvent> power_events;
  std::vector<PstTransitionEvent> pst_transitions;
  StopEvent stop_event;
};

/// Unpacked open-array descriptor marshaled across the `svpp_sim` <-> `svpp_dpi` boundary
/// for IEEE 1800-2023 §35.5.6.1 `svOpenArrayHandle` arguments.
struct DpiOpenArrayData {
  std::vector<Logic4> elements;
  std::vector<ir::ArrayDimInfo> dims;  ///< Unpacked dimension bounds (left, right, count).
  uint32_t elem_width = 32;
  bool elem_signed = true;
  bool elem_four_state = false;
  ir::DpiTypeKind elem_dpi_type = ir::DpiTypeKind::kInt32;
};

/// Value passed across the `svpp_sim` <-> `svpp_dpi` runtime boundary (keeps `svpp_sim` free of
/// `dlopen`/`svdpi.h` while preserving full 4-state, string & open-array fidelity).
struct DpiArgVal {
  Logic4 bits = Logic4::Zero(32, true);
  std::string str;
  double real_val = 0.0;
  bool is_string = false;
  bool is_real = false;
  bool is_open_array = false;
  DpiOpenArrayData open_array;
};

/// Optional VPI-backed IEEE 1800.2-2020 §21 UVM HDL backdoor hook (implemented by `svpp_vpi`).
class UvmHdlHook {
 public:
  virtual ~UvmHdlHook() = default;
  [[nodiscard]] virtual bool CheckPath(std::string_view path) = 0;
  [[nodiscard]] virtual std::optional<Logic4> Read(std::string_view path, uint32_t out_width) = 0;
  [[nodiscard]] virtual bool Deposit(std::string_view path, const Logic4& value) = 0;
  [[nodiscard]] virtual bool Force(std::string_view path, const Logic4& value) = 0;
  [[nodiscard]] virtual bool Release(std::string_view path) = 0;
  [[nodiscard]] virtual std::optional<Logic4> ReleaseAndRead(std::string_view path,
                                                             uint32_t out_width) = 0;
};

/// Result of starting or resuming a cooperative suspending `import "DPI-C" context task` fiber.
struct DpiFiberYield {
  enum class Kind : uint8_t {
    kCompleted,       ///< C task returned normally; `ImportArgs()` holds updated outputs.
    kYieldForExport,  ///< C task invoked an `export "DPI-C" task`; kernel must run `export_sub_id`.
    kError,           ///< Runtime error inside DPI call.
  };
  Kind kind = Kind::kCompleted;
  uint32_t export_sub_id = 0;
  std::vector<DpiArgVal> export_args;
  DpiArgVal import_ret;
  std::optional<Error> error;
};

/// Opaque cooperative fiber session for an active suspending `import "DPI-C" context task`.
class DpiTaskFiberSession {
 public:
  virtual ~DpiTaskFiberSession() = default;
  [[nodiscard]] virtual DpiFiberYield ResumeFromExport(
      const std::vector<DpiArgVal>& updated_export_args, const DpiArgVal& export_ret,
      bool failed = false) = 0;
  [[nodiscard]] virtual std::vector<DpiArgVal>& ImportArgs() noexcept = 0;
  virtual void Abort() noexcept = 0;
};

/// Abstract DPI-C invocation bridge implemented by `svpp::dpi::DpiRuntime` in `libs/svpp_dpi`.
class DpiDispatcher {
 public:
  virtual ~DpiDispatcher() = default;
  [[nodiscard]] virtual Result<DpiArgVal> CallImport(const ir::SimSubprogram& sub,
                                                     std::string_view scope_path,
                                                     std::vector<DpiArgVal>& args) = 0;
  [[nodiscard]] virtual std::unique_ptr<DpiTaskFiberSession> StartImportTaskFiber(
      const ir::SimSubprogram& sub, std::string_view scope_path, std::vector<DpiArgVal>& args,
      DpiFiberYield& first_yield) {
    (void)sub;
    (void)scope_path;
    (void)args;
    (void)first_yield;
    return nullptr;
  }
  [[nodiscard]] virtual Result<std::vector<uint8_t>> SerializeMetadata() const noexcept {
    return std::vector<uint8_t>{};
  }
  [[nodiscard]] virtual Status RestoreMetadata(std::span<const uint8_t> data) noexcept {
    (void)data;
    return OkStatus();
  }
};

/// IEEE 1800-2023 §4.4 simulation kernel owning live `StateBuffer` and event queues.
class Kernel {
 public:
  using ExternalCallback = std::function<void()>;

  Kernel(const ir::SimDesign& design, RunOptions options = {});
  ~Kernel();

  Kernel(const Kernel&) = delete;
  Kernel& operator=(const Kernel&) = delete;

  void SetPhaseHook(PhaseHook* hook) noexcept { hook_ = hook; }
  [[nodiscard]] PhaseHook* GetPhaseHook() const noexcept { return hook_; }
  void SetDpiDispatcher(DpiDispatcher* dpi) noexcept { dpi_ = dpi; }
  void SetConstraintSolver(ConstraintSolver* solver) noexcept;
  void SetCoverageCollector(CoverageCollector* coverage) noexcept { coverage_ = coverage; }
  void SetCodeCoverageCollector(CodeCoverageCollector* code_cov) noexcept { code_cov_ = code_cov; }
  void SetPowerIntentEngine(PowerIntentEngine* lp) noexcept { lp_ = lp; }
  void SetVpiCheckpointHook(VpiCheckpointHook* hook) noexcept { vpi_ckpt_hook_ = hook; }
  [[nodiscard]] VpiCheckpointHook* GetVpiCheckpointHook() const noexcept { return vpi_ckpt_hook_; }
  void SetUvmHdlHook(UvmHdlHook* hook) noexcept { uvm_hdl_hook_ = hook; }
  [[nodiscard]] UvmHdlHook* GetUvmHdlHook() const noexcept { return uvm_hdl_hook_; }
  [[nodiscard]] ConstraintSolver* GetConstraintSolver() const noexcept { return solver_; }
  [[nodiscard]] CoverageCollector* GetCoverageCollector() const noexcept { return coverage_; }
  [[nodiscard]] CodeCoverageCollector* GetCodeCoverageCollector() const noexcept {
    return code_cov_;
  }
  [[nodiscard]] PowerIntentEngine* GetPowerIntentEngine() const noexcept { return lp_; }

  /// Runs the simulation until `$finish`, event exhaustion, or `max_time`.
  [[nodiscard]] Result<RunResult> Run();

  /// Invokes an SV subprogram directly from C/C++ (used by `export "DPI-C"` callbacks).
  [[nodiscard]] Result<Logic4> InvokeSubprogram(uint32_t subprogram_id, std::vector<Logic4> args);

  /// Invokes an SV function or task directly from C/C++ with full `output`/`inout` argument
  /// writeback and 4-state preservation (used by IEEE 1800 §35.8 `export "DPI-C"` trampolines).
  [[nodiscard]] Result<Logic4> InvokeSubprogramFull(uint32_t subprogram_id,
                                                    std::vector<Logic4>& args);

  /// Invokes an SV subprogram with full `DpiArgVal` marshaling (strings, IEEE-754 real/shortreal,
  /// 4-state vectors, and `output`/`inout` writebacks).
  [[nodiscard]] Result<DpiArgVal> InvokeSubprogramDpi(uint32_t subprogram_id,
                                                      std::vector<DpiArgVal>& args);

  // Cooperative VPI / co-simulation scheduling & value-injection hooks (IEEE 1800 §36-§38).
  void ScheduleAfterDelay(uint64_t delay, ExternalCallback cb);
  void ScheduleAtStartOfSimTime(std::optional<uint64_t> abs_time, ExternalCallback cb);
  void ScheduleNbaSynch(uint64_t delay, ExternalCallback cb);
  void ScheduleReadWriteSynch(ExternalCallback cb);
  void ScheduleReadWriteSynchAfterDelay(uint64_t delay, ExternalCallback cb);
  void ScheduleReadOnlySynch(ExternalCallback cb);
  void ScheduleReadOnlySynchAfterDelay(uint64_t delay, ExternalCallback cb);
  void ScheduleAtEndOfSimTime(std::optional<uint64_t> abs_time, ExternalCallback cb);
  void ScheduleNextSimTime(ExternalCallback cb);
  void RequestFinish();

  /// Thread-safe / async-signal-safe cooperative cancellation request.
  void RequestStop() noexcept { external_stop_.store(true, std::memory_order_release); }

  /// Returns true if `RequestStop()` or `RunOptions::stop_flag` has been signaled.
  [[nodiscard]] bool IsStopRequested() const noexcept {
    return external_stop_.load(std::memory_order_acquire) ||
           (options_.stop_flag != nullptr && options_.stop_flag->load(std::memory_order_acquire));
  }

  [[nodiscard]] Status ExternalDeposit(SignalId sig, const Logic4& val);
  [[nodiscard]] Status ExternalForce(SignalId sig, const Logic4& val);
  [[nodiscard]] Status ExternalRelease(SignalId sig);
  [[nodiscard]] Status ExternalWriteArrayElem(ArrayId arr, uint32_t linear_idx, const Logic4& val);
  [[nodiscard]] std::string ReadStringSignal(SignalId sig) const;
  [[nodiscard]] Status ExternalWriteStringSignal(SignalId sig, std::string val);

  // Interactive debug signal control (IEEE 1800 §10.6.2) by hierarchical path.
  [[nodiscard]] Status ForceSignal(std::string_view path, const Logic4& val);
  [[nodiscard]] Status ReleaseSignal(std::string_view path);
  [[nodiscard]] Status DepositSignal(std::string_view path, const Logic4& val);
  [[nodiscard]] std::vector<ActiveForceInfo> ActiveForces() const;

  // Interactive debugger & fine-grained stepping (supports resuming across pauses/breakpoints).
  [[nodiscard]] DebugController& Debugger() noexcept;
  [[nodiscard]] const DebugController& Debugger() const noexcept;
  [[nodiscard]] Result<RunResult> RunFor(uint64_t duration);
  [[nodiscard]] Result<RunResult> RunUntil(uint64_t target_time);
  [[nodiscard]] Result<RunResult> StepTime(uint64_t steps = 1);
  [[nodiscard]] Result<RunResult> StepDelta(uint64_t deltas = 1);

  // Hung-process / UVM objection introspection, driver/load trace, transactions & profiler.
  [[nodiscard]] HungProcessReport InspectHungProcesses() const;
  [[nodiscard]] SignalConnectivityReport TraceSignalDriversAndLoads(
      std::string_view signal_path) const;
  [[nodiscard]] ProfileReport CaptureProfileReport() const;
  uint64_t BeginTransaction(std::string stream, std::string label, uint64_t parent_id = 0,
                            std::vector<std::pair<std::string, std::string>> attributes = {});
  void EndTransaction(uint64_t tr_id, std::string status = "ok");
  [[nodiscard]] bool DumpHitLimit() const noexcept;
  [[nodiscard]] uint64_t DumpBytesWritten() const noexcept;

  // Plusargs queries (IEEE 1800 §21.6) & deterministic kernel PRNG.
  [[nodiscard]] bool TestPlusarg(std::string_view prefix) const noexcept;
  [[nodiscard]] std::optional<ParsedPlusargValue> ValuePlusarg(std::string_view fmt_str,
                                                               uint32_t width = 32,
                                                               bool is_signed = true) const;

  // GLS Timing, IEEE 1497-2001 SDF Annotation & Per-Instance Waivers (`kernel_gls_timing.cpp`).
  [[nodiscard]] Status AnnotateSdfFile(const std::filesystem::path& path,
                                       ScopeId target_scope = ScopeId::Invalid(),
                                       std::optional<ir::MtmCorner> corner_override = std::nullopt);
  [[nodiscard]] Status AnnotateSdfString(
      std::string_view sdf_text, std::string_view virtual_name = "<sdf>",
      ScopeId target_scope = ScopeId::Invalid(),
      std::optional<ir::MtmCorner> corner_override = std::nullopt);
  [[nodiscard]] Status LoadTfile(const std::filesystem::path& path);
  [[nodiscard]] Status LoadTfileString(std::string_view text);
  [[nodiscard]] const GlsTimingEngine* GlsTiming() const noexcept;
  [[nodiscard]] GlsTimingEngine* MutableGlsTiming();
  [[nodiscard]] GlsTimingStats GlsStats() const noexcept;
  [[nodiscard]] const std::vector<TimingViolationEvent>& GlsTimingViolations() const noexcept;
  [[nodiscard]] const std::vector<ir::SdfDiagnostic>& GlsDiagnostics() const noexcept;

  // Live Gate/Switch/Strength/Net-Delay VPI Reflection (`kernel_gate_switch.cpp`).
  [[nodiscard]] size_t GateSwitchPrimitiveCount() const noexcept;
  [[nodiscard]] std::optional<std::pair<ir::DelayTuple, double>> GetGateSwitchPrimitiveDelay(
      size_t idx, ScopeId* out_scope = nullptr, std::string* out_name = nullptr) const;
  [[nodiscard]] bool PutGateSwitchPrimitiveDelay(size_t idx, const ir::DelayTuple& delays,
                                                 double scale, bool append);
  [[nodiscard]] std::optional<std::pair<ir::DelayTuple, double>> GetGateSwitchNetDelay(
      SignalId sig) const;
  [[nodiscard]] bool PutGateSwitchNetDelay(SignalId sig, const ir::DelayTuple& delays, double scale,
                                           bool append);
  [[nodiscard]] std::optional<ir::StrengthBit> GetSignalBitStrength(
      SignalId sig, uint32_t bit = 0) const noexcept;
  [[nodiscard]] uint64_t PrngState() const noexcept;
  void SetPrngState(uint64_t state) noexcept;
  [[nodiscard]] uint64_t NextPrng() noexcept;

  // Disk checkpoint / restart (`libs/svpp_sim/src/checkpoint.cpp`).
  [[nodiscard]] Status SaveCheckpoint(const std::filesystem::path& path) const;
  [[nodiscard]] Status LoadCheckpoint(const std::filesystem::path& path);

  // Automatic & explicit mark-and-sweep HVL heap garbage collection
  // (`libs/svpp_sim/src/hvl_gc.cpp`).
  HvlGcStats CollectGarbage();
  [[nodiscard]] HvlGcStats GcStats() const noexcept;
  void PinObject(ObjectId id);
  void UnpinObject(ObjectId id);

  [[nodiscard]] bool IsFinished() const noexcept;
  [[nodiscard]] uint64_t CurrentTime() const noexcept { return now_; }
  [[nodiscard]] uint32_t CurrentDelta() const noexcept;
  [[nodiscard]] uint64_t TotalDeltas() const noexcept;
  [[nodiscard]] const ir::SimDesign& Design() const noexcept { return design_; }
  [[nodiscard]] const StateBuffer& State() const noexcept { return state_; }
  [[nodiscard]] StateBuffer& MutableState() noexcept { return state_; }
  [[nodiscard]] const DesignLayoutCertificate& LayoutCertificate() const noexcept;
  [[nodiscard]] uint64_t FastPathEvalCount() const noexcept;
  [[nodiscard]] const HvlHeap& Heap() const noexcept;
  [[nodiscard]] KernelSnapshot CaptureSnapshot() const;
  void RestoreSnapshot(const KernelSnapshot& snap);

 private:
  struct Impl;
  const ir::SimDesign& design_;
  RunOptions options_;
  StateBuffer state_;
  uint64_t now_ = 0;
  PhaseHook* hook_ = nullptr;
  DpiDispatcher* dpi_ = nullptr;
  ConstraintSolver* solver_ = nullptr;
  CoverageCollector* coverage_ = nullptr;
  CodeCoverageCollector* code_cov_ = nullptr;
  PowerIntentEngine* lp_ = nullptr;
  VpiCheckpointHook* vpi_ckpt_hook_ = nullptr;
  UvmHdlHook* uvm_hdl_hook_ = nullptr;
  std::atomic<bool> external_stop_{false};
  std::unique_ptr<Impl> impl_;
};

}  // namespace svpp::sim
