#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "svpp/sim/kernel.hpp"
#include "svpp/sim/vcd.hpp"

namespace svpp::sim {

namespace detail {

Bit4 InvertBit4(Bit4 b) noexcept;
Bit4 EvalTriBufBit(Bit4 d, Bit4 en, bool invert_data, bool invert_en) noexcept;
Logic4 FillBits(uint32_t width, Bit4 bit, bool is_signed = false);
Logic4 Bit1(Bit4 b);
Logic4 Bool1(bool v);
std::optional<int> CompareLogic4(const Logic4& a, const Logic4& b, bool as_signed);
Logic4 EvalLogicalEq(const Logic4& a, const Logic4& b, bool negate);
Logic4 EvalCaseEq(const Logic4& a, const Logic4& b, bool negate);
Logic4 EvalCaseZEq(const Logic4& a, const Logic4& b);
Logic4 EvalCaseXEq(const Logic4& a, const Logic4& b);
Logic4 EvalWildEq(const Logic4& a, const Logic4& b, bool negate);
Logic4 EvalShift(const Logic4& lhs, const Logic4& rhs, ir::IrBinaryOp op);
Logic4 EvalUnary(ir::IrUnaryOp op, const Logic4& v);
Logic4 EvalBinary(ir::IrBinaryOp op, const Logic4& a, const Logic4& b);
Logic4 ExtractSlice(const Logic4& base, int64_t lsb, uint32_t width, bool result_signed);
Logic4 ApplySliceWrite(const Logic4& current, const Logic4& rhs, int64_t lsb, uint32_t width);
std::string FormatBinary(const Logic4& v, bool trim_zeros);
std::string FormatHex(const Logic4& v, bool trim_zeros);
std::string FormatDecimal(const Logic4& v, bool zero_width);
bool MatchesEdge(ir::IrEdge edge, Bit4 old_lsb, Bit4 new_lsb) noexcept;
bool IsAmbiguousEdge(ir::IrEdge edge, Bit4 old_lsb, Bit4 new_lsb) noexcept;
Bit4 MergeTMergeBit(Bit4 a, Bit4 b) noexcept;
Logic4 MergeTMergeLogic4(const Logic4& a, const Logic4& b);
bool MatchesKnownBits(const Logic4& pat, int64_t val) noexcept;

/// Cache-line-isolated write log for lock-free parallel wave evaluation.
struct alignas(128) SimWriteLog {
  struct DirectWrite {
    ProcessId proc = ProcessId::Invalid();
    SignalId sig = SignalId::Invalid();
    std::optional<int64_t> slice_lsb;
    uint32_t slice_width = 0;
    Logic4 value;
  };
  struct NetDriverWrite {
    ProcessId proc = ProcessId::Invalid();
    NetId net = NetId::Invalid();
    DriverId driver = DriverId::Invalid();
    Logic4 value;
  };
  struct ArrayWrite {
    ProcessId proc = ProcessId::Invalid();
    ArrayId arr = ArrayId::Invalid();
    uint32_t linear_idx = 0;
    std::optional<int64_t> slice_lsb;
    uint32_t slice_width = 0;
    Logic4 value;
  };
  struct NbaSigEntry {
    ProcessId proc = ProcessId::Invalid();
    SignalId sig = SignalId::Invalid();
    std::optional<int64_t> slice_lsb;
    uint32_t slice_width = 0;
    Logic4 value;
  };
  struct NbaArrEntry {
    ProcessId proc = ProcessId::Invalid();
    ArrayId arr = ArrayId::Invalid();
    uint32_t linear_idx = 0;
    std::optional<int64_t> slice_lsb;
    uint32_t slice_width = 0;
    Logic4 value;
  };
  struct StagedBranch {
    ProcessId proc = ProcessId::Invalid();
    BranchDecision decision;
  };
  struct StagedCovLine {
    ScopeId scope = ScopeId::Invalid();
    SourceLoc loc = SourceLoc::Unknown();
  };
  struct StagedCovBranch {
    const void* ir_node = nullptr;
    uint32_t arm_index = 0;
  };
  struct StagedCovCond {
    const ir::IrExpr* expr = nullptr;
    uint32_t bits = 0;
    uint32_t mask = 0;
    bool decision = false;
  };
  std::vector<DirectWrite> direct_writes;
  std::vector<NetDriverWrite> net_writes;
  std::vector<ArrayWrite> array_writes;
  std::vector<NbaSigEntry> nba_sig_writes;
  std::vector<NbaArrEntry> nba_arr_writes;
  std::vector<StagedBranch> branch_decisions;
  std::vector<StagedCovLine> cov_line_hits;
  std::vector<StagedCovBranch> cov_branch_hits;
  std::vector<StagedCovCond> cov_cond_hits;
  uint64_t xprop_merges = 0;
  uint64_t fastpath_evals = 0;
  std::optional<std::pair<ProcessId, Error>> worker_error;

  void Clear() noexcept {
    direct_writes.clear();
    net_writes.clear();
    array_writes.clear();
    nba_sig_writes.clear();
    nba_arr_writes.clear();
    branch_decisions.clear();
    cov_line_hits.clear();
    cov_branch_hits.clear();
    cov_cond_hits.clear();
    xprop_merges = 0;
    fastpath_evals = 0;
    worker_error.reset();
  }
};

class ParallelWavePool;
struct ParallelWavePoolDeleter {
  void operator()(ParallelWavePool* p) const noexcept;
};
using ParallelWavePoolPtr = std::unique_ptr<ParallelWavePool, ParallelWavePoolDeleter>;

struct SvaSeqRuntimeState;
struct SvaSeqStateDeleter {
  void operator()(SvaSeqRuntimeState* p) const noexcept;
};
using SvaSeqRuntimePtr = std::unique_ptr<SvaSeqRuntimeState, SvaSeqStateDeleter>;

struct SvaSeqStepResult {
  std::vector<std::vector<Logic4>> matches;
  bool alive = false;
};

struct SvaPropRuntimeState;
struct SvaPropStateDeleter {
  void operator()(SvaPropRuntimeState* p) const noexcept;
};
using SvaPropRuntimePtr = std::unique_ptr<SvaPropRuntimeState, SvaPropStateDeleter>;

struct SvaMultiClkAttempt;
struct SvaMultiClkAttemptDeleter {
  void operator()(SvaMultiClkAttempt* p) const noexcept;
};
using SvaMultiClkAttemptPtr = std::unique_ptr<SvaMultiClkAttempt, SvaMultiClkAttemptDeleter>;

struct GatedPastSite {
  const ir::SysFuncIrExpr* node = nullptr;
  uint64_t clock_key = 0;
  size_t max_depth = 64u;
  std::deque<Logic4> values;
};

}  // namespace detail

class GateSwitchEngine;

struct Kernel::Impl {
  Impl();
  ~Impl();

  // Multi-driver net state: `net_drivers[net_idx][drv_idx]` holds the driver's slice value.
  std::vector<std::vector<Logic4>> net_drivers;

  // Signal / unpacked array -> sensitive processes waiting on it (static continuous/gate/comb).
  std::vector<std::vector<ProcessId>> static_fanout;
  std::vector<std::vector<ProcessId>> array_fanout;
  std::vector<std::vector<ProcessId>> continuous_writers;

  struct DynamicWaiter {
    ProcessId proc = ProcessId::Invalid();
    ir::IrEdge edge = ir::IrEdge::kLevel;
    const ir::IrExpr* iff_expr = nullptr;
  };
  std::vector<std::vector<DynamicWaiter>> dynamic_waiters;
  std::vector<ProcessId> cond_waiters;  ///< Suspended `wait (expr)` processes (IEEE §9.4.3).

  /// Live pass-by-reference argument binding (IEEE 1800-2023 §13.5.2).
  struct RefBinding {
    const ir::IrLvalue* lval = nullptr;
    std::vector<Logic4>* sync_locals = nullptr;
    std::vector<uint32_t>* sync_shared_cells = nullptr;
    std::optional<size_t> proc_frame_owner;
    ArrayId fixed_array = ArrayId::Invalid();
    uint32_t queue_handle = 0;
    std::shared_ptr<const uint8_t> queue_token;
  };

  // Procedural execution stack frame (supports arbitrary suspension inside tasks & loops).
  struct ExecFrame {
    enum class Kind : uint8_t {
      kStmt,
      kBlock,
      kFor,
      kWhile,
      kRepeat,
      kForever,
      kAlwaysLoop,
      kTaskCall,
      kCycleDelay,
      kDpiTaskResume,
    };
    Kind kind = Kind::kStmt;
    const ir::IrStmt* stmt = nullptr;
    size_t index = 0;            ///< Next statement index in block/task, or phase in `For`/`While`.
    int64_t remaining = 0;       ///< Remaining count for `Repeat` or `CycleDelay` (`##N`).
    uint32_t subprogram_id = 0;  ///< For `kTaskCall` or `kDpiTaskResume` (import subprogram ID).
    const std::vector<std::optional<ir::IrLvalue>>* out_lvals = nullptr;
    std::vector<std::optional<RefBinding>> ref_bindings;  ///< Live `ref` arg bindings.
    std::vector<Logic4> saved_locals;                ///< Caller locals restored on task return.
    std::vector<uint32_t> saved_shared_local_cells;  ///< Caller shared-cell table restored.
    ObjectId saved_this = ObjectId::Invalid();       ///< Caller `this` handle restored.
    SignalId cycle_clk = SignalId::Invalid();
    ir::IrEdge cycle_edge = ir::IrEdge::kPosedge;
    std::shared_ptr<DpiTaskFiberSession> dpi_fiber;
    uint32_t dpi_export_sub_id = 0;
    std::vector<DpiArgVal> dpi_export_result_args;
    DpiArgVal dpi_export_result_ret;
  };

  struct ProcRuntime {
    std::vector<ExecFrame> frames;
    std::vector<Logic4> locals;
    std::vector<uint32_t>
        shared_local_cells;  ///< Parallel to `locals`: >0 => `HvlHeap::local_cells_`.
    std::optional<uint32_t>
        origin_subprogram_id;  ///< Enclosing subprogram for `fork` inside task/func.
    bool active = false;
    bool finished = false;
    bool suspended = false;
    bool resume_pending =
        false;  ///< Ready event/delay fired while `suspended == true` (IEEE §9.7).
    bool killed = false;
    bool waiting_event = false;
    bool pending_ambiguous_edge = false;
    bool pending_definite_edge = false;
    bool waiting_delay = false;
    bool queued_active = false;
    bool is_reactive = false;
    ScopeId owner_scope = ScopeId::Invalid();
    ScopeId program_scope = ScopeId::Invalid();
    SignalId last_clock_sig = SignalId::Invalid();
    ir::IrEdge last_clock_edge = ir::IrEdge::kPosedge;
    uint64_t last_deferred_assert_time = UINT64_MAX;
    ProcessId parent_proc = ProcessId::Invalid();
    uint32_t fork_group_id = 0;
    bool waiting_fork = false;
    uint32_t waiting_fork_group = 0;  ///< 0 = any group (`wait fork`), >0 = specific `fork..join`.
    bool wait_any_mode = false;
    ObjectId current_this = ObjectId::Invalid();
    std::vector<ProcessId> await_waiters;
    uint64_t rng_state = 0;  ///< Per-process RNG state (IEEE §9.7 / §18.14).
    bool rng_initialized = false;
  };

  std::vector<ProcRuntime> procs;
  HvlHeap hvl_heap;
  std::vector<ObjectId> pinned_objects;
  std::vector<std::string> string_signals;
  StateBuffer preponed_state;
  StateBuffer initial_state;
  std::vector<uint32_t> nba_event_triggers;
  std::vector<uint32_t> re_nba_event_triggers;
  uint32_t next_fork_group_id = 1;

  struct NbaSignalWrite {
    SignalId sig = SignalId::Invalid();
    std::optional<int64_t> slice_lsb;
    uint32_t slice_width = 0;
    Logic4 value;
    ProcessId driver = ProcessId::Invalid();
  };

  struct NbaArrayWrite {
    ArrayId arr = ArrayId::Invalid();
    uint32_t linear_idx = 0;
    std::optional<int64_t> slice_lsb;
    uint32_t slice_width = 0;
    Logic4 value;
  };

  struct StrobeEntry {
    const ir::DisplayIrStmt* stmt = nullptr;
    std::vector<Logic4> locals_snapshot;
  };

  struct FileStrobeEntry {
    int32_t fd = 0;
    const ir::FileIoIrStmt* stmt = nullptr;
    std::vector<Logic4> locals_snapshot;
    ScopeId owner_scope = ScopeId::Invalid();
  };

  struct TimeFormatState {
    bool configured = false;
    int32_t units_exp = -9;
    uint32_t prec_digits = 0;
    std::string suffix;
    uint32_t min_width = 20;
  };

  struct TimeSlot {
    std::vector<ProcessId> wake_procs;
    std::vector<std::pair<uint32_t, bool>>
        delayed_event_triggers;  ///< `{event_handle, is_reactive}`.
    std::vector<NbaSignalWrite> delayed_nba_signals;
    std::vector<NbaArrayWrite> delayed_nba_arrays;
    std::vector<NbaSignalWrite> delayed_re_nba_signals;
    std::vector<NbaArrayWrite> delayed_re_nba_arrays;
    std::vector<Kernel::ExternalCallback> start_of_sim_time_callbacks;
    std::vector<Kernel::ExternalCallback> ext_callbacks;
    std::vector<Kernel::ExternalCallback> nba_synch_callbacks;
    std::vector<Kernel::ExternalCallback> rw_synch_callbacks;
    std::vector<Kernel::ExternalCallback> ro_synch_callbacks;
    std::vector<Kernel::ExternalCallback> end_of_sim_time_callbacks;
  };

  struct WaitOrderWaiter {
    ProcessId proc = ProcessId::Invalid();
    std::vector<uint32_t> event_handles;
    size_t next_idx = 0;
    const ir::IrStmt* pass_stmt = nullptr;
    const ir::IrStmt* fail_stmt = nullptr;
    SourceLoc loc = SourceLoc::Unknown();
  };
  std::vector<WaitOrderWaiter> wait_order_waiters;

  struct DeferredAssertEntry {
    ProcessId owner_proc = ProcessId::Invalid();
    uint64_t time = 0;
    const ir::IrStmt* stmt = nullptr;
    bool passed = false;
    std::string evaluated_text;
    std::string sampled_display;
    std::vector<Logic4> locals_snapshot;
  };

  struct ActiveMonitor {
    const ir::DisplayIrStmt* stmt = nullptr;
    std::vector<Logic4> locals_snapshot;
    std::vector<std::string> last_arg_vals;
    bool force_next = false;
    bool enabled = true;
  };

  std::deque<ProcessId> active_queue;
  std::deque<ProcessId> inactive_queue;
  std::vector<NbaSignalWrite> nba_signal_queue;
  std::vector<NbaArrayWrite> nba_array_queue;
  std::deque<ProcessId> reactive_queue;
  std::deque<ProcessId> re_inactive_queue;
  std::vector<NbaSignalWrite> re_nba_signal_queue;
  std::vector<NbaArrayWrite> re_nba_array_queue;
  std::vector<DeferredAssertEntry> observed_deferred_asserts;
  std::vector<DeferredAssertEntry> final_deferred_asserts;
  std::vector<StrobeEntry> strobe_queue;
  std::vector<FileStrobeEntry> file_strobe_queue;
  TimeFormatState time_format;
  ActiveMonitor active_monitor;
  std::vector<bool> program_scope_exited;
  std::vector<ScopeId> all_program_scopes;
  bool pending_implicit_finish = false;
  std::vector<Kernel::ExternalCallback> start_of_sim_time_callbacks;
  std::vector<Kernel::ExternalCallback> next_start_of_sim_time_callbacks;
  std::vector<Kernel::ExternalCallback> nba_synch_callbacks;
  std::vector<Kernel::ExternalCallback> rw_synch_callbacks;
  std::vector<Kernel::ExternalCallback> ro_synch_callbacks;
  std::vector<Kernel::ExternalCallback> end_of_sim_time_callbacks;
  std::vector<Kernel::ExternalCallback> next_sim_time_callbacks;
  std::map<uint64_t, TimeSlot> time_wheel;
  std::optional<Error> runtime_error;

  ir::PartitionPlan plan;
  DesignLayoutCertificate layout_cert;
  uint64_t fastpath_eval_count = 0;
  std::vector<detail::SimWriteLog> parallel_logs;
  std::vector<std::vector<ProcessId>> parallel_per_part;
  detail::ParallelWavePoolPtr wave_pool;

  // IEEE 1800-2023 §16 Concurrent & Immediate SVA Runtime State
  struct SvaNfaState {
    bool in_consequent = false;
    uint32_t step_idx = 0;
    uint32_t wait_min = 0;  ///< Remaining minimum cycles before evaluating `step_idx`.
    uint32_t wait_max = 0;  ///< Remaining maximum cycles before `step_idx` expires.
  };

  struct SvaAttempt {
    uint32_t start_cycle = 0;
    uint64_t start_time = 0;
    bool ante_ever_matched = false;
    std::vector<SvaNfaState> frontier;
  };

  struct SvaControlState {
    bool locked = false;
    bool enabled = true;
    bool pass_nonvacuous_enabled = true;
    bool pass_vacuous_enabled = true;
    bool fail_enabled = true;
  };

  struct SvaPropAttempt {
    uint32_t start_cycle = 0;
    uint64_t start_time = 0;
    ProcessId expect_waiter = ProcessId::Invalid();
    const ir::IrStmt* expect_stmt = nullptr;
    std::optional<uint64_t> skip_tick_time;
    detail::SvaPropRuntimePtr root;
  };

  struct SvaMonitorState {
    SvaMonitorState() = default;
    SvaMonitorState(const SvaMonitorState&) = delete;
    SvaMonitorState& operator=(const SvaMonitorState&) = delete;
    SvaMonitorState(SvaMonitorState&&) = default;
    SvaMonitorState& operator=(SvaMonitorState&&) = default;

    uint32_t cycle = 0;
    SvaControlState ctl;
    std::deque<StateBuffer>
        history;  ///< Preponed state snapshots at prior clock ticks (back=prev).
    std::vector<SvaAttempt> attempts;
    std::vector<SvaPropAttempt> prop_attempts;
    std::vector<detail::SvaMultiClkAttemptPtr> multiclk_attempts;
    std::vector<detail::SvaSeqRuntimePtr> event_attempts;
    std::vector<ProcessId> event_waiters;
    std::optional<uint64_t> last_event_match_time;
  };

  std::vector<SvaMonitorState> sva_monitors;
  std::unordered_map<uint64_t, SvaControlState> imm_assert_ctl;
  std::unordered_map<std::string, SvaControlState> imm_assert_label_ctl;
  std::unordered_map<std::string, size_t> assertion_stats_index;
  std::vector<AssertionStats> assertion_stats;
  std::vector<std::vector<uint32_t>> sva_by_clock;
  std::vector<std::vector<uint32_t>> sva_by_async_abort;
  std::vector<uint32_t> pending_sva_ticks;
  std::vector<ir::SvaClockEvent> fired_sva_clocks;
  struct QueuedSvaMatchCall {
    const ir::IrStmt* stmt = nullptr;
    std::vector<Logic4> locals;
  };
  std::vector<QueuedSvaMatchCall> pending_sva_match_calls;
  const std::deque<StateBuffer>* active_sva_history_ = nullptr;
  std::unordered_map<uint64_t, std::deque<StateBuffer>> clock_sva_history;
  size_t sva_history_limit_ = 64u;
  std::vector<detail::GatedPastSite> gated_past_sites;
  std::unordered_map<uint64_t, std::vector<size_t>> gated_past_by_clock;
  std::unordered_map<const ir::SysFuncIrExpr*, size_t> gated_past_by_node;
  std::vector<std::vector<ir::IrEdge>> tracked_sample_clocks;
  std::vector<uint64_t> pending_sample_clock_ticks;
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
  std::vector<uint8_t> proc_xprop_enabled;
  std::vector<uint8_t> xprop_warned_2state_sigs;
  std::vector<uint8_t> xprop_warned_2state_arrs;
  struct XPropOverlay;
  XPropOverlay* xprop_overlay_ = nullptr;
  std::vector<AssertionEvent> assertion_events;
  std::vector<IllegalBinHit> illegal_bin_hits;
  std::vector<PowerDomainEvent> power_events;
  std::vector<PstTransitionEvent> pst_transitions;
  std::vector<Logic4> lp_prev_state;
  struct EventCovTrigger {
    uint32_t cg_handle = 0;
    uint32_t cg_id = 0;
  };
  std::vector<EventCovTrigger> event_cov_triggers;
  std::vector<uint32_t> pending_cov_samples;

  VcdWriter vcd;
  std::string stdout_buf;
  bool initialized = false;
  bool finalized = false;
  bool finished = false;
  bool time_slot_settled = false;
  bool stop_requested = false;
  bool stopped_externally = false;
  uint64_t delta_count = 0;
  uint32_t current_delta = 0;
  uint32_t sync_call_depth = 0;
  uint64_t sync_loop_iters = 0;
  uint64_t prng_state = 0x9E3779B97F4A7C15ULL;

  // Interactive debugger & breakpoint state (`debug_control.cpp`).
  DebugController debugger;
  std::optional<StopEvent> pending_stop;
  std::optional<SourceLoc> skip_line_bp_once;

  struct RunSliceOpts {
    std::optional<uint64_t> max_time;
    bool strict_time_limit = false;
    bool run_final_on_done = true;
    bool stop_on_time_limit_pauses = false;
    uint64_t max_time_steps = 0;
    uint64_t max_deltas = 0;
  };

  // Local string pool, file I/O descriptors, and positive clocking input-skew history.
  const std::vector<ir::LocalSlotMeta>* current_local_metas_ = nullptr;
  const std::vector<Logic4>* current_locals_base_ = nullptr;
  std::vector<uint32_t>* current_shared_cells_ = nullptr;
  std::string_view current_subprogram_full_path_;
  std::optional<uint32_t> current_subprogram_id_;
  std::unordered_map<uint64_t, std::string> local_string_pool;
  uint64_t next_local_str_id = 1;
  struct OpenFile {
    std::fstream stream;
    std::string mode;
    bool readable = false;
    bool writable = false;
    int32_t last_error = 0;
    std::string last_error_msg;
    std::optional<unsigned char> pushed;
  };
  std::array<std::unique_ptr<OpenFile>, 31> mcd_channels;  ///< MCD bits 1..30 (bit 0 = stdout).
  std::unordered_map<uint32_t, std::unique_ptr<OpenFile>> open_files;  ///< Bit-31 FDs.
  uint32_t next_fd_id = 3;  ///< 0=stdin, 1=stdout, 2=stderr reserved per IEEE §21.3.1.
  std::filesystem::path active_work_dir;
  bool track_clocking_history = false;
  std::vector<std::vector<std::pair<uint64_t, Logic4>>> sig_history;

  // IEEE 1800-2023 §14 Clocking Block Runtime State (`clocking_runtime.cpp`).
  struct PendingCycleDrive {
    SignalId clk_sig = SignalId::Invalid();
    ir::IrEdge clk_edge = ir::IrEdge::kPosedge;
    uint64_t remaining_cycles = 0;
    SignalId target_sig = SignalId::Invalid();
    uint64_t output_skew = 0;
    Logic4 value = Logic4::Zero(1);
    ProcessId driver = ProcessId::Invalid();
  };
  std::vector<std::vector<uint32_t>> clockings_by_signal;
  std::vector<std::unordered_map<std::string, Logic4>> clocking_sampled_values;
  std::vector<bool> clocking_has_sampled;
  std::vector<uint64_t> clocking_last_event_time;
  std::vector<uint32_t> pending_clocking_zero_samples;
  std::vector<PendingCycleDrive> pending_cycle_drives;

  struct EvalVal {
    bool is_string = false;
    bool is_real = false;
    double real_val = 0.0;
    Logic4 logic = Logic4::Zero(1);
    std::string str;
  };

  StateBuffer* mut_state_for_calls_ = nullptr;
  std::vector<Logic4>* caller_locals_for_calls_ = nullptr;
  const std::vector<std::optional<RefBinding>>* active_ref_bindings_ = nullptr;
  Kernel* owner_kernel_ = nullptr;
  ProcessId current_proc_ = ProcessId::Invalid();
  ScopeId current_exec_scope_ = ScopeId::Invalid();
  ObjectId current_this_ = ObjectId::Invalid();
  size_t uvm_dpi_arg_idx_ = 0;
  std::vector<std::string> uvm_dpi_regex_patterns_;
  std::string uvm_dpi_regex_err_;

  // IEEE 1800-2023 §10.6.1 procedural continuous `assign` / `deassign` runtime state.
  struct ProcAssignEntry {
    const ir::IrExpr* rhs = nullptr;
    std::vector<Logic4> locals_snapshot;
    std::vector<SignalId> rhs_reads;
  };
  std::unordered_map<uint32_t, ProcAssignEntry> proc_assigns;
  std::vector<std::vector<SignalId>> proc_assign_fanout;
  bool in_proc_assign_commit_ = false;

  // IEEE 1800-2023 §10.6.2 dynamic procedural `force` tracking (whole or bit/part-select).
  struct ActiveForceEntry {
    uint32_t lsb = 0;
    uint32_t width = 0;  ///< 0 means full signal width.
    const ir::IrExpr* rhs = nullptr;
    std::vector<Logic4> locals_snapshot;
    std::vector<SignalId> rhs_reads;
  };
  std::unordered_map<uint32_t, std::vector<ActiveForceEntry>> active_dynamic_forces;
  std::vector<std::vector<SignalId>> force_fanout;
  bool in_force_reeval_ = false;

  void RecordClockingHistory(uint64_t t, const StateBuffer& st);
  void InitClockingRuntime(const ir::SimDesign& design);
  void ResetClockingRuntimeOnRestore();
  bool EvalEventIffGuard(const ir::SimDesign& design, const StateBuffer& state,
                         const ir::IrExpr* iff_expr, uint64_t now,
                         const std::vector<Logic4>* locals = nullptr);
  void OnClockingEventsForSignal(const ir::SimDesign& design, StateBuffer& state, SignalId sig,
                                 const Logic4& old_val, const Logic4& new_val, uint64_t now);
  void FlushObservedClockingSamples(const ir::SimDesign& design, const StateBuffer& state);
  EvalVal EvalScopeArrayIndex(const ir::SimDesign& design, const StateBuffer& state,
                              const ir::ScopeArrayIndexIrExpr& arr,
                              const std::vector<Logic4>& locals, uint64_t now, uint32_t rec_depth);
  EvalVal EvalClockingOrVifFieldRead(const ir::SimDesign& design, const StateBuffer& state,
                                     const ir::ObjFieldReadIrExpr& rd,
                                     const std::vector<Logic4>& locals, uint64_t now,
                                     uint32_t rec_depth);
  bool CommitClockingObjFieldWrite(const ir::SimDesign& design, StateBuffer& state,
                                   const ir::ObjFieldLval& target, const Logic4& rhs,
                                   const std::vector<Logic4>& locals, uint64_t now,
                                   ProcessId driver, bool is_nba);
  void ScheduleIntraCycleDrive(const ir::SimDesign& design, StateBuffer& state,
                               const ir::AssignIrStmt& stmt, const Logic4& rhs,
                               const std::vector<Logic4>& locals, uint64_t now, ProcessId driver);
  bool RegisterDynamicClockingWaiter(const ir::SimDesign& design, const StateBuffer& state,
                                     ProcessId pid, const ir::DynamicSensitivity& dev,
                                     const std::vector<Logic4>& locals, uint64_t now);
  uint64_t InternLocalString(std::string_view sv);
  std::string LookupLocalString(uint64_t id) const;
  [[nodiscard]] ScopeId ActiveScopeId(const ir::SimDesign& design) const noexcept;
  [[nodiscard]] ir::TimescaleInfo ActiveTimescale(const ir::SimDesign& design) const noexcept;
  [[nodiscard]] uint64_t ScaleDelayToTicks(const ir::SimDesign& design, const EvalVal& dv,
                                           bool is_step) const noexcept;
  [[nodiscard]] uint64_t ScaleTimeToScopeInt(const ir::SimDesign& design,
                                             uint64_t now) const noexcept;
  [[nodiscard]] double ScaleTimeToScopeReal(const ir::SimDesign& design,
                                            uint64_t now) const noexcept;
  void ExecTimeSysTask(const ir::SimDesign& design, const StateBuffer& state,
                       const ir::TimeSysTaskIrStmt& stmt, const std::vector<Logic4>& locals,
                       uint64_t now);
  std::string FormatTimeDisplay(const ir::SimDesign& design, const EvalVal& arg, uint64_t now,
                                bool has_width, uint32_t field_width, bool has_prec,
                                uint32_t prec) const;
  std::string FormatStructFields(const ir::SimDesign& design, const Logic4& val,
                                 const std::vector<ir::PrintFieldInfo>& fields) const;
  std::string FormatPercentP(const ir::SimDesign& design, const StateBuffer& state,
                             const ir::IrExpr& source, const EvalVal& arg, bool zero_width) const;
  int32_t ExecFopenMcd(std::string_view path_str);
  int32_t ExecFopenFd(std::string_view path_str, std::string_view mode_str);
  void ExecFclose(int32_t desc);
  void ExecFileWrite(int32_t desc, std::string_view text, bool newline);
  void ExecFileFlush(std::optional<int32_t> desc);
  int32_t ExecFgetsImpl(int32_t desc, std::string& line_out);
  int32_t ExecFreadImpl(const ir::SimDesign& design, StateBuffer& state, int32_t desc,
                        ArrayId arr_id, const ir::IrLvalue* dst_lv,
                        std::optional<int64_t> start_opt, std::optional<int64_t> count_opt,
                        std::vector<Logic4>& target_locs, uint64_t now);
  int32_t ExecFerrorImpl(int32_t desc, std::string& msg_out);
  int32_t ExecFilePosition(ir::SysFuncKind kind, int32_t fd, int32_t arg, int32_t origin);
  EvalVal EvalFileIoSysFunc(const ir::SimDesign& design, const StateBuffer& state,
                            const ir::SysFuncIrExpr& node, const std::vector<Logic4>& locals,
                            uint64_t now, uint32_t rec_depth);
  void ExecFileIoStmt(const ir::SimDesign& design, StateBuffer& state, const ir::FileIoIrStmt& node,
                      std::vector<Logic4>& target_locs, uint64_t now, ProcessId pid);
  int32_t ExecScan(const ir::SimDesign& design, std::istream& input, std::string_view fmt_str,
                   const std::vector<std::optional<ir::IrLvalue>>& out_lvals, size_t lval_offset,
                   std::vector<Logic4>& target_locs, uint64_t now);
  int32_t ExecFscanfImpl(const ir::SimDesign& design, int32_t fd, std::string_view fmt_str,
                         const std::vector<std::optional<ir::IrLvalue>>& out_lvals,
                         size_t lval_offset, std::vector<Logic4>& target_locs, uint64_t now);
  bool PerformCheckedCast(const ir::SimDesign& design, StateBuffer& state,
                          const ir::IrLvalue& dest_lv, const Logic4& src_bits,
                          std::optional<std::string_view> src_str, std::vector<Logic4>& target_locs,
                          uint64_t now, ProcessId driver);
  static double EvalValAsDouble(const EvalVal& v) noexcept;
  EvalVal EvalExpr(const ir::SimDesign& design, const StateBuffer& state, const ir::IrExpr& expr,
                   const std::vector<Logic4>& locals, uint64_t now, uint32_t rec_depth,
                   std::optional<uint32_t> ctx_width = std::nullopt,
                   std::optional<bool> ctx_signed = std::nullopt);
  // IEEE 1800 §7.12/§10.6/§11.4.14/§11.6/§11.8/§13.5.2 runtime (`kernel_types_ext.cpp`).
  struct ExprTypeInfo {
    uint32_t width = 32;
    bool is_signed = false;
  };
  static Logic4 ResizeForAssign(const Logic4& rhs, uint32_t target_w, bool target_signed);
  ExprTypeInfo InferExprTypeInfo(const ir::SimDesign& design, const ir::IrExpr& expr,
                                 const std::vector<Logic4>& locals) const;
  EvalVal EvalStreamExpr(const ir::SimDesign& design, const StateBuffer& state,
                         const ir::StreamIrExpr& se, const std::vector<Logic4>& locals,
                         uint64_t now, uint32_t rec_depth);
  Logic4 EvalStreamSourceBits(const ir::SimDesign& design, const StateBuffer& state,
                              const ir::IrExpr& rhs_expr, const std::vector<Logic4>& locals,
                              uint64_t now, uint32_t rec_depth);
  void CommitStreamLval(const ir::SimDesign& design, StateBuffer& state, const ir::StreamLval& slv,
                        const Logic4& src_bits, std::vector<Logic4>& locals, uint64_t now,
                        ProcessId driver);
  bool TryAssignStreamToCollection(const ir::SimDesign& design, StateBuffer& state,
                                   const ir::IrLvalue& lhs, const Logic4& stream_bits,
                                   std::vector<Logic4>& locals, uint64_t now);
  EvalVal EvalCollectionLit(const ir::SimDesign& design, const StateBuffer& state,
                            const ir::CollectionLitIrExpr& clit, const std::vector<Logic4>& locals,
                            uint64_t now, uint32_t rec_depth);
  // IEEE 1800 §11.4.13 / §12.5 4-state `inside` & `case`/`casez`/`casex`
  // (`kernel_expr_4state.cpp`).
  struct CaseSelectResult {
    EvalVal selector_val;
    bool matched = false;
    int32_t matched_arm = -1;
    int32_t matched_item_idx = -1;
    const ir::IrStmt* chosen_body = nullptr;
  };
  EvalVal EvalInsideExpr(const ir::SimDesign& design, const StateBuffer& state,
                         const ir::InsideIrExpr& ie, const std::vector<Logic4>& locals,
                         uint64_t now, uint32_t rec_depth);
  CaseSelectResult EvalCaseSelect(const ir::SimDesign& design, const StateBuffer& state,
                                  const ir::CaseIrStmt& stmt, const std::vector<Logic4>& locals,
                                  uint64_t now, uint32_t rec_depth);
  EvalVal EvalArrayMethodExpr(const ir::SimDesign& design, const StateBuffer& state,
                              const ir::ArrayMethodIrExpr& am, const std::vector<Logic4>& locals,
                              uint64_t now, uint32_t rec_depth);
  void ExecArrayMethodStmt(const ir::SimDesign& design, StateBuffer& state,
                           const ir::ArrayMethodIrStmt& am, std::vector<Logic4>& locals,
                           uint64_t now, uint32_t rec_depth);
  const std::vector<std::optional<RefBinding>>* ActiveRefBindingsForProc(ProcessId pid) const;
  std::vector<Logic4>* ResolveRefLocals(const RefBinding& rb);
  EvalVal ReadRefBinding(const ir::SimDesign& design, const StateBuffer& state,
                         const RefBinding& rb, uint64_t now, uint32_t rec_depth);
  void WriteRefBinding(const ir::SimDesign& design, StateBuffer& state, const RefBinding& rb,
                       const std::optional<ir::BitSliceTarget>& slice, const Logic4& rhs,
                       std::optional<std::string_view> rhs_str, const std::vector<Logic4>& locals,
                       uint64_t now, ProcessId driver);
  // Queue ref indices are evaluated once, by BuildRefBindings at call entry.
  static bool NeedsArgumentValue(ir::ArgDir dir, const ir::IrExpr& actual) {
    const auto* read = std::get_if<ir::HvlIndexReadIrExpr>(&actual.node);
    return dir != ir::ArgDir::kOutput &&
           (dir != ir::ArgDir::kRef || !read || read->kind != ir::HvlKind::kQueue);
  }
  std::vector<std::optional<RefBinding>> BuildRefBindings(
      const ir::SimSubprogram& sub, const std::vector<std::optional<ir::IrLvalue>>& arg_lvals,
      std::vector<Logic4>* sync_caller_locals, std::optional<size_t> proc_frame_owner,
      const ir::SimDesign& design, const StateBuffer& state, uint64_t now);
  void ApplyProcAssign(const ir::SimDesign& design, StateBuffer& state, SignalId sig,
                       const ir::IrExpr* rhs, const std::vector<SignalId>& rhs_reads,
                       const std::vector<Logic4>& locals, uint64_t now, ProcessId driver);
  void ApplyProcDeassign(SignalId sig);
  void ReevalProcAssignsOnDepChange(const ir::SimDesign& design, StateBuffer& state,
                                    SignalId dep_sig, uint64_t now);
  void ReapplyProcAssignOnRelease(const ir::SimDesign& design, StateBuffer& state, SignalId sig,
                                  uint64_t now);
  Status ApplySvForce(const ir::SimDesign& design, StateBuffer& state,
                      const ir::ForceReleaseIrStmt& node, const std::vector<Logic4>& locals,
                      uint64_t now, ProcessId driver);
  Status ApplySvRelease(const ir::SimDesign& design, StateBuffer& state,
                        const ir::ForceReleaseIrStmt& node, const std::vector<Logic4>& locals,
                        uint64_t now, ProcessId driver);
  void ReevalDynamicForcesOnDepChange(const ir::SimDesign& design, StateBuffer& state,
                                      SignalId dep_sig, uint64_t now);
  std::optional<uint32_t> EvalArrayLinearIndex(const ir::SimDesign& design,
                                               const StateBuffer& state, const ir::SimArray& arr,
                                               const std::vector<ir::IrExprPtr>& idx_exprs,
                                               const std::vector<Logic4>& locals, uint64_t now,
                                               uint32_t rec_depth);
  EvalVal EvalHvlNew(const ir::SimDesign& design, const StateBuffer& state,
                     const ir::HvlNewIrExpr& ne, const std::vector<Logic4>& locals, uint64_t now,
                     uint32_t rec_depth);
  ir::HvlKind InferReceiverHvlKind(const ir::SimDesign& design, const ir::IrExpr& recv) const;
  EvalVal EvalHvlStmtReceiver(const ir::SimDesign& design, const StateBuffer& state,
                              const ir::HvlMethodCallIrStmt& node,
                              const std::vector<Logic4>& locals, uint64_t now, uint32_t rec_depth);
  std::optional<uint32_t> InferReceiverEnumId(const ir::SimDesign& design,
                                              const ir::IrExpr& recv) const;
  int64_t queue_last_index = -1;
  EvalVal EvalQueueIndex(const ir::SimDesign& design, const StateBuffer& state, uint32_t handle,
                         const ir::IrExpr& expr, const std::vector<Logic4>& locals, uint64_t now,
                         uint32_t rec_depth);
  void EnforceQueueBound(QueueSlot& q);
  EvalVal EvalHvlIndexRead(const ir::SimDesign& design, const StateBuffer& state,
                           const ir::HvlIndexReadIrExpr& rd, const std::vector<Logic4>& locals,
                           uint64_t now, uint32_t rec_depth, bool create_queue = false);
  EvalVal EvalObjFieldRead(const ir::SimDesign& design, const StateBuffer& state,
                           const ir::ObjFieldReadIrExpr& rd, const std::vector<Logic4>& locals,
                           uint64_t now, uint32_t rec_depth);
  EvalVal EvalHvlMethodExpr(const ir::SimDesign& design, const StateBuffer& state,
                            const ir::HvlMethodCallIrExpr& mc, const std::vector<Logic4>& locals,
                            uint64_t now, uint32_t rec_depth);
  // Modular HVL built-in methods (`hvl_builtins.cpp`: string §6.16, assoc §7.9, queue §7.10).
  Logic4 AllocInitialLocalValue(const ir::LocalSlotMeta& m);
  bool InitObjectFields(const ir::SimDesign& design, const StateBuffer& state, ObjectId oid,
                        const ir::SimClassDef& cdef, const std::vector<Logic4>& locals,
                        uint64_t now, uint32_t rec_depth);
  EvalVal EvalShallowCopyObject(const ir::SimDesign& design, const StateBuffer& state,
                                const ir::HvlNewIrExpr& ne, const std::vector<Logic4>& locals,
                                uint64_t now, uint32_t rec_depth);
  void ReportNullHandleDeref(std::string_view op, std::string_view member, SourceLoc loc);
  std::optional<Logic4> EvalContainerEquality(ir::IrBinaryOp op, ir::HvlKind lk, ir::HvlKind rk,
                                              uint32_t lh, uint32_t rh);
  std::optional<EvalVal> EvalStringBuiltinMethod(const ir::SimDesign& design,
                                                 const StateBuffer& state, const EvalVal& recv,
                                                 const ir::HvlMethodCallIrExpr& mc,
                                                 const std::vector<Logic4>& locals, uint64_t now,
                                                 uint32_t rec_depth);
  bool ExecStringBuiltinStmt(const ir::SimDesign& design, StateBuffer& state, const EvalVal& recv,
                             const ir::HvlMethodCallIrStmt& node, std::vector<Logic4>& locals,
                             uint64_t now, ProcessId pid, uint32_t rec_depth);
  std::optional<EvalVal> EvalQueueBuiltinMethod(uint32_t handle, const ir::HvlMethodCallIrExpr& mc);
  Status ExecQueueBuiltinStmt(const ir::SimDesign& design, const StateBuffer& state,
                              uint32_t handle, const ir::HvlMethodCallIrStmt& node,
                              const std::vector<Logic4>& locals, uint64_t now, SourceLoc loc,
                              uint32_t rec_depth);
  bool StepAssocArrayIter(const ir::SimDesign& design, StateBuffer& state, uint32_t handle,
                          std::string_view method, const std::vector<ir::IrExprPtr>& args,
                          const std::vector<std::optional<ir::IrLvalue>>& arg_lvals,
                          std::vector<Logic4>& locals, uint64_t now, ProcessId pid,
                          uint32_t rec_depth);
  std::optional<EvalVal> EvalAssocArrayBuiltinMethod(const ir::SimDesign& design,
                                                     const StateBuffer& state, uint32_t handle,
                                                     const ir::HvlMethodCallIrExpr& mc,
                                                     const std::vector<Logic4>& locals,
                                                     uint64_t now, uint32_t rec_depth);
  void ExecAssocArrayBuiltinStmt(const ir::SimDesign& design, StateBuffer& state, uint32_t handle,
                                 const ir::HvlMethodCallIrStmt& node, std::vector<Logic4>& locals,
                                 uint64_t now, ProcessId pid, uint32_t rec_depth);
  void SampleCovergroupInstance(const ir::SimDesign& design, const StateBuffer& state,
                                uint32_t cg_handle, const std::vector<ir::IrExprPtr>& args,
                                const std::vector<Logic4>& caller_locals, uint64_t now,
                                uint32_t rec_depth);
  void ExecCovDbStmt(const ir::SimDesign& design, const StateBuffer& state,
                     const ir::CovDbIrStmt& stmt, const std::vector<Logic4>& locals, uint64_t now,
                     uint32_t rec_depth);
  EvalVal EvalRandomizeExpr(const ir::SimDesign& design, const StateBuffer& state,
                            const ir::RandomizeIrExpr& re, const std::vector<Logic4>& locals,
                            uint64_t now, uint32_t rec_depth);
  EvalVal EvalCrvModeExpr(const ir::SimDesign& design, const StateBuffer& state,
                          const ir::CrvModeIrExpr& mq, const std::vector<Logic4>& locals,
                          uint64_t now, uint32_t rec_depth);
  void ExecCrvModeStmt(const ir::SimDesign& design, const StateBuffer& state,
                       const ir::CrvModeIrStmt& ms, const std::vector<Logic4>& locals, uint64_t now,
                       uint32_t rec_depth);
  EvalVal EvalDpiCall(const ir::SimDesign& design, const StateBuffer& state,
                      const ir::SimSubprogram& sub, const std::vector<ir::IrExprPtr>& args,
                      const std::vector<std::optional<ir::IrLvalue>>& arg_lvals,
                      const std::vector<Logic4>& caller_locals, uint64_t now, uint32_t rec_depth);
  bool MarshalDpiOpenArrayIn(const ir::SimDesign& design, const StateBuffer& state,
                             const ir::SubprogramArgMeta& meta, const ir::IrExpr& arg_expr,
                             const std::vector<Logic4>& caller_locals, uint64_t now,
                             uint32_t rec_depth, DpiArgVal& out_val);
  void MarshalDpiOpenArrayOut(const ir::SimDesign& design, StateBuffer& mut_state,
                              const ir::SubprogramArgMeta& meta, const ir::IrLvalue& lv,
                              const std::vector<Logic4>& caller_locals, const DpiArgVal& in_val);
  std::vector<DpiArgVal> BuildDpiCallArgs(const ir::SimDesign& design, const StateBuffer& state,
                                          const ir::SimSubprogram& sub,
                                          const std::vector<ir::IrExprPtr>& args,
                                          const std::vector<Logic4>& caller_locals, uint64_t now,
                                          uint32_t rec_depth);
  std::string_view ResolveDpiCallScope(const ir::SimDesign& design,
                                       const ir::SimSubprogram& sub) const noexcept;
  void WritebackDpiCallOutputs(const ir::SimDesign& design, StateBuffer& state,
                               const ir::SimSubprogram& sub,
                               const std::vector<std::optional<ir::IrLvalue>>& arg_lvals,
                               std::vector<Logic4>& caller_locals,
                               const std::vector<DpiArgVal>& dpi_args, uint64_t now);
  Status StartOrResumeDpiTaskFiber(const ir::SimDesign& design, StateBuffer& state, ProcessId pid,
                                   const ir::SimSubprogram& sub,
                                   const std::vector<ir::IrExprPtr>& args,
                                   const std::vector<std::optional<ir::IrLvalue>>& arg_lvals,
                                   uint64_t now);
  Status StepDpiTaskResumeFrame(const ir::SimDesign& design, StateBuffer& state, ProcessId pid,
                                uint64_t now);
  void AbortAllDpiFibers() noexcept;
  std::optional<EvalVal> TryCallUvmDpiBridge(const ir::SimDesign& design, StateBuffer& state,
                                             const ir::SimSubprogram& sub,
                                             std::vector<DpiArgVal>& dpi_args, uint64_t now);
  std::optional<EvalVal> TryCallUpfDpiBridge(const ir::SimDesign& design,
                                             const ir::SimSubprogram& sub,
                                             const std::vector<DpiArgVal>& dpi_args, uint64_t now);
  EvalVal EvalPureOrMutatingFunc(
      const ir::SimDesign& design, const StateBuffer& state, const ir::FuncCallIrExpr& call,
      const std::vector<Logic4>& caller_locals, uint64_t now, uint32_t rec_depth,
      const std::vector<std::optional<ir::IrLvalue>>* override_arg_lvals = nullptr);
  void ExecSyncStmt(const ir::SimDesign& design, const StateBuffer& state, const ir::IrStmt& stmt,
                    const ir::SimSubprogram& sub, std::vector<Logic4>& locals, uint64_t now,
                    uint32_t rec_depth, bool& returned, bool& broke, bool& continued);
  void WriteLocalLval(const ir::LocalLval& lv, const Logic4& rhs, std::vector<Logic4>& locals,
                      const ir::SimDesign& design, const StateBuffer& state, uint64_t now,
                      uint32_t rec_depth);
  void CommitSignalWrite(const ir::SimDesign& design, StateBuffer& state, SignalId sig,
                         const Logic4& new_val, ProcessId driver);
  Status ApplyForce(const ir::SimDesign& design, StateBuffer& state, SignalId sig,
                    const Logic4& val, ProcessId driver);
  Status ApplyRelease(const ir::SimDesign& design, StateBuffer& state, SignalId sig,
                      ProcessId driver);
  void RequeueActiveFront(ProcessId pid);
  Result<RunResult> RunSlice(const RunSliceOpts& slice);
  Status EnsureInitialized();
  Status RunFinalBlocksIfNeeded();
  void CommitArrayWrite(StateBuffer& state, ArrayId arr, uint32_t linear_idx, const Logic4& val,
                        std::optional<int64_t> slice_lsb = std::nullopt, uint32_t slice_width = 0);
  void CommitNetDriverWrite(const ir::SimDesign& design, StateBuffer& state, NetId net_id,
                            DriverId drv_id, const Logic4& slice_val, ProcessId driver);
  void OnSignalChanged(SignalId sig, const Logic4& old_val, const Logic4& new_val,
                       ProcessId driver);
  void EnqueueActive(ProcessId pid);
  void ScheduleClockingSkewWrite(const ir::SimDesign& design, StateBuffer& state, SignalId sig,
                                 Logic4 val, uint64_t delay, uint64_t now, ProcessId driver);
  [[nodiscard]] Logic4 CloneContainerIfNeeded(ir::HvlKind dst_hk, ir::HvlKind src_hk,
                                              const Logic4& rhs, uint32_t capacity = 0);
  [[nodiscard]] Logic4 EvalQueueConcatToHandle(const ir::SimDesign& design,
                                               const StateBuffer& state,
                                               const ir::ConcatIrExpr& cat,
                                               const std::vector<Logic4>& locals, uint64_t now,
                                               uint32_t rec_depth);
  [[nodiscard]] ir::HvlKind ResolveLvalHvlKind(const ir::SimDesign& design,
                                               const ir::IrLvalue& lv) const noexcept;
  void CommitBlockingLvalue(const ir::SimDesign& design, StateBuffer& state, const ir::IrLvalue& lv,
                            const Logic4& rhs, std::vector<Logic4>& locals, uint64_t now,
                            ProcessId driver,
                            std::optional<std::string_view> rhs_str = std::nullopt,
                            ir::HvlKind rhs_hvl_kind = ir::HvlKind::kNone);
  void ScheduleNbaLvalue(const ir::SimDesign& design, const StateBuffer& state,
                         const ir::IrLvalue& lv, const Logic4& rhs,
                         const std::vector<Logic4>& locals, uint64_t now, ProcessId driver,
                         uint64_t delay_ticks = 0u);
  Logic4 EvalGateOutput(const ir::SimDesign& design, const StateBuffer& state,
                        const ir::GateEvalSpec& spec, uint64_t now);
  void EvalCombinationalIntoLog(const ir::SimDesign& design, const StateBuffer& state,
                                const ir::SimProcess& proc, uint64_t now, detail::SimWriteLog& log);
  Status RunParallelCombWave(const ir::SimDesign& design, StateBuffer& state,
                             std::vector<ProcessId>& comb_wave, uint64_t now);
  Status RunSplittableCombBlock(const ir::SimDesign& design, StateBuffer& state, ProcessId pid,
                                uint64_t now);
  Status RunParallelFfWave(const ir::SimDesign& design, StateBuffer& state,
                           const std::vector<ProcessId>& ff_wave, uint64_t now);
  void FlushParallelCoverageAndBranches(uint32_t active_logs);
  void CommitMergedCombLogs(const ir::SimDesign& design, StateBuffer& state, uint32_t active_logs);
  void EnsureWavePoolInitialized();
  std::string FormatDisplayArgs(const ir::SimDesign& design, const StateBuffer& state,
                                const std::vector<ir::IrExprPtr>& args,
                                const std::vector<Logic4>& locals, uint64_t now);
  std::string FormatDisplay(const ir::SimDesign& design, const StateBuffer& state,
                            const ir::DisplayIrStmt& ds, const std::vector<Logic4>& locals,
                            uint64_t now);
  Status ExecReadMem(const ir::SimDesign& design, StateBuffer& state, const ir::ReadMemIrStmt& rm,
                     const std::vector<Logic4>& locals, uint64_t now,
                     const std::filesystem::path& work_dir);
  void DisableDescendants(ProcessId parent_id);
  void NotifyForkChildFinished(ProcessId child_id);
  void TriggerEventHandle(uint32_t handle, uint64_t now);
  void NotifyProcessFinished(ProcessId pid);
  void KillProcess(ProcessId target);
  // IEEE 1800-2023 §9 & §15 process / IPC helpers (`kernel_process_ipc.cpp`).
  [[nodiscard]] const Logic4& ReadLocalSlot(uint32_t slot,
                                            const std::vector<Logic4>& locals) const noexcept;
  [[nodiscard]] Logic4& MutLocalSlot(uint32_t slot, std::vector<Logic4>& locals) noexcept;
  [[nodiscard]] std::vector<Logic4> SnapshotEffectiveLocals(
      const std::vector<Logic4>& locals, const std::vector<uint32_t>& shared_cells) const;
  void PromoteLocalsToSharedCells(std::vector<Logic4>& locals, std::vector<uint32_t>& shared_cells);
  void DetachAutoLocalSlots(const ir::SimDesign& design, ProcessId pid,
                            const std::vector<uint32_t>& auto_slots);
  void SpawnForkChildren(const ir::ForkIrStmt& node, ProcessId parent_pid,
                         std::vector<Logic4>& parent_locals,
                         std::vector<uint32_t>& parent_shared_cells,
                         std::optional<uint32_t> origin_sub_id, ObjectId parent_this,
                         bool parent_reactive, ScopeId parent_prog, bool& suspended);
  void DisableNamedBlock(const ir::SimDesign& design, ProcessId caller_pid,
                         std::string_view target_block);
  void CancelAllProcessWaits(ProcessId pid);
  void DrainSemaphoreWaiters(SemaphoreSlot& sem);
  void DrainAllSemaphores();
  void WakeNextMailboxGetter(MailboxSlot& mb);
  void WakeNextMailboxPutter(MailboxSlot& mb);
  void ExecWaitOrderStmt(const ir::SimDesign& design, const StateBuffer& state, ProcessId pid,
                         const ir::WaitOrderIrStmt& node, SourceLoc loc, uint64_t now,
                         bool& suspended);
  void SeedTopLevelProcessRngs();
  void SeedNewObjectRng(ObjectId oid);
  [[nodiscard]] uint64_t& ActivePrngState(ProcessId pid);
  [[nodiscard]] uint64_t& ObjectRngState(ObjectId oid);
  void ProcessSrandom(ProcessId target, int64_t seed);
  [[nodiscard]] std::string ProcessGetRandstate(ProcessId target);
  void ProcessSetRandstate(ProcessId target, std::string_view state_str);
  void ObjectSrandom(ObjectId target, int64_t seed);
  [[nodiscard]] std::string ObjectGetRandstate(ObjectId target);
  void ObjectSetRandstate(ObjectId target, std::string_view state_str);
  [[nodiscard]] uint32_t NextProcessSolveSeed(ProcessId pid);
  [[nodiscard]] uint32_t NextObjectSolveSeed(ObjectId oid);
  [[nodiscard]] std::optional<EvalVal> EvalProcessMethodExpr(const ir::SimDesign& design,
                                                             const StateBuffer& state, uint32_t h,
                                                             const ir::HvlMethodCallIrExpr& mc,
                                                             const std::vector<Logic4>& locals,
                                                             uint64_t now, uint32_t rec_depth);
  [[nodiscard]] std::optional<EvalVal> TryEvalObjectRngMethodExpr(const ir::SimDesign& design,
                                                                  const StateBuffer& state,
                                                                  ObjectId oid,
                                                                  const ir::HvlMethodCallIrExpr& mc,
                                                                  const std::vector<Logic4>& locals,
                                                                  uint64_t now, uint32_t rec_depth);
  [[nodiscard]] bool TryExecObjectRngMethodStmt(const ir::SimDesign& design,
                                                const StateBuffer& state, ObjectId oid,
                                                const ir::HvlMethodCallIrStmt& node,
                                                const std::vector<Logic4>& locals, uint64_t now,
                                                uint32_t rec_depth);
  [[nodiscard]] std::vector<uint32_t>* ResolveRefSharedCells(const RefBinding& rb);
  const std::vector<ir::LocalSlotMeta>* ActiveLocalMetasForProc(const ir::SimDesign& design,
                                                                ProcessId pid) const;
  Status RunProceduralProcess(const ir::SimDesign& design, StateBuffer& state, ProcessId pid,
                              uint64_t now, const std::filesystem::path& work_dir);
  void RecordAssertionEvent(AssertionEvent ev);
  void ExecSvaActionStmt(const ir::SimDesign& design, StateBuffer& state, const ir::IrStmt* stmt,
                         uint64_t now, const std::vector<Logic4>* locals_override = nullptr,
                         const std::string* sampled_display = nullptr);
  static detail::SvaSeqRuntimePtr MakeSvaSeqState(const ir::SvaSeqNode* node,
                                                  std::vector<Logic4> locals);
  static detail::SvaPropRuntimePtr MakeSvaPropState(const ir::SvaPropNode* node,
                                                    std::vector<Logic4> locals);
  detail::SvaSeqStepResult StepSvaSeq(const ir::SimDesign& design, const StateBuffer& st,
                                      const ir::SimConcurrentAssert& a,
                                      detail::SvaSeqRuntimeState& s, uint64_t now);
  void EvaluatePendingSvaTicks(const ir::SimDesign& design, StateBuffer& state, uint64_t now);
  void EvaluatePendingSvaTicksFull(const ir::SimDesign& design, StateBuffer& state, uint64_t now);
  void EvaluateMultiClkSvaTick(const ir::SimDesign& design, StateBuffer& state, uint32_t aid,
                               uint64_t now);
  void ExecSvaMatchCallStmt(const ir::SimDesign& design, StateBuffer& state, const ir::IrStmt* stmt,
                            const std::vector<Logic4>& locals, uint64_t now);
  void FlushPendingSvaMatchCalls(const ir::SimDesign& design, StateBuffer& state, uint64_t now);
  void CheckAsyncSvaAbortsForSignal(const ir::SimDesign& design, StateBuffer& state, SignalId sig,
                                    uint64_t now);
  void FinalizePendingSvaAtEndOfSim(const ir::SimDesign& design, StateBuffer& state, uint64_t now);
  void ExecAssertControlStmt(const ir::SimDesign& design, StateBuffer& state,
                             const ir::AssertControlIrStmt& node, const std::vector<Logic4>& locals,
                             uint64_t now);
  void ExecExpectStmt(const ir::SimDesign& design, StateBuffer& state, ProcessId pid,
                      const ir::IrStmt* cur_stmt, const ir::ExpectIrStmt& node, uint64_t now,
                      bool& suspended);
  void ResumeExpectWaiter(ProcessId pid, const ir::IrStmt* action_stmt);
  [[nodiscard]] SvaControlState GetImmAssertControl(const ir::AssertIrStmt& as,
                                                    const std::string& resolved_label) const;
  AssertionStats& EnsureAssertionStats(std::string_view label, std::string_view kind,
                                       bool is_concurrent);
  void RecordSampledClockEdge(SignalId sig, const Logic4& old_val, const Logic4& new_val);
  void CommitPendingSampledClockHistory(const ir::SimDesign& design, uint64_t now);
  EvalVal EvalSampledValueFunc(const ir::SimDesign& design, const StateBuffer& state,
                               const ir::SysFuncIrExpr& node, const std::vector<Logic4>& locals,
                               uint64_t now, uint32_t rec_depth);
  void InitProgramAndSvaRuntime(const ir::SimDesign& design);
  void FlushDeferredAssertionsForProcess(ProcessId pid);
  void ExecImmediateOrDeferredAssert(const ir::SimDesign& design, StateBuffer& state, ProcessId pid,
                                     const ir::IrStmt* cur_stmt, const ir::AssertIrStmt& node,
                                     uint64_t now);
  void FlushObservedDeferredAsserts(const ir::SimDesign& design, StateBuffer& state, uint64_t now);
  void FlushFinalDeferredAsserts(const ir::SimDesign& design, StateBuffer& state, uint64_t now);
  void HandleMonitorStmt(const ir::DisplayIrStmt& node, ProcessId pid);
  void FlushMonitorPostponed(const ir::SimDesign& design, const StateBuffer& state, uint64_t now);
  void ExecProgramExit(const ir::SimDesign& design, ProcessId pid);
  void CheckProgramAutoExit(const ir::SimDesign& design, ProcessId finished_pid);
  bool PollCondWaiters(const ir::SimDesign& design, const StateBuffer& state, uint64_t now);
  Result<bool> StepReactiveRegionSet(const ir::SimDesign& design, StateBuffer& state, uint64_t now,
                                     const std::filesystem::path& work_dir,
                                     const RunSliceOpts& slice, uint64_t& deltas_this_slice,
                                     bool& paused_by_step);
  void FinishTaskCallFrame(const ir::SimDesign& design, StateBuffer& state, ProcRuntime& pr,
                           uint64_t now, ProcessId pid);
  Status ExecHvlMethodStmt(const ir::SimDesign& design, StateBuffer& state, ProcessId pid,
                           const ir::IrStmt* cur_stmt, const ir::HvlMethodCallIrStmt& node,
                           uint64_t now, bool& suspended);
  void ExecSyncHvlMethodStmt(const ir::SimDesign& design, const StateBuffer& state,
                             const ir::HvlMethodCallIrStmt& node, std::vector<Logic4>& locals,
                             uint64_t now, uint32_t rec_depth);

  // Runtime safety watchdogs, resource caps, and output flushing (`kernel_safety.cpp`).
  // IEEE 1800-2023 §6.6.7 / §20.5 / §20.8 / §20.15 RNM runtime (`kernel_rnm.cpp`).
  void CoerceAssignRhs(const ir::SimDesign& design, const ir::IrLvalue& lv, EvalVal& rhs) const;
  EvalVal EvalRnmSysFunc(const ir::SimDesign& design, const StateBuffer& state,
                         const ir::SysFuncIrExpr& node, const std::vector<Logic4>& locals,
                         uint64_t now, uint32_t rec_depth);
  Logic4 ResolveUserNettype(const ir::SimDesign& design, StateBuffer& state, const ir::SimNet& net,
                            const std::vector<Logic4>& driver_vals, uint64_t now);
  static std::string FormatRealDisplay(double val, char spec, bool has_width, uint32_t field_width,
                                       bool has_prec, uint32_t prec);
  bool recording_cond_cov_ = false;
  void RecordConditionDecision(const ir::SimDesign& design, const StateBuffer& state,
                               const ir::IrExpr* cond_expr, bool decision_true,
                               const std::vector<Logic4>& locals, uint64_t now, uint32_t rec_depth);
  [[nodiscard]] bool CheckExternalStop() noexcept;
  [[nodiscard]] bool CheckLoopBudget(uint64_t& iter_count, SourceLoc loc = SourceLoc::Unknown());
  [[nodiscard]] uint32_t ActiveTaskCallDepth(ProcessId pid) const noexcept;
  [[nodiscard]] bool CheckRecursionDepth(std::string_view sub_name,
                                         SourceLoc loc = SourceLoc::Unknown());
  [[nodiscard]] bool CheckHeapBudget(uint64_t extra_bytes, SourceLoc loc = SourceLoc::Unknown());
  void ReportHeapLimitIfExceeded(SourceLoc loc = SourceLoc::Unknown());
  void FlushAndCloseOutputs() noexcept;

  // Automatic mark-and-sweep HVL heap garbage collection (`hvl_gc.cpp`).
  HvlGcStats CollectGarbageNow();
  void MaybeRunAutoGc();

  // Extended checkpoint codec (`checkpoint_hvl.cpp`).
  void WriteExtendedCheckpointSection(void* writer_ptr, const void* stbl_ptr) const;
  [[nodiscard]] Status ReadExtendedCheckpointSection(void* reader_ptr, const void* stbl_ptr);

  // IEEE 1800-2023 X-Optimism & X-Propagation Engine (`kernel_xprop.cpp`).
  void InitXPropRuntime(const ir::SimDesign& design);
  [[nodiscard]] bool IsXPropEnabled(ProcessId pid) const noexcept;
  [[nodiscard]] XPropMode ActiveXPropMode(ProcessId pid) const noexcept;
  [[nodiscard]] bool IsXPropClockEnabled(ProcessId pid) const noexcept;
  [[nodiscard]] std::optional<Logic4> ReadXPropOverlaySig(SignalId sig) const;
  [[nodiscard]] std::optional<Logic4> ReadXPropOverlayArr(ArrayId arr, uint32_t linear_idx) const;
  void RecordXPropOverlaySigWrite(const ir::SimDesign& design, const StateBuffer& state,
                                  SignalId sig, const Logic4& val, std::optional<int64_t> slice_lsb,
                                  uint32_t slice_width, bool non_blocking);
  void RecordXPropOverlayArrWrite(const ir::SimDesign& design, const StateBuffer& state,
                                  ArrayId arr, uint32_t linear_idx, const Logic4& val,
                                  std::optional<int64_t> slice_lsb, uint32_t slice_width,
                                  bool non_blocking);
  void RecordXPropOverlayLocalWrite(uint32_t slot, uint32_t width, std::optional<int64_t> slice_lsb,
                                    uint32_t slice_width);
  void WarnTwoStateXLoss(const ir::SimDesign& design, std::string_view target_name,
                         std::optional<SignalId> sig, std::optional<ArrayId> arr,
                         const Logic4& raw_val, uint64_t now);
  void CheckIfQualifierViolations(const ir::SimDesign& design, const StateBuffer& state,
                                  const ir::IrStmt* cur_stmt, const ir::IfIrStmt& node,
                                  const std::vector<Logic4>& locals, uint64_t now);
  void CheckCaseQualifierViolations(const ir::SimDesign& design, const StateBuffer& state,
                                    const ir::IrStmt* cur_stmt, const ir::CaseIrStmt& node,
                                    const std::vector<Logic4>& locals, uint64_t now);
  bool TryExecXPropIf(const ir::SimDesign& design, StateBuffer& state, ProcessId pid,
                      const ir::IrStmt* cur_stmt, const ir::IfIrStmt& node, const Logic4& cond_val,
                      std::vector<Logic4>& locals, uint64_t now);
  bool TryExecXPropCase(const ir::SimDesign& design, StateBuffer& state, ProcessId pid,
                        const ir::IrStmt* cur_stmt, const ir::CaseIrStmt& node,
                        std::vector<Logic4>& locals, uint64_t now);
  bool TryExecXPropLoop(const ir::SimDesign& design, StateBuffer& state, ProcessId pid,
                        const ir::IrStmt* body, const std::vector<ir::IrStmtPtr>* step,
                        SourceLoc loc, std::string_view kind, std::string_view cond_text,
                        const Logic4& cond_val, std::vector<Logic4>& locals, uint64_t now);
  bool TryExecXPropAmbiguousEdge(const ir::SimDesign& design, StateBuffer& state, ProcessId pid,
                                 const ir::IrStmt* body, std::vector<Logic4>& locals, uint64_t now);
  void ApplyXPropUnknownSliceWrite(const ir::SimDesign& design, StateBuffer& state, SignalId sig,
                                   const Logic4& idx_val, const Logic4& rhs, uint32_t slice_width,
                                   bool non_blocking, ProcessId driver);
  void ApplyXPropUnknownLocalSliceWrite(const ir::LocalLval& lv, const Logic4& idx_val,
                                        const Logic4& rhs, uint32_t slice_width,
                                        std::vector<Logic4>& locals);
  void ApplyXPropUnknownArrayWrite(const ir::SimDesign& design, StateBuffer& state,
                                   const ir::ArrayLval& target, const Logic4& rhs,
                                   std::optional<int64_t> slice_lsb, uint32_t slice_width,
                                   const std::optional<Logic4>& unknown_slice_idx,
                                   const std::vector<Logic4>& locals, uint64_t now,
                                   bool non_blocking, ProcessId driver);
  void EvalXPropSpeculativeStmt(const ir::SimDesign& design, StateBuffer& state, ProcessId pid,
                                const ir::IrStmt* stmt, std::vector<Logic4>& locals, uint64_t now,
                                uint64_t& loop_iters);
  void MergeXPropOverlaysAndCommit(const ir::SimDesign& design, StateBuffer& state, ProcessId pid,
                                   XPropMode mode, const std::vector<XPropOverlay>& arm_ovs,
                                   const std::vector<std::vector<Logic4>>& arm_locals,
                                   std::vector<Logic4>& target_locals, uint64_t now);

  // IEEE 1800-2023 §29-§31 GLS Timing, UDP, SDF & Waiver Engine (`kernel_gls_timing.cpp`).
  std::unique_ptr<GlsTimingEngine> gls_timing;
  bool in_gls_commit_ = false;
  void InitGlsTiming(const ir::SimDesign& design);
  GlsTimingEngine& EnsureGlsTimingEngine(const ir::SimDesign& design);
  [[nodiscard]] bool InterceptGlsWrite(const ir::SimDesign& design, StateBuffer& state,
                                       SignalId sig, const Logic4& new_val, ProcessId driver);
  [[nodiscard]] Result<bool> CommitOrInterceptGls(const ir::SimDesign& design, StateBuffer& state,
                                                  SignalId sig, const Logic4& val, Logic4& prev,
                                                  Logic4& cur, ProcessId driver) {
    if (gls_timing != nullptr && !in_gls_commit_ &&
        InterceptGlsWrite(design, state, sig, val, driver)) {
      return false;
    }
    return state.DepositWithChange(sig, val, prev, cur);
  }
  void NotifyGlsSignalChanged(SignalId sig, const Logic4& old_val, const Logic4& new_val,
                              ProcessId driver);
  void FlushGlsEventsAtTime(const ir::SimDesign& design, StateBuffer& state, uint64_t now);
  void ExecSdfAnnotate(const ir::SimDesign& design, StateBuffer& state,
                       const ir::TimeSysTaskIrStmt& stmt, const std::vector<Logic4>& locals,
                       uint64_t now);

  // IEEE 1800-2023 §6.6 / §10.11 / §28 Gate/Switch/Strength/Trireg/Alias Engine.
  std::unique_ptr<GateSwitchEngine> gate_switch;
  bool in_gate_switch_commit_ = false;
  void InitGateSwitch(const ir::SimDesign& design);
  GateSwitchEngine& EnsureGateSwitchEngine(const ir::SimDesign& design);
  void InitGateSwitchAtZero(StateBuffer& state);
  void OnGateSwitchNetDriverWrite(StateBuffer& state, NetId net_id, DriverId drv_id,
                                  const Logic4& slice_val, ProcessId driver, uint64_t now);
  [[nodiscard]] bool InterceptGateSwitchDirectWrite(StateBuffer& state, SignalId sig,
                                                    const Logic4& new_val, ProcessId driver,
                                                    uint64_t now);
  void NotifyGateSwitchSignalChanged(StateBuffer& state, SignalId sig, uint64_t now);
  void FlushGateSwitchEventsAtTime(StateBuffer& state, uint64_t now);

  // Waveform dump control (`$dumpfile`/`$dumpvars`/`$dumpoff`/`$dumpon`/`$dumplimit`/`$dumpflush`),
  // transaction streams, hung-process introspection, and low-overhead profiler
  // (`kernel_profiler_debug.cpp`).
  struct ProcProfileCounter {
    uint64_t call_count = 0;
    uint64_t total_ns = 0;
    uint64_t max_ns = 0;
  };
  struct ConstraintProfileCounter {
    uint64_t call_count = 0;
    uint64_t sat_count = 0;
    uint64_t unsat_count = 0;
    uint64_t total_ns = 0;
    uint64_t max_ns = 0;
  };
  bool profiler_enabled = false;
  std::optional<std::filesystem::path> profile_json_path;
  std::vector<ProcProfileCounter> proc_profile;
  std::unordered_map<std::string, ConstraintProfileCounter> constraint_profile;
  std::vector<uint64_t> class_alloc_counts;
  std::filesystem::path pending_dumpfile_path;
  std::vector<VcdDumpRule> dump_rules;
  uint64_t pending_dump_limit_bytes = 0;
  bool dump_rules_configured = false;
  uint64_t next_tr_id = 1;

  void InitProfiler(const ir::SimDesign& design, const RunOptions& opts);
  void RecordProcessProfile(ProcessId pid, uint64_t elapsed_ns) noexcept;
  void RecordConstraintProfile(std::string_view class_name, bool sat, uint64_t elapsed_ns);
  void RecordClassAlloc(ClassId cid) noexcept;
  void FlushProfilerOutputIfConfigured() const;
  void ExecDumpControlStmt(const ir::SimDesign& design, const StateBuffer& state,
                           const ir::DumpControlIrStmt& stmt, const std::vector<Logic4>& locals,
                           uint64_t now);
  EvalVal EvalTrBeginSysFunc(const ir::SimDesign& design, const StateBuffer& state,
                             const ir::SysFuncIrExpr& node, const std::vector<Logic4>& locals,
                             uint64_t now, uint32_t rec_depth);
  uint64_t BeginTransactionImpl(uint64_t now, std::string stream, std::string label,
                                uint64_t parent_id,
                                std::vector<std::pair<std::string, std::string>> attrs);
  void EndTransactionImpl(uint64_t now, uint64_t tr_id, std::string status);
};

}  // namespace svpp::sim
