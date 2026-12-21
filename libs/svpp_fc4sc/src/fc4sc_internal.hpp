// =============================================================================
// svpp_fc4sc/src/fc4sc_internal.hpp — Internal Adapter Types & Helper Prototypes
// =============================================================================
//
// ARCHITECTURAL INVARIANTS
// ------------------------
//   - `<fc4sc.hpp>` is included ONLY through this private header inside
//     `libs/svpp_fc4sc/src/` with `FC4SC_NO_GLOBAL_USING` defined by CMake.
//   - Core `svpp` libraries compile with `-fno-exceptions -fno-rtti`; this
//     adapter compiles with `-fexceptions -frtti` and translates every C++
//     exception into `svpp::Status` / `svpp::Result<T>` at the public boundary.
//   - `SvppFc4scCollector` owns an isolated `fc4sc::global` context (`ctx_`)
//     whose lifetime MUST outlive `instances_` and `types_` (destroyed last in
//     `~SvppFc4scCollector`).
//   - Coverpoints wider than 64 bits, unsigned coverpoints of width >= 64 bits
//     (whose values >= 2^63 cannot fit in signed `int64_t`), coverpoints with
//     explicit 4-state X/Z bins, sparse wildcard bitmasks, or per-bin/cross
//     `iff` guards route through the custom sampling path (`fc4sc_iff.cpp`).
// =============================================================================

/// @file fc4sc_internal.hpp
/// @brief Internal data structures, snapshot records, and shared helper
///        declarations for the `svpp_fc4sc` adapter translation units.

#pragma once

#include <cstdint>
#include <deque>
#include <fc4sc.hpp>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "svpp/fc4sc/fc4sc_collector.hpp"

namespace svpp::fc4sc_adapter::detail {

/// Dynamic coverpoint factory alias bound to `(int64_t sample, bool iff)`.
using CpFactory = fc4sc::dynamic_coverpoint_factory<int64_t(int64_t), bool(bool)>;

/// Closed signed 64-bit interval `[lo, hi]` used by native FC4SC bins.
using Interval64 = fc4sc::interval_t<int64_t>;

/// Closed arbitrary-width known 4-state interval `[lo, hi]` for wide / unsigned-64 bins.
using Logic4Interval = std::pair<Logic4, Logic4>;

/// Constructs an `Error` safely inside a `noexcept` boundary without throwing.
[[nodiscard]] Error MakeSafeErrorObj(ErrorCode code, std::string_view prefix,
                                     std::string_view detail = {}) noexcept;

/// Converts an `fc4sc::illegal_bin_sample_exception` into a structured `IllegalBinHit`
/// and appends it to both the per-sample `hits` list and persistent `recorded_illegal_hits`.
void RecordIllegalException(const fc4sc::illegal_bin_sample_exception& e,
                            const std::string& type_name, const std::string& inst_name,
                            SourceLoc loc, uint64_t sim_time,
                            const std::unordered_map<std::string, size_t>& cp_index,
                            const std::deque<int64_t>& staged_vals,
                            std::vector<sim::IllegalBinHit>& hits,
                            std::vector<sim::IllegalBinHit>& recorded_illegal_hits);

/// Parses FC4SC's `illegal_bin_sample_exception::what()` text into `(bin_name, value)`.
void ParseIllegalExceptionMessage(std::string_view msg, std::string& bin_name,
                                  int64_t& value) noexcept;

/// Computes the inclusive `[lo, hi]` domain representable in `int64_t` (IEEE 1800-2023 §19.5.1).
[[nodiscard]] std::pair<int64_t, int64_t> CoverpointDomain(uint32_t width, bool is_signed) noexcept;

/// Resolves a single `ir::BinRangeIR` against `[dom_lo, dom_hi]` into a closed `Interval64`.
[[nodiscard]] Interval64 ResolveRange(const ir::BinRangeIR& r, int64_t dom_lo,
                                      int64_t dom_hi) noexcept;

/// Resolves a list of `ir::BinRangeIR` entries against `[dom_lo, dom_hi]`.
[[nodiscard]] std::vector<Interval64> ResolveRanges(const std::vector<ir::BinRangeIR>& ranges,
                                                    int64_t dom_lo, int64_t dom_hi);

/// Sorts and merges overlapping or adjacent `Interval64` entries.
[[nodiscard]] std::vector<Interval64> NormalizeIntervals(std::vector<Interval64> ivs);

/// Subtracts sorted, disjoint `excl` intervals from `base`.
[[nodiscard]] std::vector<Interval64> SubtractIntervals(const Interval64& base,
                                                        const std::vector<Interval64>& excl);

/// Computes unsigned span `hi - lo + 1`, saturating at `UINT64_MAX`.
[[nodiscard]] uint64_t IntervalSpanCount(int64_t lo, int64_t hi) noexcept;

/// Splits `[lo, hi]` into at most `max_bins` bins per IEEE 1800-2023 §19.5.1.
[[nodiscard]] std::vector<Interval64> SplitDomainIntoAutoBins(int64_t lo, int64_t hi,
                                                              uint32_t max_bins);

/// Compares two known `Logic4` values with respect to `is_signed` (`-1`, `0`, `+1`).
[[nodiscard]] int CompareKnownLogic4(const Logic4& a, const Logic4& b, bool is_signed) noexcept;

/// Resolves an optional exact `Logic4` bound or `int64_t` fallback to `(width, is_signed)`.
[[nodiscard]] Logic4 ResolveBoundLogic4(const std::optional<Logic4>& exact, int64_t fallback,
                                        uint32_t width, bool is_signed) noexcept;

/// Returns the minimum representable known `Logic4` value for `(width, is_signed)`.
[[nodiscard]] Logic4 DomainMinLogic4(uint32_t width, bool is_signed);

/// Returns the maximum representable known `Logic4` value for `(width, is_signed)`.
[[nodiscard]] Logic4 DomainMaxLogic4(uint32_t width, bool is_signed);

/// Splits a closed known `Logic4` interval `[lo, hi]` into at most `max_bins` contiguous
/// sub-intervals per IEEE 1800-2023 §19.5.1 without 64-bit signed wraparound.
[[nodiscard]] std::vector<Logic4Interval> SplitLogic4RangeIntoBins(const Logic4& lo,
                                                                   const Logic4& hi, uint32_t width,
                                                                   bool is_signed,
                                                                   uint32_t max_bins);

/// Sorts and coalesces overlapping or adjacent known `Logic4` intervals.
[[nodiscard]] std::vector<Logic4Interval> NormalizeLogic4Intervals(std::vector<Logic4Interval> ivs,
                                                                   uint32_t width, bool is_signed);

/// Subtracts sorted, disjoint `excl` known `Logic4` intervals from `base`.
[[nodiscard]] std::vector<Logic4Interval> SubtractLogic4Intervals(
    const Logic4Interval& base, const std::vector<Logic4Interval>& excl, uint32_t width,
    bool is_signed);

/// Returns `hi - lo + 1` when the known closed interval `[lo, hi]` has span `<= limit`,
/// otherwise `std::nullopt`.
[[nodiscard]] std::optional<uint64_t> TryLogic4SpanU64(const Logic4& lo, const Logic4& hi,
                                                       uint32_t width, bool is_signed,
                                                       uint64_t limit);

/// Converts a known closed `Logic4` interval `[lo, hi]` into an `ir::BinRangeIR`.
[[nodiscard]] ir::BinRangeIR MakeLogic4BinRange(const Logic4& lo, const Logic4& hi, bool is_signed);

/// Formats an automatic bin name `auto[lo]` or `auto[lo:hi]` for wide/unsigned-64 domains.
[[nodiscard]] std::string FormatWideAutoBinName(const Logic4& lo, const Logic4& hi, uint32_t width,
                                                bool is_signed);

/// Converts one `ir::TransStepIR` into FC4SC's `trans_repeat_t`.
[[nodiscard]] fc4sc::trans_repeat_t<std::vector<Interval64>> ConvertTransStep(
    const ir::TransStepIR& step, int64_t dom_lo, int64_t dom_hi);

/// Builds an `fc4sc::trans<int64_t>` directly from a runtime step vector (FC4SC-09).
[[nodiscard]] fc4sc::trans<int64_t> MakeTransFromSteps(
    const std::vector<ir::TransStepIR>& raw_steps, int64_t dom_lo, int64_t dom_hi);

/// Builds an FC4SC `select_expression` tree from `ir::CrossSelectExpr`.
[[nodiscard]] fc4sc::select_expression BuildCrossSelect(
    const ir::CrossSelectExpr& expr,
    const std::unordered_map<std::string, fc4sc::coverpoint<int64_t>*>& cp_map,
    const std::unordered_map<std::string, std::pair<int64_t, int64_t>>& cp_domains);

/// Dispatches `dynamic_covergroup_factory::add_cross_with_bins` for arities 2..8 (FC4SC-03).
void AddCrossByArity(fc4sc::dynamic_covergroup_factory& factory, const std::string& crs_name,
                     const std::vector<fc4sc::coverpoint<int64_t>*>& cps,
                     const fc4sc::cross_bin_array& restrictions, bool has_restrictions);

/// Per-bin metadata used during custom sampling for sparse wildcard bitmasks
/// and arbitrary-width / unsigned-64 / 4-state exact range matching.
struct WildcardBinMeta {
  bool has_real_intervals = true;  ///< False for pure-bitmask bins using dummy `[0,0]`.
  bool is_wildcard = false;        ///< True for `wildcard bins` (rejects X/Z samples).
  std::vector<ir::WildcardPatternIR> patterns;  ///< Sparse `(val & mask) == (pat & mask)` masks.
  std::vector<ir::BinRangeIR> logic_ranges;  ///< Per-bin exact `Logic4` ranges when wide/4-state.
};

/// Coverpoint-level metadata determining whether a coverpoint requires custom
/// per-bin `iff`, sparse wildcard, wide/unsigned-64, or 4-state sampling.
struct CpCustomMeta {
  bool any_bin_iff = false;           ///< True if any bin in this coverpoint has an `iff` guard.
  bool any_sparse_wc = false;         ///< True if any bin uses sparse wildcard bitmasks.
  bool is_wide_or_4state = false;     ///< True for `w > 64`, unsigned `w >= 64`, or explicit X/Z.
  bool has_explicit_xz_bins = false;  ///< True if any non-wildcard bin contains X/Z bounds.
  uint32_t width = 32;                ///< Sample expression bit width.
  bool is_signed = false;             ///< Sample expression signedness.
  std::vector<size_t> regular_spec_idx;            ///< `CoverpointIR::bins` index per regular bin.
  std::vector<size_t> ignore_spec_idx;             ///< `CoverpointIR::bins` index per ignore bin.
  std::vector<size_t> illegal_spec_idx;            ///< `CoverpointIR::bins` index per illegal bin.
  std::vector<size_t> default_spec_idx;            ///< `CoverpointIR::bins` index per default bin.
  std::vector<WildcardBinMeta> regular_wildcards;  ///< Custom match metadata per regular bin.
  std::vector<WildcardBinMeta> ignore_wildcards;   ///< Custom match metadata per ignore bin.
  std::vector<WildcardBinMeta> illegal_wildcards;  ///< Custom match metadata per illegal bin.

  /// True iff sampling this coverpoint must bypass native FC4SC `int64_t` sampling.
  [[nodiscard]] bool NeedsCustom() const noexcept {
    return any_bin_iff || any_sparse_wc || is_wide_or_4state;
  }
};

/// Cross-level metadata tracking cross and per-user-bin `iff` guards.
struct CrossCustomMeta {
  std::string name;                       ///< Cross identifier.
  bool has_iff = false;                   ///< True when the cross itself has an `iff` guard.
  bool any_bin_iff = false;               ///< True when any user cross bin has an `iff` guard.
  std::vector<size_t> user_bin_spec_idx;  ///< `CrossIR::bins` index per FC4SC `user_bins` entry.

  /// True iff sampling this cross requires custom `iff` gating.
  [[nodiscard]] bool NeedsCustom() const noexcept { return has_iff || any_bin_iff; }
};

/// Immutable snapshot of hit counters and transition automaton threads for one bin.
struct BinHitSnapshot {
  std::vector<uint64_t> interval_hits;             ///< Per-interval hit counters.
  std::map<int64_t, uint64_t> default_value_hits;  ///< Per-value hits for `default` array bins.
  /// Snapshot of one `fc4sc::trans_pattern` active-thread set.
  struct PatternSnap {
    std::vector<fc4sc::trans_pattern<int64_t>::thread> threads;  ///< Active NFA threads.
    uint64_t last_sample = 0;                                    ///< Last sample sequence number.
  };
  std::vector<PatternSnap> pattern_snaps;  ///< Per-pattern NFA snapshots for transition bins.
};

/// Immutable snapshot of one coverpoint's bin hits, misses, and transition history.
struct CoverpointSnapshot {
  uint64_t misses = 0;                                           ///< Total unmatched samples.
  std::vector<BinHitSnapshot> regular_bins;                      ///< Regular bin hit snapshots.
  std::vector<BinHitSnapshot> illegal_bins;                      ///< Illegal bin hit snapshots.
  std::vector<BinHitSnapshot> ignore_bins;                       ///< Ignore bin hit snapshots.
  std::vector<BinHitSnapshot> default_bins;                      ///< Default bin hit snapshots.
  fc4sc::coverpoint<int64_t>::trans_state_snapshot trans_state;  ///< Transition ring buffer.
};

/// Immutable snapshot of one cross's misses, auto-bin hit map, and user-bin hits.
struct CrossSnapshot {
  uint64_t misses = 0;                                ///< Total unmatched cross samples.
  std::map<std::vector<size_t>, uint64_t> auto_bins;  ///< Cartesian auto-bin hit counts.
  std::vector<uint64_t> user_bin_hits;                ///< User-defined cross bin hit counts.
};

/// Immutable snapshot of one live covergroup instance.
struct InstanceSnapshot {
  uint32_t inst_id = 0;                         ///< Collector handle for this instance.
  std::string inst_name;                        ///< Instance name at snapshot time.
  bool started = true;                          ///< Adapter-side `start()`/`stop()` state.
  bool collect = true;                          ///< FC4SC-side `is_collecting()` flag.
  std::vector<CoverpointSnapshot> coverpoints;  ///< Coverpoint snapshots in declaration order.
  std::vector<CrossSnapshot> crosses;           ///< Cross snapshots in declaration order.
};

/// Complete rollback snapshot for `SvppFc4scCollector`, including instance registry
/// state so post-snapshot covergroup instantiations are cleanly torn down on restore.
struct Fc4scSnapshotData final : public sim::CoverageSnapshotData {
  uint32_t next_inst_id = 1;                        ///< `next_inst_id_` at snapshot time.
  std::vector<uint32_t> instance_order;             ///< `instance_order_` at snapshot time.
  std::unordered_set<std::string> used_inst_names;  ///< `used_inst_names_` at snapshot time.
  std::vector<InstanceSnapshot> instances;          ///< Per-instance bin & option snapshots.
  std::vector<sim::IllegalBinHit> illegal_hits;     ///< Recorded illegal hits at snapshot time.
};

/// Captures interval hits, default value hits, and transition NFA state from `bd`.
BinHitSnapshot CaptureBinHit(const fc4sc::bin_base_data_model* bd);

/// Restores interval hits, default value hits, and transition NFA state into `bd`.
void RestoreBinHit(fc4sc::bin_base_data_model* bd, const BinHitSnapshot& snap);

/// Concrete Accellera FC4SC implementation of `sim::CoverageCollector`.
class SvppFc4scCollector final : public sim::CoverageCollector {
 public:
  SvppFc4scCollector() : ctx_(fc4sc::global::create_new_context()) {}
  ~SvppFc4scCollector() override;

  SvppFc4scCollector(const SvppFc4scCollector&) = delete;
  SvppFc4scCollector& operator=(const SvppFc4scCollector&) = delete;

  [[nodiscard]] Status RegisterCovergroup(const ir::CovergroupIR& cg) noexcept override;
  [[nodiscard]] Result<uint32_t> Instantiate(std::string_view type_name,
                                             std::string_view inst_name) noexcept override;
  [[nodiscard]] Result<std::vector<sim::IllegalBinHit>> Sample(
      uint32_t inst_id, uint64_t sim_time,
      std::span<const sim::SamplePointValue> values) noexcept override;
  void Start(uint32_t inst_id) noexcept override;
  void Stop(uint32_t inst_id) noexcept override;
  [[nodiscard]] Status SetInstName(uint32_t inst_id, std::string_view inst_name) noexcept override;
  [[nodiscard]] double GetInstCoverage(uint32_t inst_id) const noexcept override;
  [[nodiscard]] double GetTypeCoverage(std::string_view type_name) const noexcept override;
  [[nodiscard]] double GetTotalCoverage() const noexcept override;
  [[nodiscard]] Status SetDbName(std::string_view path) noexcept override;
  [[nodiscard]] Status SaveUcis(std::string_view path) const noexcept override;
  [[nodiscard]] Result<uint64_t> LoadUcis(std::string_view path) noexcept override;
  [[nodiscard]] sim::CoverageReport BuildReport() const noexcept override;
  [[nodiscard]] std::shared_ptr<const sim::CoverageSnapshotData> CaptureSnapshot()
      const noexcept override;
  void RestoreSnapshot(
      const std::shared_ptr<const sim::CoverageSnapshotData>& snap) noexcept override;

 private:
  /// Per-covergroup-type compiled factory and custom-sampling metadata.
  struct TypeState {
    ir::CovergroupIR ir;
    std::unique_ptr<fc4sc::dynamic_covergroup_factory> factory;
    std::vector<CpFactory> cp_factories;
    std::vector<std::string> cp_names;
    std::vector<CpCustomMeta> cp_custom;
    std::unordered_map<std::string, CrossCustomMeta> cross_custom;
    bool needs_custom_sample = false;
  };

  /// Per-covergroup-instance runtime wrapper and stable staging buffers.
  struct InstState {
    std::string type_name;
    std::string inst_name;
    SourceLoc loc = SourceLoc::Unknown();
    std::vector<std::string> cp_names;
    std::unordered_map<std::string, size_t> cp_index;
    const TypeState* type_state = nullptr;
    // Stable per-element addresses (`std::deque<bool>` is NOT bit-packed) so
    // `bind_sample` / `bind_condition` references remain valid for instance lifetime.
    std::deque<int64_t> staged_vals;
    std::deque<bool> staged_iffs;
    size_t cp_count = 0;
    std::unique_ptr<fc4sc::dynamic_covergroup> cg;
    bool started = true;
  };

  /// Unlinks a dynamic covergroup instance from `ctx_` scope/type tables and frees its data model.
  void UnlinkAndDestroyInstance(InstState& inst) noexcept;

  static void SampleCovergroupCustom(InstState& inst, uint64_t sim_time,
                                     std::span<const sim::SamplePointValue> values,
                                     std::vector<sim::IllegalBinHit>& hits,
                                     std::vector<sim::IllegalBinHit>& recorded_illegal_hits);

  static void ApplyCoverpointOptions(fc4sc::coverpoint<int64_t>& cp,
                                     const ir::CoverageOptionsIR& opt,
                                     const ir::CoverageOptionsIR& topt);
  static void ApplyCrossOptions(fc4sc::cross_base& crs, const ir::CoverageOptionsIR& opt,
                                const ir::CoverageOptionsIR& topt);
  static void ApplyCovergroupOptions(fc4sc::dynamic_covergroup& cg,
                                     const ir::CoverageOptionsIR& opt,
                                     const ir::CoverageOptionsIR& topt);
  Status RegisterCovergroupImpl(const ir::CovergroupIR& cg);
  Result<uint32_t> InstantiateImpl(std::string_view type_name, std::string_view inst_name);
  Result<std::vector<sim::IllegalBinHit>> SampleImpl(uint32_t inst_id, uint64_t sim_time,
                                                     std::span<const sim::SamplePointValue> values);

  std::unique_ptr<fc4sc::global> ctx_;
  std::string db_name_;
  uint32_t next_inst_id_ = 1;
  std::unordered_map<std::string, std::unique_ptr<TypeState>> types_;
  std::unordered_map<uint32_t, std::unique_ptr<InstState>> instances_;
  std::vector<uint32_t> instance_order_;
  std::unordered_set<std::string> used_inst_names_;
  std::vector<sim::IllegalBinHit> recorded_illegal_hits_;
};

}  // namespace svpp::fc4sc_adapter::detail
