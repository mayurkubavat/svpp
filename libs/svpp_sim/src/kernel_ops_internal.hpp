// =============================================================================
// kernel_ops_internal.hpp — Internal 4-State Bitwise Ops & Parallel Write Log
// =============================================================================

/// @file kernel_ops_internal.hpp
/// @brief Pure 4-state Logic4 operator helpers, edge/X-merge utilities,
///        cache-line-isolated parallel write log (`SimWriteLog`), and
///        opaque handle to `ParallelWavePool` shared across `svpp_sim`.

#pragma once

#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "svpp/sim/kernel.hpp"

namespace svpp::sim::detail {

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
Logic4 EvalInsideInclusiveRangeLogic4(const Logic4& lhs, const Logic4& lo, const Logic4& hi);
Logic4 EvalShift(const Logic4& lhs, const Logic4& rhs, ir::IrBinaryOp op);
Logic4 EvalUnary(ir::IrUnaryOp op, const Logic4& v);
Logic4 EvalBinary(ir::IrBinaryOp op, const Logic4& a, const Logic4& b);
Logic4 ExtractSlice(const Logic4& base, int64_t lsb, uint32_t width, bool result_signed,
                    bool four_state = true);
Logic4 ApplySliceWrite(const Logic4& current, const Logic4& rhs, int64_t lsb, uint32_t width);
[[nodiscard]] Logic4 ConcatLogic4(std::span<const Logic4* const> parts, uint32_t total_bits);
[[nodiscard]] Logic4 ReplicateLogic4(std::span<const Logic4* const> parts,
                                     uint32_t unit_bits, uint32_t rep_count);

[[nodiscard]] inline std::optional<int64_t> Logic4ToKnownI64(const Logic4& v) noexcept {
  if (!v.IsKnown()) return std::nullopt;
  uint64_t u = v.ValWord(0);
  if (v.Width() > 32u) {
    u |= static_cast<uint64_t>(v.ValWord(1)) << 32u;
  }
  if (v.IsSigned() && v.Width() < 64u) {
    const uint64_t sb = uint64_t{1} << (v.Width() - 1u);
    u = (u ^ sb) - sb;
  }
  return static_cast<int64_t>(u);
}

/// Zero-copy when width matches (in-place signed flip via ResizeForAssign);
/// preserves exact IEEE 1800-2023 §11.8.2 Resize() rules when width differs.
[[nodiscard]] inline Logic4 AlignOwned(Logic4&& v, uint32_t w, bool sg) {
  if (v.Width() == w) {
    if (v.IsSigned() == sg) return std::move(v);
    return std::move(v).ResizeForAssign(w, sg);
  }
  return v.Resize(w, sg);
}

[[nodiscard]] inline const Logic4& AlignRef(const Logic4& v, uint32_t w, bool sg,
                                            Logic4& scratch) {
  if (v.Width() == w && v.IsSigned() == sg) return v;
  scratch = (v.Width() == w) ? v.ResizeForAssign(w, sg) : v.Resize(w, sg);
  return scratch;
}
std::string FormatBinary(const Logic4& v, bool trim_zeros);
std::string FormatHex(const Logic4& v, bool trim_zeros);
std::string FormatDecimal(const Logic4& v, bool zero_width);
bool MatchesEdge(ir::IrEdge edge, Bit4 old_lsb, Bit4 new_lsb) noexcept;
bool IsAmbiguousEdge(ir::IrEdge edge, Bit4 old_lsb, Bit4 new_lsb) noexcept;
Bit4 MergeTMergeBit(Bit4 a, Bit4 b) noexcept;
Logic4 MergeTMergeLogic4(const Logic4& a, const Logic4& b);
bool MatchesKnownBits(const Logic4& pat, int64_t val) noexcept;

/// Safely converts a floating-point value to `int64_t` with saturation, avoiding
/// undefined behavior on NaN, infinity, or out-of-range magnitudes.
[[nodiscard]] inline int64_t SafeDoubleToI64(double val) noexcept {
  if (!std::isfinite(val)) {
    return 0;
  }
  const double r = std::round(val);
  if (r >= 9223372036854775808.0) {
    return std::numeric_limits<int64_t>::max();
  }
  if (r <= -9223372036854775808.0) {
    return std::numeric_limits<int64_t>::min();
  }
  return static_cast<int64_t>(r);
}

/// Safely converts a non-negative floating-point value to `uint64_t` with
/// saturation, avoiding undefined behavior on NaN, infinity, or negative/large values.
[[nodiscard]] inline uint64_t SafeDoubleToU64(double val) noexcept {
  if (!std::isfinite(val)) {
    return 0u;
  }
  const double r = std::round(val);
  if (r <= 0.0) {
    return 0u;
  }
  if (r >= 18446744073709551616.0) {
    return std::numeric_limits<uint64_t>::max();
  }
  return static_cast<uint64_t>(r);
}

/// Wrapping two's-complement addition/subtraction for `int64_t` indices without signed UB.
[[nodiscard]] inline int64_t AddI64Wrap(int64_t a, int64_t b) noexcept {
  return static_cast<int64_t>(static_cast<uint64_t>(a) + static_cast<uint64_t>(b));
}

[[nodiscard]] inline int64_t SubI64Wrap(int64_t a, int64_t b) noexcept {
  return static_cast<int64_t>(static_cast<uint64_t>(a) - static_cast<uint64_t>(b));
}

/// Cache-line-isolated write log for lock-free parallel wave evaluation.
/// Each partition thread writes exclusively to its own `SimWriteLog` slot;
/// the main scheduler commits logs deterministically in partition order.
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
    ScopeId scope = ScopeId::Invalid();
    const void* ir_node = nullptr;
    uint32_t arm_index = 0;
  };
  struct StagedCovCond {
    ScopeId scope = ScopeId::Invalid();
    const ir::IrExpr* expr = nullptr;
    uint32_t bits = 0;
    uint32_t mask = 0;
    bool decision = false;
  };
  struct StagedWarning {
    ProcessId proc = ProcessId::Invalid();
    std::string text;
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
  std::vector<StagedWarning> qualifier_warnings;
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
    qualifier_warnings.clear();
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

}  // namespace svpp::sim::detail
