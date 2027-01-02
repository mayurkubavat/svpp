// =============================================================================
// svpp/sim/kernel.hpp — IEEE 1800-2023 §4.4 Stratified Event-Driven Kernel
// =============================================================================

/// @file kernel.hpp
/// @brief IEEE 1800-2023 §4.4 stratified event-driven simulation kernel
///        (`svpp::sim::Kernel`), run configuration (`svpp::sim::RunOptions`),
///        observation hooks (`svpp::sim::PhaseHook`), DPI/UVM-HDL ports, and
///        simulation result types.
///
/// `Kernel` executes an immutable `svpp::ir::SimDesign` over a planar 4-state
/// `StateBuffer` following the IEEE 1800-2023 §4.4 scheduling regions:
/// 1. **Active Region:** procedural processes, blocking assignments, `$display`,
///    continuous assigns, tri-state gates (evaluated in parallel via the worker
///    pool with per-partition write logs when `BackendKind::kCpuParallel` is
///    selected), and multi-driver `SimNet` resolution.
/// 2. **Inactive Region:** `#0` delayed resumptions.
/// 3. **NBA Region:** non-blocking (`<=`) commits that wake sensitive processes
///    back into Active for delta-cycle convergence.
/// 4. **Postponed Region:** `$strobe`, VCD updates, and `PhaseHook` callbacks.
///
/// Determinism invariant: `BackendKind::kCpuScalar` and
/// `BackendKind::kCpuParallel` always produce bit-identical stdout, final
/// `StateBuffer`, and `end_time`.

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
#include <unordered_map>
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

namespace svpp::cache {
class CasStore;
}  // namespace svpp::cache

namespace svpp::sim {

/// @brief Telemetry for derived execution artifact caching.
struct DerivedExecCacheStats {
  bool enabled = false;              ///< True when a derived execution cache store was active.
  bool hit = false;                  ///< True when derived tables were hydrated from cache.
  bool saved = false;                ///< True when a cold build was persisted to cache.
  uint64_t lookup_us = 0;            ///< Microseconds spent computing key and looking up cache.
  uint64_t build_or_hydrate_us = 0;  ///< Microseconds spent building cold or hydrating warm.
};

/// @brief Telemetry snapshot of clocking skew history and SVA sampled-value history allocation.
struct RuntimeHistoryStats {
  bool track_clocking_history = false;          ///< True when any positive input skew is tracked.
  size_t tracked_clocking_signals = 0;          ///< Number of skewed signals tracked sparsely.
  size_t total_clocking_history_entries = 0;    ///< Sum of retained skew history entries.
  size_t max_clocking_history_entries = 0;      ///< Max retained entries for any skewed signal.
  bool needs_preponed_signals = false;          ///< True when Preponed signal capture is enabled.
  bool needs_preponed_arrays = false;           ///< True when Preponed array capture is enabled.
  size_t preponed_array_count = 0;              ///< Number of arrays copied into `preponed_state`.
  bool needs_sampled_history = false;           ///< True when `$past`/`$rose`/etc. need history.
  bool sva_initial_snapshot_allocated = false;  ///< True if `t = 0` SVA fallback snapshot exists.
  size_t sva_initial_snapshot_signals = 0;      ///< Sparse signal count in `t = 0` snapshot.
  size_t sva_initial_snapshot_arrays = 0;       ///< Sparse array count in `t = 0` snapshot.
  bool sva_initial_snapshot_full_fallback = false;  ///< True if `t = 0` used full `StateBuffer`.
  size_t sva_tracked_history_clocks = 0;            ///< Clocks configured for SVA history capture.
  size_t sva_history_total_snapshots = 0;           ///< Total retained snapshots across all clocks.
  size_t sva_history_max_signals = 0;          ///< Max sparse signals in any retained snapshot.
  size_t sva_history_max_arrays = 0;           ///< Max sparse arrays in any retained snapshot.
  bool sva_history_any_full_fallback = false;  ///< True if any retained snapshot used fallback.
  size_t dynamic_waiter_entries = 0;  ///< Total queued entries across all `dynamic_waiters` lists.
  size_t static_edge_waiter_entries =
      0;  ///< Total registered entries across all `static_edge_fanout_` lists.
  size_t expr_event_always_poll_entries =
      0;  ///< Total entries currently tracked in `expr_event_waiters_always_poll_`.
  size_t obj_field_event_waiter_entries =
      0;  ///< Total entries currently tracked in push-based `expr_waiters_by_obj_field_` buckets.
};

/// @brief Complete copyable simulation state snapshot supporting speculative rollback.
///
/// Captures packed RTL `StateBuffer`, dynamic HVL/OOP `HvlHeap`, string signals,
/// multi-driver net slots, solver PRNG/`randc` state, and functional coverage
/// hit counts.
struct KernelSnapshot {
  uint64_t time = 0;                        ///< Simulation timestamp of the snapshot.
  StateBuffer state;                        ///< Copy of all 4-state RTL signals and arrays.
  HvlHeap hvl_heap;                         ///< Copy of dynamic HVL objects and containers.
  std::vector<std::string> string_signals;  ///< Copy of string-typed signal values.
  std::unordered_map<uint64_t, std::string>
      local_string_pool;  ///< Copy of interned local string pool paired with `hvl_heap`.
  uint64_t next_local_str_id =
      1;  ///< Next local string pool ID counter paired with `local_string_pool`.
  std::vector<std::vector<Logic4>> net_drivers;  ///< Copy of per-net multi-driver values.
  std::shared_ptr<const SolverSnapshotData>
      solver_snapshot;  ///< Opaque constraint solver snapshot.
  std::shared_ptr<const CoverageSnapshotData>
      coverage_snapshot;           ///< Opaque functional coverage snapshot.
  StateBuffer preponed_state;      ///< Copy of Preponed-region state for `$sampled()` integrity.
  bool preponed_captured = false;  ///< True if `preponed_state` was captured for `time`.
};

/// @brief Execution backend selection for `Kernel`.
enum class BackendKind : uint8_t {
  kCpuScalar,    ///< Single-threaded deterministic scalar execution.
  kCpuParallel,  ///< Multi-threaded deterministic wave-parallel CPU execution.
};

/// @brief X-propagation evaluation mode (standard IEEE 1800-2023 vs `tmerge` vs `xmerge`).
enum class XPropMode : uint8_t {
  kOff = 0,  ///< Standard IEEE 1800-2023 X-optimism semantics.
  kTMerge,   ///< Value-preserving merge across ambiguous `if`/`case` branches.
  kXMerge,   ///< Pessimistic all-`X` merge across ambiguous `if`/`case` branches.
};

/// @brief Returns the canonical lowercase token name of an `XPropMode`.
/// @param mode X-propagation mode enumerator.
/// @return Canonical token (`"off"`, `"tmerge"`, or `"xmerge"`).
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

/// @brief Parses a textual X-propagation mode flag into `XPropMode`.
/// @param s Mode string (`"off"`, `"ieee"`, `"none"`, `"tmerge"`, `"xmerge"`, case-insensitive for
///          canonical tokens).
/// @return Parsed `XPropMode`, or `std::nullopt` if unrecognized.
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

/// @brief Configuration options controlling runtime X-propagation merging and scope filtering.
struct XPropOptions {
  XPropMode mode = XPropMode::kOff;  ///< Selected X-propagation mode.
  bool clock_edges = true;      ///< Merge ambiguous clock/reset edge transitions (`0->x`, `x->1`).
  bool warn_two_state = false;  ///< Warn and count 4-state `X`/`Z` to 2-state truncations.
  std::vector<std::string> scopes;   ///< Include instance path globs (empty = all non-excluded).
  std::vector<std::string> modules;  ///< Include module name globs (empty = all non-excluded).
  std::vector<std::string> exclude;  ///< Exclude instance path or module name globs.
};

/// @brief Deterministic `t = 0` initialization mode for uninitialized 4-state registers.
enum class InitRegMode : uint8_t {
  kNone = 0,  ///< Standard IEEE 1800-2023 `X` initialization (no override).
  kZero,      ///< Replace uninitialized 4-state register `X` bits with known `0`.
  kOne,       ///< Replace uninitialized 4-state register `X` bits with known `1`.
  kRandom,    ///< Replace uninitialized 4-state register `X` bits via path-hashed SplitMix64 PRNG.
};

/// @brief Returns the canonical lowercase token name of an `InitRegMode`.
/// @param mode Register initialization mode enumerator.
/// @return Canonical token (`"none"`, `"0"`, `"1"`, or `"random"`).
[[nodiscard]] constexpr std::string_view InitRegModeName(InitRegMode mode) noexcept {
  switch (mode) {
    case InitRegMode::kNone:
      return "none";
    case InitRegMode::kZero:
      return "0";
    case InitRegMode::kOne:
      return "1";
    case InitRegMode::kRandom:
      return "random";
  }
  return "none";
}

/// @brief Parses a textual register initialization mode token into `InitRegMode`.
/// @param s Mode string (`"0"`, `"1"`, `"random"`, `"x"`, `"none"`, `"noinit"`).
/// @param allow_none When true, accepts `"none"`/`"noinit"`/`"off"`/`"x"`; when false, only `"0"`,
///                   `"1"`, or `"random"`.
/// @return Parsed `InitRegMode`, or `std::nullopt` if unrecognized.
[[nodiscard]] inline std::optional<InitRegMode> ParseInitRegMode(std::string_view s,
                                                                 bool allow_none = true) noexcept {
  if (s == "0" || s == "zero" || s == "ZERO") {
    return InitRegMode::kZero;
  }
  if (s == "1" || s == "one" || s == "ONE") {
    return InitRegMode::kOne;
  }
  if (s == "random" || s == "RANDOM") {
    return InitRegMode::kRandom;
  }
  if (allow_none && (s == "none" || s == "NONE" || s == "noinit" || s == "NOINIT" || s == "off" ||
                     s == "OFF" || s == "x" || s == "X")) {
    return InitRegMode::kNone;
  }
  return std::nullopt;
}

/// @brief Scope-matching domain for a line-based `--initreg-config` rule.
enum class InitRegRuleKind : uint8_t {
  kInstance = 0,  ///< Hierarchical instance path prefix or glob (`instance <pat> <mode>`).
  kModule,        ///< Enclosing scope definition module name (`module <name> <mode>`).
  kTree,          ///< Recursive hierarchical subtree match (`tree <hier_path> <mode>`).
  kModuleTree,    ///< Recursive module-name subtree match (`modtree <module> <mode>`).
};

/// @brief Single scope-filtering rule governing deterministic 4-state register initialization.
struct InitRegRule {
  InitRegRuleKind kind = InitRegRuleKind::kInstance;  ///< Scope matching domain.
  std::string pattern;                                ///< Instance path, glob, or module name.
  InitRegMode mode = InitRegMode::kNone;              ///< Effective mode when rule matches.
  uint32_t max_depth = 0;  ///< Hierarchy depth limit for `kTree` (`0` = unlimited, `1` = root only).
  uint32_t line = 0;       ///< 1-based source line number in config.
};

/// @brief Configuration for deterministic path-hashed 4-state register initialization at `t = 0`.
struct InitRegConfig {
  /// @brief Default register initialization mode (`kNone` preserves IEEE 1800 `X` init).
  InitRegMode mode = InitRegMode::kNone;
  /// @brief True when `mode` was explicitly configured (taking precedence over `+initreg+<mode>`).
  bool mode_explicit = false;
  /// @brief Deterministic 64-bit seed mixed with each signal's FNV-1a hashed hierarchical path.
  uint64_t seed = 1u;
  /// @brief True when `seed` was explicitly configured (taking precedence over `+initreg+seed+N`).
  bool seed_explicit = false;
  /// @brief True when a numeric `+vcs+initreg+<seed>` supplied the seed and implies `kRandom`
  ///        only when no explicit mode and no config file/rules are configured.
  bool implicit_random_from_seed = false;
  /// @brief Optional path to a line-based scope configuration file (`--initreg-config`).
  std::optional<std::filesystem::path> config_path;
  /// @brief Ordered scope-filtering rules evaluated after file rules (last matching rule wins).
  std::vector<InitRegRule> rules;

  /// @brief Returns true if any initialization mode, config file, or scope rule is configured.
  /// @return True when register initialization may be active.
  [[nodiscard]] bool Active() const noexcept {
    return mode != InitRegMode::kNone || implicit_random_from_seed || config_path.has_value() ||
           !rules.empty();
  }
};

/// @brief Parses a line-based `--initreg-config` text document into an `InitRegConfig`.
/// @param text Raw configuration file text.
/// @param virtual_name Display path used in syntax error diagnostics.
/// @return Parsed `InitRegConfig`, or `ErrorCode::kInvalidOption` on malformed syntax.
[[nodiscard]] Result<InitRegConfig> ParseInitRegConfigString(
    std::string_view text, std::string_view virtual_name = "<initreg-config>");

/// @brief Loads and parses a line-based `--initreg-config` file from disk.
/// @param path Filesystem path to the register initialization configuration file.
/// @return Parsed `InitRegConfig`, or `ErrorCode::kIo`/`ErrorCode::kInvalidOption` on failure.
[[nodiscard]] Result<InitRegConfig> ParseInitRegConfigFile(const std::filesystem::path& path);

/// @brief Default automatic HVL garbage-collection allocation threshold.
inline constexpr uint32_t kDefaultHvlGcThreshold = 8192u;

/// @brief Complete runtime configuration bundle for instantiating and running a `Kernel`.
struct RunOptions {
  BackendKind backend =
      BackendKind::kCpuScalar;             ///< Execution backend (`kCpuScalar` or `kCpuParallel`).
  uint32_t threads = 4;                    ///< Worker thread count when `backend == kCpuParallel`.
  std::optional<uint64_t> max_time;        ///< Optional simulation time limit in ticks.
  bool strict_time_limit = false;          ///< Enforce hard stop immediately at `max_time`.
  uint64_t max_deltas_per_time = 100'000;  ///< Delta-cycle watchdog limit per timestamp.
  uint64_t max_loop_iters = 10'000'000;    ///< Procedural loop watchdog (`0` = unlimited).
  uint32_t max_recursion_depth = 256;      ///< Function/task call-stack cap (`0` = unlimited).
  uint64_t max_mem_mb = 0;                 ///< `HvlHeap` cap in MiB (`0` = unlimited).
  std::optional<uint64_t>
      max_mem_bytes_override;                    ///< Optional exact byte cap (for tests/embedders).
  const std::atomic<bool>* stop_flag = nullptr;  ///< Optional async-signal-safe external stop flag.
  std::optional<std::filesystem::path> vcd_path;  ///< Optional default VCD output file path.
  std::filesystem::path work_dir =
      std::filesystem::current_path();  ///< Working directory for relative SV file I/O.
  std::vector<std::string> plusargs;    ///< CLI `+ARG` values (stored without leading `'+'`).
  /// Optional full CLI `argv` exposed via `uvm_dpi_get_next_arg_c` (falls back to `plusargs` when
  /// empty).
  std::vector<std::string> raw_argv;
  bool interactive_stop = false;  ///< Pause `$stop` as `StopReason::kDebugStop` instead of exit.
  uint64_t prng_seed = 1;         ///< Deterministic kernel PRNG seed.
  /// @brief Allow simulated `$fopen` and `$readmemh`/`$readmemb`. Does not restrict compiler
  ///        includes or host I/O.
  bool allow_sv_file_io = true;
  bool enable_hvl_gc = true;  ///< Enable automatic mark-and-sweep HVL heap GC.
  uint32_t hvl_gc_threshold =
      kDefaultHvlGcThreshold;  ///< Trigger GC after N allocations (`0` = manual only).
  XPropOptions xprop;          ///< Runtime X-propagation configuration.
  InitRegConfig initreg;       ///< Deterministic `t = 0` 4-state register initialization config.
  GlsTimingOptions gls;        ///< Gate-level timing, SDF, and waiver configuration.
  ProfileOptions profile;      ///< Profiler configuration (also via `+svpp_profile`).
  /// @brief Optional live output callback invoked on every `$display`, `$write`, `$strobe`,
  ///        `$monitor`, UVM, SVA, or runtime diagnostic chunk emitted to simulation stdout.
  std::function<void(std::string_view)> stdout_sink;
  /// @brief Optional flush hook invoked on `$fflush` (stdout/all), before native DPI-C calls,
  ///        and when simulation outputs are flushed at completion.
  std::function<void()> stdout_flush_sink;
  /// @brief Accumulate simulation stdout in `RunResult::stdout_text` (default: `true`).
  ///        Set to `false` alongside `stdout_sink` to stream logs with bounded memory overhead.
  bool capture_stdout = true;
  /// @brief Maximum unpacked array elements emitted per array in WaveDb/VCD/FST (`0` = unlimited).
  uint32_t wave_max_array_elems = 65536u;
  /// @brief Maximum retained non-fail `AssertionEvent` log entries (`0` = unlimited; aggregate
  ///        assertion counters and failure events are always preserved).
  uint64_t max_nonfail_assertion_events = 65536u;
  /// @brief Maximum serialized binary checkpoint payload size in bytes (`0` = unlimited; default
  ///        4 GiB).
  uint64_t max_checkpoint_bytes = 4ull * 1024ull * 1024ull * 1024ull;
  /// @brief Optional disk cache root directory for derived execution artifacts
  ///        (`PartitionPlan`, compiled `TemplateBytecodeRuntime`, and certified SVA Fast4 tables).
  ///        Ignored when @ref derived_cache_store is non-null.
  std::optional<std::filesystem::path> derived_cache_dir;
  /// @brief Optional caller-owned `svpp::cache::CasStore` for derived execution artifacts
  ///        (takes precedence over @ref derived_cache_dir; must outlive `Kernel` construction).
  const svpp::cache::CasStore* derived_cache_store = nullptr;
  /// @brief Optional precomputed 64-character hexadecimal BLAKE3 digest of the elaborated
  ///        `SimDesign` payload (avoids re-serializing the design during derived cache lookup).
  std::optional<std::string> derived_design_digest_hex;
};

/// @brief Convenience alias for `RunOptions`.
using SimOptions = RunOptions;

/// @brief Runtime `if`/`else`/`case` branch decision recorded for causal cone and X-origin
///        provenance.
struct BranchDecision {
  uint64_t time = 0;                         ///< Simulation timestamp of the decision.
  uint32_t delta = 0;                        ///< Delta-cycle index within `time`.
  ProcessId process = ProcessId::Invalid();  ///< Executing process identifier.
  SourceLoc loc = SourceLoc::Unknown();      ///< Source location of the branch statement.
  std::string kind;           ///< Branch construct kind (`"if"`, `"case"`, `"casex"`, `"casez"`).
  std::string condition;      ///< Source expression text (e.g. `"!rst_n"`).
  std::string evaluated;      ///< Runtime evaluated value (e.g. `"1'b0"`).
  bool taken = false;         ///< True if `then` arm or a matched `case` arm was taken.
  bool xprop_merged = false;  ///< True if X-prop merged multiple paths at this branch.
  int32_t arm_index =
      -1;  ///< `0`=then/`1`=else for `if`; matched arm index (`-1`=default) for `case`.
};

/// @brief Outcome of an IEEE 1800-2023 immediate or concurrent SVA assertion evaluation.
enum class AssertionOutcome : uint8_t {
  kPass,      ///< Assertion succeeded non-vacuously.
  kFail,      ///< Assertion failed.
  kVacuous,   ///< Assertion passed vacuously.
  kCover,     ///< Cover property or cover sequence matched.
  kDisabled,  ///< Assertion evaluation was disabled via `disable iff` or `$assertoff`.
};

/// @brief Structured assertion event emitted to `PhaseHook`, `RunResult`, and diagnostic consumers.
struct AssertionEvent {
  uint64_t time = 0;                   ///< Simulation timestamp of the assertion event.
  uint32_t cycle = 0;                  ///< Clocking cycle counter for concurrent assertions.
  ScopeId scope = ScopeId::Invalid();  ///< Enclosing instance scope of the assertion, if known.
  std::string label;                   ///< Assertion label or synthesized name.
  std::string kind;  ///< Assertion directive kind (`"assert"`, `"assume"`, `"cover"`).
  AssertionOutcome outcome = AssertionOutcome::kPass;  ///< Evaluation outcome.
  bool is_concurrent = false;    ///< True for concurrent SVA; false for immediate assertions.
  bool has_fail_action = false;  ///< True when an explicit `else` fail action block is present.
  SourceLoc loc = SourceLoc::Unknown();  ///< Source location of the assertion.
  std::string message;                   ///< Formatted diagnostic or action-block message.
};

/// @brief Optional observation and co-simulation hook interface attached to `Kernel`.
///
/// Implemented by waveform recorders, VPI adapters, and co-simulation bridges to
/// observe value changes, array writes, branch decisions, assertions, coverage,
/// power events, dump control, transactions, and postponed-region snapshots.
class PhaseHook {
 public:
  /// @brief Virtual destructor.
  virtual ~PhaseHook() = default;

  /// @brief Called whenever a scalar or vector signal value commits a change.
  /// @param time Current simulation timestamp.
  /// @param delta Current delta-cycle index.
  /// @param sig Changed signal identifier.
  /// @param value Newly committed 4-state value.
  /// @param driver Process identifier responsible for the write (invalid for external writes).
  virtual void OnValueChange(uint64_t time, uint32_t delta, SignalId sig, const Logic4& value,
                             ProcessId driver) {
    (void)time;
    (void)delta;
    (void)sig;
    (void)value;
    (void)driver;
  }

  /// @brief Called whenever an unpacked memory array element commits a change.
  /// @param time Current simulation timestamp.
  /// @param delta Current delta-cycle index.
  /// @param arr Modified array identifier.
  /// @param linear_idx Flattened zero-based element index.
  /// @param value Newly committed 4-state element value.
  /// @param driver Process identifier responsible for the write.
  virtual void OnArrayValueChange(uint64_t time, uint32_t delta, ArrayId arr, uint32_t linear_idx,
                                  const Logic4& value, ProcessId driver) {
    (void)time;
    (void)delta;
    (void)arr;
    (void)linear_idx;
    (void)value;
    (void)driver;
  }

  /// @brief Returns true iff this hook consumes `OnValueChange` or `OnArrayValueChange` callbacks.
  ///
  /// Defaults to `true` for backward compatibility so existing `PhaseHook` subclasses continue
  /// receiving every signal and array change unchanged. Hooks that do not currently observe signal
  /// changes (such as a VPI session with zero active value-change or assertion callbacks, or a
  /// waveform dump manager with no streaming databases) can override this to return `false` so
  /// `Kernel` keeps unchanged-write filtering and narrow fast-commit paths active; forwarding
  /// adapters delegate to their chained hook.
  ///
  /// @return True when `Kernel` must dispatch signal or array value-change notifications to this
  ///         hook.
  [[nodiscard]] virtual bool WantsSignalChanges() const noexcept { return true; }

  /// @brief Returns true if callbacks on this hook may mutate simulator state
  ///        (e.g., via `ExternalDeposit`, `vpi_put_value`, or `cbNBASynch`).
  ///
  /// Defaults to `true` for safety. Pure read-only observers (such as waveform
  /// recorders) may override this to `false` (forwarding to any chained hook)
  /// to keep parallel combinational unchanged-write filtering active.
  ///
  /// @return True when callbacks on this hook may mutate simulator state.
  [[nodiscard]] virtual bool MayMutateState() const noexcept { return true; }

  /// @brief Returns true iff this hook observes exact per-delta combinational wave boundaries.
  ///
  /// Defaults to `true` for backward compatibility so delta-accurate recorders preserve every
  /// intermediate delta cycle. Hooks that only inspect timestamp-level state or have no active
  /// delta-sensitive listeners can override this to return `false` so `Kernel` may absorb acyclic
  /// combinational levels within a single pass; forwarding adapters delegate to their chained hook.
  ///
  /// @return True when `Kernel` must preserve per-delta combinational wave boundaries for this
  ///         hook.
  [[nodiscard]] virtual bool WantsDeltaEvents() const noexcept { return true; }

  /// @brief Returns true iff this hook consumes `OnBranchDecision` callbacks.
  ///
  /// Defaults to `false` so waveform-only hooks avoid branch string formatting
  /// and keep pure RTL processes on the 2-state fastpath. Hooks that record
  /// branch provenance override this to return `true`; forwarding adapters
  /// delegate to their chained hook.
  ///
  /// @return True when `Kernel` should emit `OnBranchDecision` events to this hook.
  [[nodiscard]] virtual bool WantsBranchDecisions() const noexcept { return false; }

  /// @brief Called when an instrumented procedural branch decision is recorded.
  /// @param decision Structured branch decision metadata.
  virtual void OnBranchDecision(const BranchDecision& decision) { (void)decision; }

  /// @brief Returns true iff this hook consumes `OnAssertionEvent` callbacks.
  ///
  /// Defaults to `true` for backward compatibility so existing `PhaseHook` subclasses continue
  /// receiving assertion events unchanged. Hooks that do not consume assertion events can override
  /// this to return `false` so `Kernel` skips `AssertionEvent` construction and dispatch when not
  /// otherwise required; forwarding adapters delegate to their chained hook.
  ///
  /// @return True when `Kernel` should dispatch `OnAssertionEvent` callbacks to this hook.
  [[nodiscard]] virtual bool WantsAssertionEvents() const noexcept { return true; }

  /// @brief Returns true iff this hook consumes vacuous concurrent assertion events
  ///        (`AssertionOutcome::kVacuous`) even when `+svpp_trace_vacuous_asserts` is unset.
  ///
  /// Defaults to `false` so standard simulations incur zero allocation overhead for vacuous
  /// evaluation ticks. VPI adapters override this to return `true` while a
  /// `cbAssertionVacuousSuccess` callback is active; forwarding adapters delegate to their
  /// chained hook.
  ///
  /// @return True when `Kernel` should dispatch vacuous `AssertionEvent` notifications to this
  /// hook.
  [[nodiscard]] virtual bool WantsVacuousAssertionEvents() const noexcept { return false; }

  /// @brief Called when an immediate or concurrent assertion emits an evaluation event.
  /// @param event Structured assertion event.
  virtual void OnAssertionEvent(const AssertionEvent& event) { (void)event; }

  /// @brief Called when a functional coverage sample hits an `illegal_bins` bin.
  /// @param hit Structured illegal-bin hit details.
  virtual void OnIllegalBinHit(const IllegalBinHit& hit) { (void)hit; }

  /// @brief Called when the low-power engine emits a UPF domain event.
  /// @param event Structured power-domain event.
  virtual void OnPowerDomainEvent(const PowerDomainEvent& event) { (void)event; }

  /// @brief Called when the low-power engine records a Power State Table transition.
  /// @param event Structured PST transition event.
  virtual void OnPstTransitionEvent(const PstTransitionEvent& event) { (void)event; }

  /// @brief Called when SystemVerilog executes a `$dump*` waveform control system task.
  /// @param event Structured dump control event.
  virtual void OnDumpControl(const DumpControlEvent& event) { (void)event; }

  /// @brief Called when a waveform transaction stream begins or ends.
  /// @param event Structured transaction event.
  virtual void OnTransactionEvent(const TransactionEvent& event) { (void)event; }

  /// @brief Called once per timestamp in the IEEE 1800 Postponed region after delta convergence.
  /// @param time Current quiescent simulation timestamp.
  /// @param state Read-only reference to the settled `StateBuffer`.
  virtual void OnPostponed(uint64_t time, const StateBuffer& state) {
    (void)time;
    (void)state;
  }
};

/// @brief Assertion control operation applied via `Kernel::ApplyAssertionControl`
///        (IEEE 1800-2023 §20.11 and §39.5.2).
enum class AssertionControlOp : uint8_t {
  kLock,     ///< Locks assertion control state against subsequent control operations.
  kUnlock,   ///< Unlocks assertion control state.
  kEnable,   ///< Enables starting new assertion attempts (`$asserton` / `vpiAssertionEnable`).
  kDisable,  ///< Disables starting new assertion attempts (`$assertoff` / `vpiAssertionDisable`).
  kKill,     ///< Kills all active in-progress attempts (`$assertkill` / `vpiAssertionKill`).
  kReset,    ///< Kills active attempts and restores enabled defaults (`vpiAssertionReset`).
};

/// @brief Per-assertion summary statistics (IEEE 1800-2023 §16.14.8 and §20.11).
struct AssertionStats {
  std::string label;           ///< Assertion label or synthesized identifier.
  std::string kind;            ///< Directive kind (`"assert"`, `"assume"`, `"cover"`, `"expect"`).
  bool is_concurrent = false;  ///< True for concurrent SVA assertions.
  uint64_t attempts = 0;       ///< Total evaluation attempts initiated.
  uint64_t nonvacuous_pass_count = 0;  ///< Total non-vacuous passes.
  uint64_t vacuous_pass_count = 0;     ///< Total vacuous passes.
  uint64_t fail_count = 0;             ///< Total failures.
  uint64_t cover_count = 0;            ///< Total cover hits.
  uint64_t disabled_count = 0;     ///< Total evaluations disabled by `disable iff` / `$assertoff`.
  uint64_t killed_count = 0;       ///< Total active evaluations killed by `$assertkill`.
  uint64_t pass_action_count = 0;  ///< Total pass action-block executions.
  uint64_t fail_action_count = 0;  ///< Total fail action-block executions.
};

/// @brief Summary outcome returned by `Kernel::Run()`, `RunFor()`, `RunUntil()`, and step APIs.
struct RunResult {
  uint64_t end_time = 0;                     ///< Simulation timestamp when execution stopped.
  uint64_t delta_count = 0;                  ///< Total delta cycles executed during the run.
  uint64_t wall_us = 0;                      ///< Elapsed wall-clock duration in microseconds.
  bool finished_by_system_task = false;      ///< True if `$finish` ended the simulation.
  bool hit_time_limit = false;               ///< True if `max_time` or target horizon was reached.
  bool stopped_externally = false;           ///< True if halted via `RequestStop()` / `stop_flag`.
  std::string stdout_text;                   ///< Captured `$display`/`$write`/`$strobe` output.
  uint64_t assertions_passed = 0;            ///< Total non-vacuous assertion passes.
  uint64_t assertions_failed = 0;            ///< Total assertion failures.
  uint64_t assertions_failed_unhandled = 0;  ///< Assertion failures without an explicit `else`.
  uint64_t assertions_vacuous = 0;           ///< Total vacuous assertion passes.
  uint64_t assertions_covered = 0;           ///< Total cover property/sequence hits.
  uint64_t assertions_disabled = 0;          ///< Total disabled assertion evaluations.
  uint64_t assertions_killed = 0;            ///< Total killed assertion evaluations.
  uint64_t error_count = 0;                  ///< Total `$error` severity messages emitted.
  uint64_t fatal_count = 0;                  ///< Total `$fatal` severity messages emitted.
  uint64_t xprop_merges = 0;                 ///< Total X-propagation branch/edge merges performed.
  uint64_t xprop_2state_losses = 0;          ///< Total 4-state X/Z to 2-state truncations observed.
  std::vector<AssertionEvent> assertion_events;  ///< Chronological assertion event log.
  std::vector<AssertionStats> assertion_stats;   ///< Per-assertion aggregated statistics.
  std::vector<IllegalBinHit> illegal_bin_hits;   ///< Recorded functional coverage illegal-bin hits.
  std::vector<PowerDomainEvent> power_events;    ///< Recorded UPF power-domain events.
  std::vector<PstTransitionEvent> pst_transitions;  ///< Recorded UPF PST transition events.
  StopEvent stop_event;  ///< Detailed reason and location of simulation stop.
};

/// @brief Unpacked open-array or fixed-array descriptor marshaled across the `svpp_sim` <->
///        `svpp_dpi` boundary for IEEE 1800-2023 §35.5.6 arguments.
struct DpiOpenArrayData {
  std::vector<Logic4> elements;           ///< Flattened row-major 4-state array elements.
  std::vector<std::string> str_elements;  ///< String elements when `elem_dpi_type == kString`.
  std::vector<std::pair<uint64_t, std::string>>
      struct_strings;                  ///< Embedded strings keyed by `elem_idx*elem_width+lsb`.
  std::vector<ir::ArrayDimInfo> dims;  ///< Unpacked dimension bounds (`left`, `right`, `count`).
  uint32_t elem_width = 32;            ///< Element bit-width.
  bool elem_signed = true;             ///< Element signedness.
  bool elem_four_state = false;        ///< True if elements use 4-state `logic` representation.
  ir::DpiTypeKind elem_dpi_type = ir::DpiTypeKind::kInt32;  ///< DPI-C element type category.
  std::vector<uint64_t> flat_buf;  ///< 8-byte-aligned contiguous C-ABI fixed-array fast buffer.
  size_t flat_byte_size = 0;       ///< Valid C-ABI byte count inside `flat_buf`.
  size_t flat_elem_count = 0;      ///< Total row-major element count encoded in `flat_buf`.
  size_t flat_elem_stride = 0;     ///< Per-element C-ABI byte stride inside `flat_buf`.
  bool has_flat_buf = false;       ///< True when `flat_buf` holds active fixed-array payload.
};

/// @brief Value marshaled across the `svpp_sim` <-> `svpp_dpi` runtime boundary.
///
/// Keeps `svpp_sim` decoupled from dynamic-loader and `svdpi.h` headers while
/// preserving full 4-state vectors, strings, floating-point values, unpacked
/// structs, and open/fixed arrays.
struct DpiArgVal {
  Logic4 bits = Logic4::Zero(32, true);  ///< Integral or 4-state vector/struct payload.
  std::string str;                       ///< String payload when `is_string` is true.
  double real_val = 0.0;                 ///< Floating-point payload when `is_real` is true.
  bool is_string = false;                ///< True when argument is a DPI `string`.
  bool is_real = false;                  ///< True when argument is a DPI `real`/`shortreal`.
  bool is_open_array = false;            ///< True when argument carries `open_array`.
  DpiOpenArrayData open_array;           ///< Open-array or fixed-array descriptor and elements.
  std::vector<std::pair<uint32_t, std::string>>
      struct_strings;  ///< Embedded `string` field values keyed by SV bit LSB offset.
};

/// @brief Optional VPI-backed IEEE 1800.2-2020 §21 UVM HDL backdoor hook (implemented by
/// `svpp_vpi`).
class UvmHdlHook {
 public:
  /// @brief Virtual destructor.
  virtual ~UvmHdlHook() = default;

  /// @brief Checks whether hierarchical HDL path @p path exists.
  /// @param path Hierarchical RTL path string.
  /// @return True if @p path resolves to an accessible HDL object.
  [[nodiscard]] virtual bool CheckPath(std::string_view path) = 0;

  /// @brief Reads the current 4-state value of @p path resized to @p out_width bits.
  /// @param path Hierarchical RTL path string.
  /// @param out_width Requested result bit-width.
  /// @return Current 4-state value, or `std::nullopt` if @p path is invalid.
  [[nodiscard]] virtual std::optional<Logic4> Read(std::string_view path, uint32_t out_width) = 0;

  /// @brief Deposits @p value onto @p path until overwritten by a normal driver.
  /// @param path Hierarchical RTL path string.
  /// @param value 4-state value to deposit.
  /// @return True if the deposit succeeded.
  [[nodiscard]] virtual bool Deposit(std::string_view path, const Logic4& value) = 0;

  /// @brief Forces @p path to @p value until released.
  /// @param path Hierarchical RTL path string.
  /// @param value 4-state value to force.
  /// @return True if the force succeeded.
  [[nodiscard]] virtual bool Force(std::string_view path, const Logic4& value) = 0;

  /// @brief Releases any active force on @p path.
  /// @param path Hierarchical RTL path string.
  /// @return True if @p path was found and released.
  [[nodiscard]] virtual bool Release(std::string_view path) = 0;

  /// @brief Releases any active force on @p path and returns the resulting resolved value.
  /// @param path Hierarchical RTL path string.
  /// @param out_width Requested result bit-width.
  /// @return Post-release 4-state value, or `std::nullopt` if @p path is invalid.
  [[nodiscard]] virtual std::optional<Logic4> ReleaseAndRead(std::string_view path,
                                                             uint32_t out_width) = 0;
};

/// @brief Result of starting or resuming a cooperative suspending `import "DPI-C" context task`
///        fiber.
struct DpiFiberYield {
  /// @brief Yield state reported by the cooperative DPI task fiber.
  enum class Kind : uint8_t {
    kCompleted,       ///< C task returned normally; `ImportArgs()` holds updated outputs.
    kYieldForExport,  ///< C task invoked an `export "DPI-C" task`; kernel must run `export_sub_id`.
    kError,           ///< Runtime error inside DPI call.
  };

  Kind kind = Kind::kCompleted;  ///< Yield outcome category.
  uint32_t export_sub_id = 0;  ///< Target SV exported subprogram ID when `kind == kYieldForExport`.
  std::vector<DpiArgVal> export_args;  ///< Arguments passed from C into the exported SV task.
  DpiArgVal import_ret;                ///< Return value when `kind == kCompleted`.
  std::optional<Error> error;          ///< Error payload when `kind == kError`.
};

/// @brief Opaque cooperative fiber session for an active suspending `import "DPI-C" context task`.
class DpiTaskFiberSession {
 public:
  /// @brief Virtual destructor.
  virtual ~DpiTaskFiberSession() = default;

  /// @brief Resumes the suspended C DPI task after the kernel finishes an `export "DPI-C"` call.
  /// @param updated_export_args Updated `output`/`inout` arguments from the exported SV subprogram.
  /// @param export_ret Return value from the exported SV subprogram.
  /// @param failed True if the exported SV subprogram terminated with an error or disable.
  /// @return Next `DpiFiberYield` state (completion, another export call, or error).
  [[nodiscard]] virtual DpiFiberYield ResumeFromExport(
      const std::vector<DpiArgVal>& updated_export_args, const DpiArgVal& export_ret,
      bool failed = false) = 0;

  /// @brief Returns mutable reference to the original import call arguments (updated on
  /// completion).
  /// @return Reference to the import argument vector.
  [[nodiscard]] virtual std::vector<DpiArgVal>& ImportArgs() noexcept = 0;

  /// @brief Aborts and tears down the suspended fiber (e.g., on `disable fork` or kernel stop).
  virtual void Abort() noexcept = 0;
};

/// @brief Abstract DPI-C invocation bridge implemented by `svpp::dpi::DpiRuntime` in
/// `libs/svpp_dpi`.
class DpiDispatcher {
 public:
  /// @brief Virtual destructor.
  virtual ~DpiDispatcher() = default;

  /// @brief Invokes a non-suspending `import "DPI-C"` function or task.
  /// @param sub Elaborated subprogram descriptor.
  /// @param scope_path Calling hierarchical scope path (for `context` DPI calls).
  /// @param args In-out argument vector updated with `output`/`inout` writebacks.
  /// @return Marshaled return value, or an error status.
  [[nodiscard]] virtual Result<DpiArgVal> CallImport(const ir::SimSubprogram& sub,
                                                     std::string_view scope_path,
                                                     std::vector<DpiArgVal>& args) = 0;

  /// @brief Starts a cooperative fiber for a suspending `import "DPI-C" context task`.
  /// @param sub Elaborated subprogram descriptor.
  /// @param scope_path Calling hierarchical scope path.
  /// @param args In-out argument vector.
  /// @param first_yield Output parameter populated with the initial yield or completion result.
  /// @return Active `DpiTaskFiberSession` if suspended, or `nullptr` if unsupported or completed.
  [[nodiscard]] virtual std::unique_ptr<DpiTaskFiberSession> StartImportTaskFiber(
      const ir::SimSubprogram& sub, std::string_view scope_path, std::vector<DpiArgVal>& args,
      DpiFiberYield& first_yield) {
    (void)sub;
    (void)scope_path;
    (void)args;
    (void)first_yield;
    return nullptr;
  }

  /// @brief Serializes DPI-C runtime metadata for inclusion in a binary checkpoint.
  /// @return Serialized byte payload, or an error status.
  [[nodiscard]] virtual Result<std::vector<uint8_t>> SerializeMetadata() const {
    return std::vector<uint8_t>{};
  }

  /// @brief Restores DPI-C runtime metadata from a binary checkpoint payload.
  /// @param data Serialized metadata bytes produced by `SerializeMetadata()`.
  /// @return `OkStatus()` on success, or an error status.
  [[nodiscard]] virtual Status RestoreMetadata(std::span<const uint8_t> data) {
    (void)data;
    return OkStatus();
  }

  /// @brief Notifies the attached dispatcher that the owning `Kernel` is being destroyed so
  ///        the dispatcher clears any back-pointer before its own destructor runs.
  virtual void OnKernelDestroyed() noexcept {}
};

/// @brief IEEE 1800-2023 §4.4 simulation kernel owning live `StateBuffer` and event queues.
class Kernel {
 public:
  /// @brief Callback invoked by external/VPI scheduled synchronization hooks.
  using ExternalCallback = std::function<void()>;

  /// @brief Constructs a simulation kernel for immutable @p design with @p options.
  /// @param design Elaborated simulation design IR (must outlive the `Kernel`).
  /// @param options Runtime kernel configuration options.
  Kernel(const ir::SimDesign& design, RunOptions options = {});

  /// @brief Destructor shutting down worker pools and releasing kernel resources.
  ~Kernel();

  /// @brief Deleted copy constructor.
  Kernel(const Kernel&) = delete;

  /// @brief Deleted copy assignment operator.
  Kernel& operator=(const Kernel&) = delete;

  /// @brief Installs or clears the optional `PhaseHook` observer.
  /// @param hook Non-owning pointer to a `PhaseHook`, or `nullptr` to detach.
  void SetPhaseHook(PhaseHook* hook) noexcept { hook_ = hook; }

  /// @brief Returns the currently attached `PhaseHook`, or `nullptr`.
  /// @return Non-owning `PhaseHook` pointer.
  [[nodiscard]] PhaseHook* GetPhaseHook() const noexcept { return hook_; }

  /// @brief Installs or clears the optional DPI-C dispatcher port.
  /// @param dpi Non-owning pointer to a `DpiDispatcher`, or `nullptr` to detach.
  void SetDpiDispatcher(DpiDispatcher* dpi) noexcept { dpi_ = dpi; }

  /// @brief Aborts and joins all active suspending DPI-C task fiber sessions.
  void AbortAllDpiFibers() noexcept;

  /// @brief Installs or clears the optional IEEE 1800 §18 constraint solver port.
  /// @param solver Non-owning pointer to a `ConstraintSolver`, or `nullptr` to detach.
  void SetConstraintSolver(ConstraintSolver* solver) noexcept;

  /// @brief Installs or clears the optional IEEE 1800 §19 functional coverage collector port.
  /// @param coverage Non-owning pointer to a `CoverageCollector`, or `nullptr` to detach.
  void SetCoverageCollector(CoverageCollector* coverage) noexcept { coverage_ = coverage; }

  /// @brief Installs or clears the optional RTL code coverage collector.
  /// @param code_cov Non-owning pointer to a `CodeCoverageCollector`, or `nullptr` to detach.
  void SetCodeCoverageCollector(CodeCoverageCollector* code_cov) noexcept { code_cov_ = code_cov; }

  /// @brief Installs or clears the optional IEEE 1801 UPF low-power engine port.
  /// @param lp Non-owning pointer to a `PowerIntentEngine`, or `nullptr` to detach.
  void SetPowerIntentEngine(PowerIntentEngine* lp) noexcept { lp_ = lp; }

  /// @brief Installs or clears the optional VPI checkpoint serialization hook.
  /// @param hook Non-owning pointer to a `VpiCheckpointHook`, or `nullptr` to detach.
  void SetVpiCheckpointHook(VpiCheckpointHook* hook) noexcept { vpi_ckpt_hook_ = hook; }

  /// @brief Returns the currently attached `VpiCheckpointHook`, or `nullptr`.
  /// @return Non-owning `VpiCheckpointHook` pointer.
  [[nodiscard]] VpiCheckpointHook* GetVpiCheckpointHook() const noexcept { return vpi_ckpt_hook_; }

  /// @brief Installs or clears the optional UVM HDL backdoor hook.
  /// @param hook Non-owning pointer to a `UvmHdlHook`, or `nullptr` to detach.
  void SetUvmHdlHook(UvmHdlHook* hook) noexcept { uvm_hdl_hook_ = hook; }

  /// @brief Returns the currently attached `UvmHdlHook`, or `nullptr`.
  /// @return Non-owning `UvmHdlHook` pointer.
  [[nodiscard]] UvmHdlHook* GetUvmHdlHook() const noexcept { return uvm_hdl_hook_; }

  /// @brief Returns the currently attached `ConstraintSolver`, or `nullptr`.
  /// @return Non-owning `ConstraintSolver` pointer.
  [[nodiscard]] ConstraintSolver* GetConstraintSolver() const noexcept { return solver_; }

  /// @brief Returns the currently attached `CoverageCollector`, or `nullptr`.
  /// @return Non-owning `CoverageCollector` pointer.
  [[nodiscard]] CoverageCollector* GetCoverageCollector() const noexcept { return coverage_; }

  /// @brief Returns the currently attached `CodeCoverageCollector`, or `nullptr`.
  /// @return Non-owning `CodeCoverageCollector` pointer.
  [[nodiscard]] CodeCoverageCollector* GetCodeCoverageCollector() const noexcept {
    return code_cov_;
  }

  /// @brief Returns the currently attached `PowerIntentEngine`, or `nullptr`.
  /// @return Non-owning `PowerIntentEngine` pointer.
  [[nodiscard]] PowerIntentEngine* GetPowerIntentEngine() const noexcept { return lp_; }

  /// @brief Runs the simulation until `$finish`, event exhaustion, breakpoint, external stop, or
  ///        `max_time`.
  /// @return Structured `RunResult` on completion/pause, or a runtime error status.
  [[nodiscard]] Result<RunResult> Run();

  /// @brief Invokes an SV subprogram directly from C/C++ (used by `export "DPI-C"` callbacks).
  /// @param subprogram_id Elaborated subprogram table index.
  /// @param args Positional 4-state input argument values.
  /// @return Subprogram 4-state return value, or an error status.
  [[nodiscard]] Result<Logic4> InvokeSubprogram(uint32_t subprogram_id, std::vector<Logic4> args);

  /// @brief Invokes an SV function or task directly from C/C++ with full `output`/`inout`
  ///        writebacks and 4-state preservation (IEEE 1800 §35.8 `export "DPI-C"` trampolines).
  /// @param subprogram_id Elaborated subprogram table index.
  /// @param args In-out vector of 4-state argument values.
  /// @return Subprogram 4-state return value, or an error status.
  [[nodiscard]] Result<Logic4> InvokeSubprogramFull(uint32_t subprogram_id,
                                                    std::vector<Logic4>& args);

  /// @brief Invokes an SV subprogram with full `DpiArgVal` marshaling (strings, IEEE-754
  ///        real/shortreal, 4-state vectors, open arrays, and `output`/`inout` writebacks).
  /// @param subprogram_id Elaborated subprogram table index.
  /// @param args In-out vector of marshaled DPI argument values.
  /// @return Marshaled `DpiArgVal` return value, or an error status.
  [[nodiscard]] Result<DpiArgVal> InvokeSubprogramDpi(uint32_t subprogram_id,
                                                      std::vector<DpiArgVal>& args);

  /// @brief Schedules an external/VPI callback after relative delay @p delay ticks.
  /// @param delay Relative delay in simulator precision ticks.
  /// @param cb Callback to execute when @p delay elapses.
  void ScheduleAfterDelay(uint64_t delay, ExternalCallback cb);

  /// @brief Schedules an external/VPI callback at the start of simulation time
  /// (`cbAtStartOfSimTime`).
  /// @param abs_time Optional target absolute timestamp (`std::nullopt` means next time slot).
  /// @param cb Callback to execute.
  void ScheduleAtStartOfSimTime(std::optional<uint64_t> abs_time, ExternalCallback cb);

  /// @brief Schedules an external/VPI callback in the NBA synchronization region (`cbNBASynch`).
  /// @param delay Relative delay in simulator precision ticks.
  /// @param cb Callback to execute.
  void ScheduleNbaSynch(uint64_t delay, ExternalCallback cb);

  /// @brief Schedules an external/VPI callback in the current timestamp's ReadWriteSynch region.
  /// @param cb Callback to execute.
  void ScheduleReadWriteSynch(ExternalCallback cb);

  /// @brief Schedules an external/VPI callback in the ReadWriteSynch region after @p delay ticks.
  /// @param delay Relative delay in simulator precision ticks.
  /// @param cb Callback to execute.
  void ScheduleReadWriteSynchAfterDelay(uint64_t delay, ExternalCallback cb);

  /// @brief Schedules an external/VPI callback in the current timestamp's ReadOnlySynch region.
  /// @param cb Callback to execute.
  void ScheduleReadOnlySynch(ExternalCallback cb);

  /// @brief Schedules an external/VPI callback in the ReadOnlySynch region after @p delay ticks.
  /// @param delay Relative delay in simulator precision ticks.
  /// @param cb Callback to execute.
  void ScheduleReadOnlySynchAfterDelay(uint64_t delay, ExternalCallback cb);

  /// @brief Schedules an external/VPI callback at the end of simulation time (`cbAtEndOfSimTime`).
  /// @param abs_time Optional target absolute timestamp (`std::nullopt` means current/next slot).
  /// @param cb Callback to execute.
  void ScheduleAtEndOfSimTime(std::optional<uint64_t> abs_time, ExternalCallback cb);

  /// @brief Schedules an external/VPI callback for the next non-empty simulation timestamp
  ///        (`cbNextSimTime`).
  /// @param cb Callback to execute.
  void ScheduleNextSimTime(ExternalCallback cb);

  /// @brief Requests clean simulation termination as if `$finish` were executed.
  void RequestFinish();

  /// @brief Finalizes an interactive or stepped session by running SV `final` blocks, UPF
  ///        post-stop hooks, and flushing/closing SV file and VCD buffers.
  /// @return `OkStatus()` on success, or an error if finalization fails.
  [[nodiscard]] Status FinishSession();

  /// @brief Refreshes cumulative summary counters, stdout, assertions, coverage, and power event
  ///        logs on @p out from live kernel state (for example after `FinishSession()` runs `final`
  ///        blocks).
  /// @param out `RunResult` instance updated in place.
  void SyncRunResultSummary(RunResult& out) const;

  /// @brief Returns the cumulative captured `$display`/`$write`/`$strobe` stdout buffer.
  /// @return Read-only view of accumulated simulation stdout text.
  [[nodiscard]] std::string_view StdoutText() const noexcept;

  /// @brief Thread-safe and async-signal-safe cooperative cancellation request.
  void RequestStop() noexcept { external_stop_.store(true, std::memory_order_release); }

  /// @brief Returns true if `RequestStop()` or `RunOptions::stop_flag` has been signaled.
  /// @return True when an external stop has been requested.
  [[nodiscard]] bool IsStopRequested() const noexcept {
    return external_stop_.load(std::memory_order_acquire) ||
           (options_.stop_flag != nullptr && options_.stop_flag->load(std::memory_order_acquire));
  }

  /// @brief Deposits @p val onto signal @p sig from an external/VPI caller.
  /// @param sig Target signal identifier.
  /// @param val 4-state value to deposit.
  /// @return `OkStatus()` on success, or an error if @p sig is invalid.
  [[nodiscard]] Status ExternalDeposit(SignalId sig, const Logic4& val);

  /// @brief Forces signal @p sig to @p val from an external/VPI caller.
  /// @param sig Target signal identifier.
  /// @param val 4-state value to force.
  /// @return `OkStatus()` on success, or an error if @p sig is invalid.
  [[nodiscard]] Status ExternalForce(SignalId sig, const Logic4& val);

  /// @brief Forces bit slice `[lsb, lsb + width)` of signal @p sig without freezing sibling bits.
  /// @param sig Target signal identifier.
  /// @param lsb Zero-based least-significant bit offset.
  /// @param width Number of bits in the forced slice.
  /// @param val 4-state slice value to force.
  /// @return `OkStatus()` on success, or an error if @p sig or the slice is invalid.
  [[nodiscard]] Status ExternalForceSlice(SignalId sig, uint32_t lsb, uint32_t width,
                                          const Logic4& val);

  /// @brief Releases any active force on signal @p sig from an external/VPI caller.
  /// @param sig Target signal identifier.
  /// @return `OkStatus()` on success, or an error if @p sig is invalid.
  [[nodiscard]] Status ExternalRelease(SignalId sig);

  /// @brief Releases any active force on bit slice `[lsb, lsb + width)` of signal @p sig.
  /// @param sig Target signal identifier.
  /// @param lsb Zero-based least-significant bit offset.
  /// @param width Number of bits in the slice to release.
  /// @return `OkStatus()` on success, or an error if @p sig or the slice is invalid.
  [[nodiscard]] Status ExternalReleaseSlice(SignalId sig, uint32_t lsb, uint32_t width);

  /// @brief Writes @p val to flattened element @p linear_idx of unpacked array @p arr.
  /// @param arr Target array identifier.
  /// @param linear_idx Zero-based flattened element index.
  /// @param val 4-state value to write.
  /// @return `OkStatus()` on success, or an out-of-range error.
  [[nodiscard]] Status ExternalWriteArrayElem(ArrayId arr, uint32_t linear_idx, const Logic4& val);

  /// @brief Forces flattened element @p linear_idx of unpacked array @p arr to @p val.
  /// @param arr Target array identifier.
  /// @param linear_idx Zero-based flattened element index.
  /// @param val 4-state value to force.
  /// @return `OkStatus()` on success, or an out-of-range error.
  [[nodiscard]] Status ExternalForceArrayElem(ArrayId arr, uint32_t linear_idx, const Logic4& val);

  /// @brief Releases any active force on flattened element @p linear_idx of unpacked array @p arr.
  /// @param arr Target array identifier.
  /// @param linear_idx Zero-based flattened element index.
  /// @return `OkStatus()` on success, or an out-of-range error.
  [[nodiscard]] Status ExternalReleaseArrayElem(ArrayId arr, uint32_t linear_idx);

  /// @brief Reads the current string value of string-typed signal @p sig.
  /// @param sig Target string signal identifier.
  /// @return Current string value (empty if invalid or unset).
  [[nodiscard]] std::string ReadStringSignal(SignalId sig) const;

  /// @brief Writes @p val to string-typed signal @p sig from an external/VPI caller.
  /// @param sig Target string signal identifier.
  /// @param val New string value.
  /// @return `OkStatus()` on success, or an error if @p sig is invalid.
  [[nodiscard]] Status ExternalWriteStringSignal(SignalId sig, std::string val);

  /// @brief Forces a signal addressed by hierarchical path @p path (IEEE 1800 §10.6.2).
  /// @param path Hierarchical signal path.
  /// @param val 4-state value to force.
  /// @return `OkStatus()` on success, or an error if @p path is not found.
  [[nodiscard]] Status ForceSignal(std::string_view path, const Logic4& val);

  /// @brief Releases any active force on a signal addressed by hierarchical path @p path.
  /// @param path Hierarchical signal path.
  /// @return `OkStatus()` on success, or an error if @p path is not found.
  [[nodiscard]] Status ReleaseSignal(std::string_view path);

  /// @brief Deposits @p val onto a signal addressed by hierarchical path @p path.
  /// @param path Hierarchical signal path.
  /// @param val 4-state value to deposit.
  /// @return `OkStatus()` on success, or an error if @p path is not found.
  [[nodiscard]] Status DepositSignal(std::string_view path, const Logic4& val);

  /// @brief Lists all signals currently overridden by active `force` statements.
  /// @return Vector of `ActiveForceInfo` snapshots.
  [[nodiscard]] std::vector<ActiveForceInfo> ActiveForces() const;

  /// @brief Returns mutable access to the interactive breakpoint and watchpoint controller.
  /// @return Reference to `DebugController`.
  [[nodiscard]] DebugController& Debugger() noexcept;

  /// @brief Returns read-only access to the interactive breakpoint and watchpoint controller.
  /// @return Const reference to `DebugController`.
  [[nodiscard]] const DebugController& Debugger() const noexcept;

  /// @brief Advances simulation by relative @p duration ticks (resuming cleanly across pauses).
  /// @param duration Relative simulation time horizon in ticks.
  /// @return `RunResult` describing the interval outcome, or a runtime error.
  [[nodiscard]] Result<RunResult> RunFor(uint64_t duration);

  /// @brief Advances simulation until absolute timestamp @p target_time.
  /// @param target_time Target absolute timestamp in ticks.
  /// @return `RunResult` describing the interval outcome, or a runtime error.
  [[nodiscard]] Result<RunResult> RunUntil(uint64_t target_time);

  /// @brief Advances simulation by @p steps distinct non-empty time steps.
  /// @param steps Number of time steps to execute.
  /// @return `RunResult` describing the stepped execution, or a runtime error.
  [[nodiscard]] Result<RunResult> StepTime(uint64_t steps = 1);

  /// @brief Advances simulation by @p deltas delta cycles.
  /// @param deltas Number of delta cycles to execute.
  /// @return `RunResult` describing the stepped execution, or a runtime error.
  [[nodiscard]] Result<RunResult> StepDelta(uint64_t deltas = 1);

  /// @brief Captures a snapshot of all active/waiting processes, call stacks, and UVM objections.
  /// @return Structured `HungProcessReport`.
  [[nodiscard]] HungProcessReport InspectHungProcesses() const;

  /// @brief Traces structural drivers and loads connected to @p signal_path.
  /// @param signal_path Hierarchical signal path to trace.
  /// @return Structured `SignalConnectivityReport`.
  [[nodiscard]] SignalConnectivityReport TraceSignalDriversAndLoads(
      std::string_view signal_path) const;

  /// @brief Captures a structured CPU, constraint-solver, and HVL heap profile report.
  /// @return Structured `ProfileReport`.
  [[nodiscard]] ProfileReport CaptureProfileReport() const;

  /// @brief Begins a named transaction on @p stream and emits a begin `TransactionEvent`.
  /// @param stream Transaction stream name.
  /// @param label Transaction label.
  /// @param parent_id Optional parent transaction identifier (`0` if top-level).
  /// @param attributes Optional key-value attribute pairs attached to the transaction.
  /// @return Unique 1-based transaction identifier.
  uint64_t BeginTransaction(std::string stream, std::string label, uint64_t parent_id = 0,
                            std::vector<std::pair<std::string, std::string>> attributes = {});

  /// @brief Ends an active transaction @p tr_id and emits an end `TransactionEvent`.
  /// @param tr_id Transaction identifier returned by `BeginTransaction()`.
  /// @param status Completion status tag (default `"ok"`).
  void EndTransaction(uint64_t tr_id, std::string status = "ok");

  /// @brief Returns true if waveform dumping reached the `$dumplimit` byte cap.
  /// @return True when the dump limit was hit.
  [[nodiscard]] bool DumpHitLimit() const noexcept;

  /// @brief Returns total waveform dump bytes written so far.
  /// @return Cumulative waveform bytes written.
  [[nodiscard]] uint64_t DumpBytesWritten() const noexcept;

  /// @brief Evaluates IEEE 1800 §21.6 `$test$plusargs(prefix)` against `RunOptions::plusargs`.
  /// @param prefix Plusarg prefix (without leading `'+'`).
  /// @return True if any configured plusarg starts with @p prefix.
  [[nodiscard]] bool TestPlusarg(std::string_view prefix) const noexcept;

  /// @brief Evaluates IEEE 1800 §21.6 `$value$plusargs(fmt_str, var)` against
  /// `RunOptions::plusargs`.
  /// @param fmt_str Format string containing a conversion specifier.
  /// @param width Destination integral bit-width.
  /// @param is_signed Destination integral signedness.
  /// @return Parsed `ParsedPlusargValue` on match, or `std::nullopt`.
  [[nodiscard]] std::optional<ParsedPlusargValue> ValuePlusarg(std::string_view fmt_str,
                                                               uint32_t width = 32,
                                                               bool is_signed = true) const;

  /// @brief Loads and annotates an IEEE 1497-2001 SDF file onto the live GLS timing engine.
  /// @param path Filesystem path to the SDF file.
  /// @param target_scope Target instance scope (invalid annotates from root).
  /// @param corner_override Optional MTM corner override.
  /// @return `OkStatus()` on success, or an I/O / parse / annotation error.
  [[nodiscard]] Status AnnotateSdfFile(const std::filesystem::path& path,
                                       ScopeId target_scope = ScopeId::Invalid(),
                                       std::optional<ir::MtmCorner> corner_override = std::nullopt);

  /// @brief Parses and annotates an in-memory IEEE 1497-2001 SDF string onto the GLS timing engine.
  /// @param sdf_text Raw SDF file contents.
  /// @param virtual_name Virtual filename reported in diagnostics.
  /// @param target_scope Target instance scope (invalid annotates from root).
  /// @param corner_override Optional MTM corner override.
  /// @return `OkStatus()` on success, or a parse / annotation error.
  [[nodiscard]] Status AnnotateSdfString(
      std::string_view sdf_text, std::string_view virtual_name = "<sdf>",
      ScopeId target_scope = ScopeId::Invalid(),
      std::optional<ir::MtmCorner> corner_override = std::nullopt);

  /// @brief Loads per-instance GLS timing-check waiver rules from a `tfile` on disk.
  /// @param path Filesystem path to the waiver file.
  /// @return `OkStatus()` on success, or an I/O / parse error.
  [[nodiscard]] Status LoadTfile(const std::filesystem::path& path);

  /// @brief Parses per-instance GLS timing-check waiver rules from an in-memory `tfile` string.
  /// @param text Raw `tfile` contents.
  /// @return `OkStatus()` on success, or a parse error.
  [[nodiscard]] Status LoadTfileString(std::string_view text);

  /// @brief Returns read-only pointer to the GLS timing engine, or `nullptr` if inactive.
  /// @return Const pointer to `GlsTimingEngine` or `nullptr`.
  [[nodiscard]] const GlsTimingEngine* GlsTiming() const noexcept;

  /// @brief Returns mutable pointer to the GLS timing engine, lazily creating it if needed.
  /// @return Pointer to `GlsTimingEngine`.
  [[nodiscard]] GlsTimingEngine* MutableGlsTiming();

  /// @brief Returns accumulated GLS timing statistics (zeroed if GLS is inactive).
  /// @return `GlsTimingStats` snapshot.
  [[nodiscard]] GlsTimingStats GlsStats() const noexcept;

  /// @brief Returns all recorded GLS timing check violation events.
  /// @return Const reference to the violation event vector.
  [[nodiscard]] const std::vector<TimingViolationEvent>& GlsTimingViolations() const noexcept;

  /// @brief Returns all recorded SDF and negative-timing diagnostics.
  /// @return Const reference to the diagnostic vector.
  [[nodiscard]] const std::vector<ir::SdfDiagnostic>& GlsDiagnostics() const noexcept;

  /// @brief Returns the number of gate/switch primitives eligible for VPI delay reflection.
  /// @return Primitive count.
  [[nodiscard]] size_t GateSwitchPrimitiveCount() const noexcept;

  /// @brief Returns the number of nets with lazily allocated per-net gate/switch strength state.
  /// @return Count of allocated per-net runtime states (`0` when gate/switch engine is inactive).
  [[nodiscard]] size_t GateSwitchAllocatedNetCount() const noexcept;

  /// @brief Reads the active delay tuple and tick scale for gate/switch primitive @p idx.
  /// @param idx Zero-based primitive index.
  /// @param out_scope Optional pointer receiving the enclosing `ScopeId`.
  /// @param out_name Optional pointer receiving the primitive instance name.
  /// @return Pair of `(DelayTuple, scale)`, or `std::nullopt` if @p idx is out of range.
  [[nodiscard]] std::optional<std::pair<ir::DelayTuple, double>> GetGateSwitchPrimitiveDelay(
      size_t idx, ScopeId* out_scope = nullptr, std::string* out_name = nullptr) const;

  /// @brief Updates the active delay tuple for gate/switch primitive @p idx.
  /// @param idx Zero-based primitive index.
  /// @param delays Delay tuple to apply.
  /// @param scale Scale factor converting @p delays to simulator ticks.
  /// @param append If true, adds incrementally to existing delays; otherwise replaces.
  /// @return True if @p idx was valid and updated.
  [[nodiscard]] bool PutGateSwitchPrimitiveDelay(size_t idx, const ir::DelayTuple& delays,
                                                 double scale, bool append);

  /// @brief Reads any net delay attached to signal @p sig.
  /// @param sig Target signal identifier.
  /// @return Pair of `(DelayTuple, scale)`, or `std::nullopt` if none is configured.
  [[nodiscard]] std::optional<std::pair<ir::DelayTuple, double>> GetGateSwitchNetDelay(
      SignalId sig) const;

  /// @brief Updates the net delay attached to signal @p sig.
  /// @param sig Target signal identifier.
  /// @param delays Delay tuple to apply.
  /// @param scale Scale factor converting @p delays to simulator ticks.
  /// @param append If true, adds incrementally to existing delays; otherwise replaces.
  /// @return True if @p sig was valid and updated.
  [[nodiscard]] bool PutGateSwitchNetDelay(SignalId sig, const ir::DelayTuple& delays, double scale,
                                           bool append);

  /// @brief Queries the resolved IEEE 1800 drive strength of bit @p bit of signal @p sig.
  /// @param sig Target signal identifier.
  /// @param bit Zero-based bit index within @p sig.
  /// @return Resolved `ir::StrengthBit`, or `std::nullopt` if strength info is unavailable.
  [[nodiscard]] std::optional<ir::StrengthBit> GetSignalBitStrength(
      SignalId sig, uint32_t bit = 0) const noexcept;

  /// @brief Returns the current 64-bit state of the deterministic kernel PRNG.
  /// @return Current PRNG state word.
  [[nodiscard]] uint64_t PrngState() const noexcept;

  /// @brief Sets the 64-bit state of the deterministic kernel PRNG.
  /// @param state New PRNG state word.
  void SetPrngState(uint64_t state) noexcept;

  /// @brief Advances and returns the next 64-bit value from the deterministic kernel PRNG.
  /// @return Next pseudorandom 64-bit integer.
  [[nodiscard]] uint64_t NextPrng() noexcept;

  /// @brief Serializes complete deterministic kernel state to a framed binary checkpoint at @p
  /// path.
  /// @param path Destination checkpoint filesystem path.
  /// @return `OkStatus()` on success, or an I/O / serialization error.
  [[nodiscard]] Status SaveCheckpoint(const std::filesystem::path& path) const;

  /// @brief Restores complete deterministic kernel state from a binary checkpoint at @p path.
  /// @param path Source checkpoint filesystem path.
  /// @return `OkStatus()` on success, or an I/O / checksum / fingerprint mismatch error.
  [[nodiscard]] Status LoadCheckpoint(const std::filesystem::path& path);

  /// @brief Runs an explicit mark-and-sweep garbage collection cycle over `HvlHeap`.
  /// @return Updated `HvlGcStats` after collection.
  HvlGcStats CollectGarbage();

  /// @brief Returns current mark-and-sweep HVL heap GC statistics.
  /// @return `HvlGcStats` snapshot.
  [[nodiscard]] HvlGcStats GcStats() const noexcept;

  /// @brief Returns telemetry for sparse clocking skew history and SVA sampled history.
  /// @return `RuntimeHistoryStats` snapshot.
  [[nodiscard]] RuntimeHistoryStats HistoryStats() const noexcept;

  /// @brief Pins HVL class object @p id as a GC root so it is not reclaimed during collection.
  /// @param id Class object handle to pin.
  void PinObject(ObjectId id);

  /// @brief Removes a GC root pin previously added for HVL class object @p id.
  /// @param id Class object handle to unpin.
  void UnpinObject(ObjectId id);

  /// @brief Returns true if the simulation has terminated via `$finish`.
  /// @return True when finished.
  [[nodiscard]] bool IsFinished() const noexcept;

  /// @brief Returns the current simulation timestamp in simulator precision ticks.
  /// @return Current simulation time.
  [[nodiscard]] uint64_t CurrentTime() const noexcept { return now_; }

  /// @brief Returns the current delta-cycle index within `CurrentTime()`.
  /// @return Current delta-cycle index.
  [[nodiscard]] uint32_t CurrentDelta() const noexcept;

  /// @brief Returns the cumulative number of delta cycles executed since time 0.
  /// @return Total delta-cycle count.
  [[nodiscard]] uint64_t TotalDeltas() const noexcept;

  /// @brief Returns a read-only reference to the immutable elaborated `SimDesign`.
  /// @return Const reference to `ir::SimDesign`.
  [[nodiscard]] const ir::SimDesign& Design() const noexcept { return design_; }

  /// @brief Returns read-only access to the live 4-state `StateBuffer`.
  /// @return Const reference to `StateBuffer`.
  [[nodiscard]] const StateBuffer& State() const noexcept { return state_; }

  /// @brief Returns mutable access to the live 4-state `StateBuffer`.
  /// @return Mutable reference to `StateBuffer`.
  [[nodiscard]] StateBuffer& MutableState() noexcept { return state_; }

  /// @brief Returns the verified memory-layout certificate for the current design's `StateBuffer`.
  /// @return Const reference to `DesignLayoutCertificate`.
  [[nodiscard]] const DesignLayoutCertificate& LayoutCertificate() const noexcept;

  /// @brief Returns the number of fast-path direct evaluations executed so far.
  /// @return Cumulative fast-path evaluation count.
  [[nodiscard]] uint64_t FastPathEvalCount() const noexcept;

  /// @brief Returns telemetry for the derived execution artifact cache used during construction.
  /// @return `DerivedExecCacheStats` snapshot for this kernel instance.
  [[nodiscard]] DerivedExecCacheStats DerivedCacheStats() const noexcept;

  /// @brief Returns true if concurrent assertion @p assertion_idx is certified for the SVA fast path.
  /// @param assertion_idx Zero-based index into `SimDesign::assertions`.
  /// @return True when @p assertion_idx uses the certified SVA fast-path evaluator.
  [[nodiscard]] bool IsSvaFastEligible(uint32_t assertion_idx) const noexcept;

  /// @brief Returns the accumulated per-assertion SVA coverage statistics for this kernel.
  /// @return Read-only span of `AssertionStats` entries collected during simulation.
  [[nodiscard]] std::span<const AssertionStats> GetAssertionStats() const noexcept;

  /// @brief Applies an IEEE 1800-2023 §39.5.2 assertion control operation to a specific assertion
  ///        or across all assertions in the simulation.
  /// @param op Control operation (`kLock`, `kUnlock`, `kEnable`, `kDisable`, `kKill`, or `kReset`).
  /// @param concurrent_idx Optional index into `SimDesign::assertions` targeting a single
  ///                       concurrent assertion.
  /// @param scope Optional enclosing `ScopeId` for targeting a specific immediate or deferred
  ///              assertion (ignored when @p concurrent_idx is set).
  /// @param label Optional assertion label for targeting a specific immediate or deferred
  ///              assertion (when empty alongside invalid @p scope and unset @p concurrent_idx,
  ///              applies system-wide to all assertions).
  /// @return True if the control operation applied to a valid target or system-wide.
  bool ApplyAssertionControl(AssertionControlOp op,
                             std::optional<uint32_t> concurrent_idx = std::nullopt,
                             ScopeId scope = ScopeId::Invalid(), std::string_view label = {});

  /// @brief Returns read-only access to the live dynamic `HvlHeap`.
  /// @return Const reference to `HvlHeap`.
  [[nodiscard]] const HvlHeap& Heap() const noexcept;

  /// @brief Captures a complete copyable `KernelSnapshot` of the current simulation state.
  /// @return Copyable `KernelSnapshot`.
  [[nodiscard]] KernelSnapshot CaptureSnapshot() const;

  /// @brief Restores live kernel, HVL heap, solver, and coverage state from @p snap.
  /// @param snap Snapshot previously produced by `CaptureSnapshot()`.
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
