#pragma once

#include <cstdint>
#include <deque>
#include <fc4sc.hpp>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "svpp/fc4sc/fc4sc_collector.hpp"

namespace svpp::fc4sc_adapter::detail {

using CpFactory = fc4sc::dynamic_coverpoint_factory<int64_t(int64_t), bool(bool)>;
using Interval64 = fc4sc::interval_t<int64_t>;

[[nodiscard]] Error MakeSafeErrorObj(ErrorCode code, std::string_view prefix,
                                     std::string_view detail = {}) noexcept;
[[nodiscard]] std::string EscapeJson(std::string_view s);
[[nodiscard]] std::pair<int64_t, int64_t> CoverpointDomain(uint32_t width, bool is_signed) noexcept;
[[nodiscard]] Interval64 ResolveRange(const ir::BinRangeIR& r, int64_t dom_lo,
                                      int64_t dom_hi) noexcept;
[[nodiscard]] std::vector<Interval64> ResolveRanges(const std::vector<ir::BinRangeIR>& ranges,
                                                    int64_t dom_lo, int64_t dom_hi);
[[nodiscard]] std::vector<Interval64> NormalizeIntervals(std::vector<Interval64> ivs);
[[nodiscard]] std::vector<Interval64> SubtractIntervals(const Interval64& base,
                                                        const std::vector<Interval64>& excl);
[[nodiscard]] uint64_t IntervalSpanCount(int64_t lo, int64_t hi) noexcept;
[[nodiscard]] std::vector<Interval64> SplitDomainIntoAutoBins(int64_t lo, int64_t hi,
                                                              uint32_t max_bins);
void ParseIllegalExceptionMessage(std::string_view msg, std::string& bin_name,
                                  int64_t& value) noexcept;

struct WildcardBinMeta {
  bool has_real_intervals = true;
  bool is_wildcard = false;
  std::vector<ir::WildcardPatternIR> patterns;
  std::vector<ir::BinRangeIR> logic_ranges;
};

struct CpCustomMeta {
  bool any_bin_iff = false;
  bool any_sparse_wc = false;
  bool is_wide_or_4state = false;
  bool has_explicit_xz_bins = false;
  uint32_t width = 32;
  bool is_signed = false;
  std::vector<size_t> regular_spec_idx;
  std::vector<size_t> ignore_spec_idx;
  std::vector<size_t> illegal_spec_idx;
  std::vector<size_t> default_spec_idx;
  std::vector<WildcardBinMeta> regular_wildcards;
  std::vector<WildcardBinMeta> ignore_wildcards;
  std::vector<WildcardBinMeta> illegal_wildcards;

  [[nodiscard]] bool NeedsCustom() const noexcept {
    return any_bin_iff || any_sparse_wc || is_wide_or_4state;
  }
};

struct CrossCustomMeta {
  std::string name;
  bool has_iff = false;
  bool any_bin_iff = false;
  std::vector<size_t> user_bin_spec_idx;

  [[nodiscard]] bool NeedsCustom() const noexcept { return has_iff || any_bin_iff; }
};

struct BinHitSnapshot {
  std::vector<uint64_t> interval_hits;
  std::map<int64_t, uint64_t> default_value_hits;
  struct PatternSnap {
    std::vector<fc4sc::trans_pattern<int64_t>::thread> threads;
    uint64_t last_sample = 0;
  };
  std::vector<PatternSnap> pattern_snaps;
};

struct CoverpointSnapshot {
  uint64_t misses = 0;
  std::vector<BinHitSnapshot> regular_bins;
  std::vector<BinHitSnapshot> illegal_bins;
  std::vector<BinHitSnapshot> ignore_bins;
  std::vector<BinHitSnapshot> default_bins;
  fc4sc::coverpoint<int64_t>::trans_state_snapshot trans_state;
};

struct CrossSnapshot {
  uint64_t misses = 0;
  std::map<std::vector<size_t>, uint64_t> auto_bins;
  std::vector<uint64_t> user_bin_hits;
};

struct InstanceSnapshot {
  uint32_t inst_id = 0;
  bool started = true;
  bool collect = true;
  std::vector<CoverpointSnapshot> coverpoints;
  std::vector<CrossSnapshot> crosses;
};

struct Fc4scSnapshotData final : public sim::CoverageSnapshotData {
  std::vector<InstanceSnapshot> instances;
  std::vector<sim::IllegalBinHit> illegal_hits;
};

BinHitSnapshot CaptureBinHit(const fc4sc::bin_base_data_model* bd);
void RestoreBinHit(fc4sc::bin_base_data_model* bd, const BinHitSnapshot& snap);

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
  struct TypeState {
    ir::CovergroupIR ir;
    std::unique_ptr<fc4sc::dynamic_covergroup_factory> factory;
    std::vector<CpFactory> cp_factories;
    std::vector<std::string> cp_names;
    std::vector<CpCustomMeta> cp_custom;
    std::unordered_map<std::string, CrossCustomMeta> cross_custom;
    bool needs_custom_sample = false;
  };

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
