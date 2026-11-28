#include "svl/sim/kernel.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <bit>
#include <cctype>
#include <chrono>
#include <cmath>
#include <deque>
#include <fstream>
#include <map>
#include <ranges>
#include <sstream>
#include <unordered_set>
#include <utility>

#ifdef __APPLE__
#include <pthread/qos.h>
#endif

#ifdef SVL_HAS_TASKFLOW
#include <taskflow/taskflow.hpp>
#endif

#include "svl/sim/vcd.hpp"

namespace svl::sim {

namespace {

// =============================================================================
// 1. 4-State IEEE 1800-2023 §11 Logic Arithmetic & Formatting Helpers
// =============================================================================

Bit4 InvertBit4(Bit4 b) noexcept {
  switch (b) {
    case Bit4::kZero:
      return Bit4::kOne;
    case Bit4::kOne:
      return Bit4::kZero;
    case Bit4::kX:
    case Bit4::kZ:
      return Bit4::kX;
  }
  return Bit4::kX;
}

Bit4 EvalTriBufBit(Bit4 d, Bit4 en, bool invert_data, bool invert_en) noexcept {
  const Bit4 eff_d = invert_data ? InvertBit4(d) : (d == Bit4::kZ ? Bit4::kX : d);
  const Bit4 eff_e = invert_en ? InvertBit4(en) : en;
  if (eff_e == Bit4::kZero) {
    return Bit4::kZ;
  }
  if (eff_e == Bit4::kOne) {
    return eff_d;
  }
  // Enable is X or Z: IEEE 1800 Table 28-6 produces X (L/H collapse to X in 4-state logic).
  return Bit4::kX;
}

Logic4 FillBits(uint32_t width, Bit4 bit, bool is_signed = false) {
  const uint32_t w = width == 0 ? 1u : width;
  if (bit == Bit4::kZero)
    return Logic4::Zero(w, is_signed);
  if (bit == Bit4::kX)
    return Logic4::AllX(w, is_signed);
  if (bit == Bit4::kZ)
    return Logic4::AllZ(w, is_signed);
  Logic4 out(w, is_signed);
  for (uint32_t i = 0; i < w; ++i) {
    out.SetBit(i, Bit4::kOne);
  }
  return out;
}

Logic4 Bit1(Bit4 b) {
  Logic4 out(1, false);
  out.SetBit(0, b);
  return out;
}

Logic4 Bool1(bool v) {
  return Logic4::FromU64(1, v ? 1u : 0u, false);
}

/// Signed/unsigned comparison for arbitrary-width known 4-state vectors.
/// Returns `std::nullopt` if either operand contains X/Z.
std::optional<int> CompareLogic4(const Logic4& a, const Logic4& b, bool as_signed) {
  if (!a.IsKnown() || !b.IsKnown()) {
    return std::nullopt;
  }
  const uint32_t w = std::max(a.Width(), b.Width());
  const Logic4 sa = a.Resize(w, as_signed && a.IsSigned());
  const Logic4 sb = b.Resize(w, as_signed && b.IsSigned());

  if (as_signed) {
    const bool neg_a = sa.Bit(w - 1) == Bit4::kOne;
    const bool neg_b = sb.Bit(w - 1) == Bit4::kOne;
    if (neg_a != neg_b) {
      return neg_a ? -1 : 1;
    }
  }
  for (uint32_t i = w; i-- > 0;) {
    const Bit4 ba = sa.Bit(i);
    const Bit4 bb = sb.Bit(i);
    if (ba != bb) {
      return (ba == Bit4::kOne) ? 1 : -1;
    }
  }
  return 0;
}

Logic4 EvalLogicalEq(const Logic4& a, const Logic4& b, bool negate) {
  const uint32_t w = std::max(a.Width(), b.Width());
  const bool both_signed = a.IsSigned() && b.IsSigned();
  const Logic4 sa = a.Resize(w, both_signed);
  const Logic4 sb = b.Resize(w, both_signed);
  bool saw_unknown = false;
  for (uint32_t i = 0; i < w; ++i) {
    const Bit4 ba = sa.Bit(i);
    const Bit4 bb = sb.Bit(i);
    const bool ka = (ba == Bit4::kZero || ba == Bit4::kOne);
    const bool kb = (bb == Bit4::kZero || bb == Bit4::kOne);
    if (ka && kb) {
      if (ba != bb) {
        return Bool1(negate);
      }
    } else {
      saw_unknown = true;
    }
  }
  if (saw_unknown) {
    return Bit1(Bit4::kX);
  }
  return Bool1(!negate);
}

Logic4 EvalCaseEq(const Logic4& a, const Logic4& b, bool negate) {
  const uint32_t w = std::max(a.Width(), b.Width());
  const bool both_signed = a.IsSigned() && b.IsSigned();
  const Logic4 sa = a.Resize(w, both_signed);
  const Logic4 sb = b.Resize(w, both_signed);
  for (uint32_t i = 0; i < w; ++i) {
    if (sa.Bit(i) != sb.Bit(i)) {
      return Bool1(negate);
    }
  }
  return Bool1(!negate);
}

Logic4 EvalWildEq(const Logic4& a, const Logic4& b, bool negate) {
  const uint32_t w = std::max(a.Width(), b.Width());
  const bool both_signed = a.IsSigned() && b.IsSigned();
  const Logic4 sa = a.Resize(w, both_signed);
  const Logic4 sb = b.Resize(w, both_signed);
  bool saw_unknown = false;
  for (uint32_t i = 0; i < w; ++i) {
    const Bit4 bb = sb.Bit(i);
    if (bb == Bit4::kX || bb == Bit4::kZ) {
      continue;  // RHS X/Z is wildcard don't-care (IEEE 1800 §11.4.6).
    }
    const Bit4 ba = sa.Bit(i);
    if (ba == Bit4::kX || ba == Bit4::kZ) {
      saw_unknown = true;
    } else if (ba != bb) {
      return Bool1(negate);
    }
  }
  if (saw_unknown) {
    return Bit1(Bit4::kX);
  }
  return Bool1(!negate);
}

Logic4 EvalShift(const Logic4& lhs, const Logic4& rhs, ir::IrBinaryOp op) {
  if (!rhs.IsKnown()) {
    return Logic4::AllX(lhs.Width(), lhs.IsSigned());
  }
  const auto sh_opt = rhs.ToU64();
  const uint32_t w = lhs.Width();
  if (!sh_opt.has_value() || *sh_opt >= w) {
    if (op == ir::IrBinaryOp::kAShr && lhs.IsSigned()) {
      return FillBits(w, lhs.Bit(w - 1), true);
    }
    return Logic4::Zero(w, lhs.IsSigned());
  }
  const auto sh = static_cast<uint32_t>(*sh_opt);
  if (op == ir::IrBinaryOp::kShl || op == ir::IrBinaryOp::kAShl) {
    return lhs.Shl(sh);
  }
  if (op == ir::IrBinaryOp::kShr || !lhs.IsSigned()) {
    return lhs.Shr(sh);
  }
  // Arithmetic right shift (`>>>`) on signed operand: fill MSBs with sign bit.
  Logic4 out = lhs.Shr(sh);
  const Bit4 sign = lhs.Bit(w - 1);
  for (uint32_t i = w - sh; i < w; ++i) {
    out.SetBit(i, sign);
  }
  return out;
}

Logic4 EvalUnary(ir::IrUnaryOp op, const Logic4& v) {
  switch (op) {
    case ir::IrUnaryOp::kPlus:
      return v;
    case ir::IrUnaryOp::kMinus: {
      if (!v.IsKnown()) {
        return Logic4::AllX(v.Width(), v.IsSigned());
      }
      return Logic4::Zero(v.Width(), v.IsSigned()).Sub(v);
    }
    case ir::IrUnaryOp::kBitNot:
      return v.BitNot();
    case ir::IrUnaryOp::kLogNot: {
      if (v.IsTrue())
        return Bool1(false);
      if (v.HasUnknown())
        return Bit1(Bit4::kX);
      return Bool1(true);
    }
    case ir::IrUnaryOp::kRedAnd:
    case ir::IrUnaryOp::kRedNand: {
      bool saw_x = false;
      for (uint32_t i = 0; i < v.Width(); ++i) {
        const Bit4 b = v.Bit(i);
        if (b == Bit4::kZero)
          return Bool1(op == ir::IrUnaryOp::kRedNand);
        if (b != Bit4::kOne)
          saw_x = true;
      }
      if (saw_x)
        return Bit1(Bit4::kX);
      return Bool1(op == ir::IrUnaryOp::kRedAnd);
    }
    case ir::IrUnaryOp::kRedOr:
    case ir::IrUnaryOp::kRedNor: {
      bool saw_x = false;
      for (uint32_t i = 0; i < v.Width(); ++i) {
        const Bit4 b = v.Bit(i);
        if (b == Bit4::kOne)
          return Bool1(op == ir::IrUnaryOp::kRedOr);
        if (b != Bit4::kZero)
          saw_x = true;
      }
      if (saw_x)
        return Bit1(Bit4::kX);
      return Bool1(op == ir::IrUnaryOp::kRedNor);
    }
    case ir::IrUnaryOp::kRedXor:
    case ir::IrUnaryOp::kRedXnor: {
      uint32_t ones = 0;
      for (uint32_t i = 0; i < v.Width(); ++i) {
        const Bit4 b = v.Bit(i);
        if (b == Bit4::kX || b == Bit4::kZ)
          return Bit1(Bit4::kX);
        if (b == Bit4::kOne)
          ++ones;
      }
      const bool odd = (ones & 1u) != 0u;
      return Bool1(op == ir::IrUnaryOp::kRedXor ? odd : !odd);
    }
  }
  return v;
}

Logic4 EvalBinary(ir::IrBinaryOp op, const Logic4& a, const Logic4& b) {
  // Comparisons & logical ops produce 1-bit unsigned results.
  switch (op) {
    case ir::IrBinaryOp::kLogAnd: {
      const bool a_zero = a.IsKnown() && !a.IsTrue();
      const bool b_zero = b.IsKnown() && !b.IsTrue();
      if (a_zero || b_zero)
        return Bool1(false);
      if (a.IsTrue() && b.IsTrue())
        return Bool1(true);
      return Bit1(Bit4::kX);
    }
    case ir::IrBinaryOp::kLogOr: {
      if (a.IsTrue() || b.IsTrue())
        return Bool1(true);
      if (a.IsKnown() && b.IsKnown())
        return Bool1(false);
      return Bit1(Bit4::kX);
    }
    case ir::IrBinaryOp::kImplies: {
      if ((a.IsKnown() && !a.IsTrue()) || b.IsTrue())
        return Bool1(true);
      if (a.IsTrue() && b.IsKnown() && !b.IsTrue())
        return Bool1(false);
      return Bit1(Bit4::kX);
    }
    case ir::IrBinaryOp::kIff: {
      if (!a.IsKnown() || !b.IsKnown())
        return Bit1(Bit4::kX);
      return Bool1(a.IsTrue() == b.IsTrue());
    }
    case ir::IrBinaryOp::kEq:
      return EvalLogicalEq(a, b, false);
    case ir::IrBinaryOp::kNeq:
      return EvalLogicalEq(a, b, true);
    case ir::IrBinaryOp::kCaseEq:
      return EvalCaseEq(a, b, false);
    case ir::IrBinaryOp::kCaseNeq:
      return EvalCaseEq(a, b, true);
    case ir::IrBinaryOp::kWildEq:
      return EvalWildEq(a, b, false);
    case ir::IrBinaryOp::kWildNeq:
      return EvalWildEq(a, b, true);
    case ir::IrBinaryOp::kLt:
    case ir::IrBinaryOp::kLe:
    case ir::IrBinaryOp::kGt:
    case ir::IrBinaryOp::kGe: {
      const bool both_signed = a.IsSigned() && b.IsSigned();
      const auto cmp = CompareLogic4(a, b, both_signed);
      if (!cmp.has_value())
        return Bit1(Bit4::kX);
      if (op == ir::IrBinaryOp::kLt)
        return Bool1(*cmp < 0);
      if (op == ir::IrBinaryOp::kLe)
        return Bool1(*cmp <= 0);
      if (op == ir::IrBinaryOp::kGt)
        return Bool1(*cmp > 0);
      return Bool1(*cmp >= 0);
    }
    case ir::IrBinaryOp::kShl:
    case ir::IrBinaryOp::kShr:
    case ir::IrBinaryOp::kAShl:
    case ir::IrBinaryOp::kAShr:
      return EvalShift(a, b, op);
    default:
      break;
  }

  const uint32_t w = std::max(a.Width(), b.Width());
  const bool both_signed = a.IsSigned() && b.IsSigned();
  const Logic4 sa = a.Resize(w, both_signed);
  const Logic4 sb = b.Resize(w, both_signed);

  switch (op) {
    case ir::IrBinaryOp::kBitAnd:
      return sa.BitAnd(sb);
    case ir::IrBinaryOp::kBitOr:
      return sa.BitOr(sb);
    case ir::IrBinaryOp::kBitXor:
      return sa.BitXor(sb);
    case ir::IrBinaryOp::kBitXnor:
      return sa.BitXor(sb).BitNot();
    case ir::IrBinaryOp::kAdd:
      return sa.Add(sb);
    case ir::IrBinaryOp::kSub:
      return sa.Sub(sb);
    case ir::IrBinaryOp::kMul: {
      if (!sa.IsKnown() || !sb.IsKnown())
        return Logic4::AllX(w, both_signed);
      if (w <= 64u) {
        const uint64_t ua = sa.ToU64().value_or(0);
        const uint64_t ub = sb.ToU64().value_or(0);
        return Logic4::FromU64(w, ua * ub, both_signed);
      }
      // Wide schoolbook shift-and-add multiplication.
      Logic4 acc = Logic4::Zero(w, both_signed);
      for (uint32_t i = 0; i < w; ++i) {
        if (sb.Bit(i) == Bit4::kOne) {
          acc = acc.Add(sa.Shl(i));
        }
      }
      return acc;
    }
    case ir::IrBinaryOp::kDiv:
    case ir::IrBinaryOp::kMod: {
      if (!sa.IsKnown() || !sb.IsKnown())
        return Logic4::AllX(w, both_signed);
      if (w <= 64u) {
        if (both_signed) {
          const auto ia = static_cast<int64_t>(sa.Resize(64, true).ToU64().value_or(0));
          const auto ib = static_cast<int64_t>(sb.Resize(64, true).ToU64().value_or(0));
          if (ib == 0)
            return Logic4::AllX(w, true);
          const int64_t res = (op == ir::IrBinaryOp::kDiv) ? (ia / ib) : (ia % ib);
          return Logic4::FromI64(w, res, true);
        }
        const uint64_t ua = sa.ToU64().value_or(0);
        const uint64_t ub = sb.ToU64().value_or(0);
        if (ub == 0)
          return Logic4::AllX(w, false);
        const uint64_t res = (op == ir::IrBinaryOp::kDiv) ? (ua / ub) : (ua % ub);
        return Logic4::FromU64(w, res, false);
      }
      return Logic4::Zero(w, both_signed);
    }
    case ir::IrBinaryOp::kPow: {
      if (!sa.IsKnown() || !sb.IsKnown())
        return Logic4::AllX(w, both_signed);
      const uint64_t base = sa.ToU64().value_or(0);
      const uint64_t exp = sb.ToU64().value_or(0);
      uint64_t res = 1;
      for (uint64_t k = 0; k < exp && k < 64u; ++k) {
        res *= base;
      }
      return Logic4::FromU64(w, res, both_signed);
    }
    default:
      return Logic4::AllX(w, both_signed);
  }
}

Logic4 ExtractSlice(const Logic4& base, int64_t lsb, uint32_t width, bool result_signed) {
  Logic4 out(width, result_signed);
  for (uint32_t i = 0; i < width; ++i) {
    const int64_t src_bit = lsb + static_cast<int64_t>(i);
    if (src_bit < 0 || std::cmp_greater_equal(src_bit, base.Width())) {
      out.SetBit(i, Bit4::kX);
    } else {
      out.SetBit(i, base.Bit(static_cast<uint32_t>(src_bit)));
    }
  }
  return out;
}

Logic4 ApplySliceWrite(const Logic4& current, const Logic4& rhs, int64_t lsb, uint32_t width) {
  Logic4 out = current;
  const Logic4 sized = rhs.Resize(width, false);
  for (uint32_t i = 0; i < width; ++i) {
    const int64_t dst_bit = lsb + static_cast<int64_t>(i);
    if (dst_bit >= 0 && std::cmp_less(dst_bit, out.Width())) {
      out.SetBit(static_cast<uint32_t>(dst_bit), sized.Bit(i));
    }
  }
  return out;
}

std::string FormatBinary(const Logic4& v, bool trim_zeros) {
  std::string s;
  s.reserve(v.Width());
  for (uint32_t i = v.Width(); i-- > 0;) {
    s.push_back(Bit4ToChar(v.Bit(i)));
  }
  if (trim_zeros) {
    size_t pos = 0;
    while (pos + 1 < s.size() && s[pos] == '0') {
      ++pos;
    }
    return s.substr(pos);
  }
  return s;
}

std::string FormatHex(const Logic4& v, bool trim_zeros) {
  const uint32_t nibbles = (v.Width() + 3u) / 4u;
  std::string s;
  s.reserve(nibbles);
  for (uint32_t n = nibbles; n-- > 0;) {
    uint32_t val = 0;
    uint32_t x_cnt = 0;
    uint32_t z_cnt = 0;
    uint32_t active = 0;
    for (uint32_t b = 0; b < 4u; ++b) {
      const uint32_t bit_idx = n * 4u + b;
      if (bit_idx >= v.Width()) {
        continue;
      }
      ++active;
      const Bit4 bit = v.Bit(bit_idx);
      if (bit == Bit4::kOne)
        val |= (1u << b);
      else if (bit == Bit4::kX)
        ++x_cnt;
      else if (bit == Bit4::kZ)
        ++z_cnt;
    }
    if (x_cnt > 0u) {
      s.push_back((x_cnt == active) ? 'x' : 'X');
    } else if (z_cnt > 0u) {
      s.push_back((z_cnt == active) ? 'z' : 'Z');
    } else {
      static constexpr std::string_view kHex = "0123456789abcdef";
      s.push_back(kHex[val]);
    }
  }
  if (trim_zeros) {
    size_t pos = 0;
    while (pos + 1 < s.size() && s[pos] == '0') {
      ++pos;
    }
    return s.substr(pos);
  }
  return s;
}

std::string FormatDecimal(const Logic4& v, bool zero_width) {
  if (!v.IsKnown()) {
    bool all_z = true;
    for (uint32_t i = 0; i < v.Width(); ++i) {
      if (v.Bit(i) != Bit4::kZ) {
        all_z = false;
        break;
      }
    }
    return all_z ? "z" : "x";
  }
  std::string s;
  if (v.IsSigned()) {
    const auto wide = v.Resize(64, true).ToU64().value_or(0);
    s = fmt::format("{}", static_cast<int64_t>(wide));
  } else {
    s = fmt::format("{}", v.ToU64().value_or(0));
  }
  (void)zero_width;
  return s;
}

bool MatchesEdge(ir::IrEdge edge, Bit4 old_lsb, Bit4 new_lsb) noexcept {
  switch (edge) {
    case ir::IrEdge::kLevel:
      return true;
    case ir::IrEdge::kPosedge:
      return (old_lsb == Bit4::kZero && new_lsb != Bit4::kZero) ||
             (old_lsb != Bit4::kOne && new_lsb == Bit4::kOne);
    case ir::IrEdge::kNegedge:
      return (old_lsb == Bit4::kOne && new_lsb != Bit4::kOne) ||
             (old_lsb != Bit4::kZero && new_lsb == Bit4::kZero);
    case ir::IrEdge::kEdge:
      return old_lsb != new_lsb;
  }
  return false;
}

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
  std::vector<DirectWrite> direct_writes;
  std::vector<NetDriverWrite> net_writes;

  void Clear() noexcept {
    direct_writes.clear();
    net_writes.clear();
  }
};

}  // namespace

// =============================================================================
// 2. Kernel::Impl — Event Queue, Procedural Continuation Engine & Parallel Wave
// =============================================================================

struct Kernel::Impl {
  // Multi-driver net state: `net_drivers[net_idx][drv_idx]` holds the driver's slice value.
  std::vector<std::vector<Logic4>> net_drivers;

  // Signal -> sensitive processes waiting on it (static continuous/gate + dynamic event waiters).
  std::vector<std::vector<ProcessId>> static_fanout;

  struct DynamicWaiter {
    ProcessId proc = ProcessId::Invalid();
    ir::IrEdge edge = ir::IrEdge::kLevel;
  };
  std::vector<std::vector<DynamicWaiter>> dynamic_waiters;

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
    };
    Kind kind = Kind::kStmt;
    const ir::IrStmt* stmt = nullptr;
    size_t index = 0;            ///< Next statement index in block/task, or phase in `For`/`While`.
    int64_t remaining = 0;       ///< Remaining count for `Repeat` or `CycleDelay` (`##N`).
    uint32_t subprogram_id = 0;  ///< For `kTaskCall`.
    const std::vector<std::optional<ir::IrLvalue>>* out_lvals = nullptr;
    std::vector<Logic4> saved_locals;           ///< Caller locals restored on task return.
    ObjectId saved_this = ObjectId::Invalid();  ///< Caller `this` handle restored on method return.
    SignalId cycle_clk = SignalId::Invalid();
    ir::IrEdge cycle_edge = ir::IrEdge::kPosedge;
  };

  struct ProcRuntime {
    std::vector<ExecFrame> frames;
    std::vector<Logic4> locals;
    bool active = false;
    bool finished = false;
    bool suspended = false;
    bool killed = false;
    bool waiting_event = false;
    bool waiting_delay = false;
    bool queued_active = false;
    ProcessId parent_proc = ProcessId::Invalid();
    uint32_t fork_group_id = 0;
    bool waiting_fork = false;
    uint32_t waiting_fork_group = 0;  ///< 0 = any group (`wait fork`), >0 = specific `fork..join`.
    bool wait_any_mode = false;
    ObjectId current_this = ObjectId::Invalid();
    std::vector<ProcessId> await_waiters;
  };

  std::vector<ProcRuntime> procs;
  HvlHeap hvl_heap;
  std::vector<std::string> string_signals;
  StateBuffer preponed_state;
  std::vector<uint32_t> nba_event_triggers;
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

  struct TimeSlot {
    std::vector<ProcessId> wake_procs;
    std::vector<Kernel::ExternalCallback> ext_callbacks;
  };

  std::deque<ProcessId> active_queue;
  std::deque<ProcessId> inactive_queue;
  std::vector<NbaSignalWrite> nba_signal_queue;
  std::vector<NbaArrayWrite> nba_array_queue;
  std::vector<StrobeEntry> strobe_queue;
  std::vector<Kernel::ExternalCallback> rw_synch_callbacks;
  std::vector<Kernel::ExternalCallback> ro_synch_callbacks;
  std::vector<Kernel::ExternalCallback> next_sim_time_callbacks;
  std::map<uint64_t, TimeSlot> time_wheel;
  std::optional<Error> runtime_error;

  ir::PartitionPlan plan;
  std::vector<SimWriteLog> parallel_logs;
#ifdef SVL_HAS_TASKFLOW
  std::unique_ptr<tf::Executor> executor;
#endif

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

  struct SvaMonitorState {
    uint32_t cycle = 0;
    std::deque<StateBuffer>
        history;  ///< Preponed state snapshots at prior clock ticks (back=prev).
    std::vector<SvaAttempt> attempts;
  };

  std::vector<SvaMonitorState> sva_monitors;
  std::vector<std::vector<uint32_t>> sva_by_clock;
  std::vector<uint32_t> pending_sva_ticks;
  const std::deque<StateBuffer>* active_sva_history_ = nullptr;
  uint64_t assertions_passed = 0;
  uint64_t assertions_failed = 0;
  uint64_t assertions_vacuous = 0;
  uint64_t assertions_covered = 0;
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
  bool stop_requested = false;
  uint64_t delta_count = 0;
  uint32_t current_delta = 0;

  // Local string pool, file I/O descriptors, and positive clocking input-skew history.
  const std::vector<ir::LocalSlotMeta>* current_local_metas_ = nullptr;
  std::unordered_map<uint64_t, std::string> local_string_pool;
  uint64_t next_local_str_id = 1;
  struct OpenFile {
    std::fstream stream;
    std::string mode;
  };
  std::unordered_map<int32_t, std::unique_ptr<OpenFile>> open_files;
  int32_t next_fd = 1;
  std::filesystem::path active_work_dir;
  bool track_clocking_history = false;
  std::vector<std::vector<std::pair<uint64_t, Logic4>>> sig_history;

  void RecordClockingHistory(uint64_t t, const StateBuffer& st) {
    if (!track_clocking_history) {
      return;
    }
    const size_t n = st.SignalCount();
    if (sig_history.size() != n) {
      sig_history.resize(n);
    }
    for (size_t i = 0; i < n; ++i) {
      const auto v = st.ReadEffective(SignalId(static_cast<uint32_t>(i)));
      if (!v.has_value()) {
        continue;
      }
      auto& hist = sig_history[i];
      if (!hist.empty() && hist.back().first == t) {
        hist.back().second = *v;
      } else if (hist.empty() || !EvalCaseEq(hist.back().second, *v, false).IsTrue()) {
        hist.emplace_back(t, *v);
      }
    }
  }

  uint64_t InternLocalString(std::string_view sv) {
    const uint64_t id = next_local_str_id++;
    local_string_pool.emplace(id, std::string(sv));
    return id;
  }

  std::string LookupLocalString(uint64_t id) const {
    const auto it = local_string_pool.find(id);
    return (it != local_string_pool.end()) ? it->second : std::string{};
  }

  int32_t ExecFopen(std::string_view path_str, std::string_view mode_str) {
    std::filesystem::path p(path_str);
    if (p.is_relative() && !active_work_dir.empty()) {
      p = active_work_dir / p;
    }
    std::ios::openmode om = std::ios::out | std::ios::trunc;
    if (mode_str == "r" || mode_str == "rb") {
      om = std::ios::in;
    } else if (mode_str == "r+" || mode_str == "r+b" || mode_str == "rb+") {
      om = std::ios::in | std::ios::out;
    } else if (mode_str == "w" || mode_str == "wb") {
      om = std::ios::out | std::ios::trunc;
    } else if (mode_str == "w+" || mode_str == "w+b" || mode_str == "wb+") {
      om = std::ios::in | std::ios::out | std::ios::trunc;
    } else if (mode_str == "a" || mode_str == "ab") {
      om = std::ios::out | std::ios::app;
    } else if (mode_str == "a+" || mode_str == "a+b" || mode_str == "ab+") {
      om = std::ios::in | std::ios::out | std::ios::app;
    }
    if (mode_str.find('b') != std::string_view::npos) {
      om |= std::ios::binary;
    }
    auto of = std::make_unique<OpenFile>();
    of->mode = std::string(mode_str);
    of->stream.open(p, om);
    if (!of->stream.is_open()) {
      return 0;
    }
    const int32_t fd = next_fd++;
    open_files.emplace(fd, std::move(of));
    return fd;
  }

  int32_t ExecFscanfImpl(const ir::SimDesign& design, int32_t fd, std::string_view fmt_str,
                         const std::vector<std::optional<ir::IrLvalue>>& out_lvals,
                         size_t lval_offset, std::vector<Logic4>& target_locs, uint64_t now) {
    const auto fit = open_files.find(fd);
    if (fit == open_files.end() || !fit->second->stream.is_open()) {
      return -1;
    }
    std::fstream& fs = fit->second->stream;
    if (fs.peek() == std::char_traits<char>::eof()) {
      return -1;
    }
    int32_t matched = 0;
    size_t arg_idx = lval_offset;
    for (size_t i = 0; i < fmt_str.size(); ++i) {
      const char ch = fmt_str[i];
      if (std::isspace(static_cast<unsigned char>(ch)) != 0) {
        fs >> std::ws;
        continue;
      }
      if (ch != '%' || i + 1 >= fmt_str.size()) {
        fs >> std::ws;
        if (fs.peek() == static_cast<unsigned char>(ch)) {
          (void)fs.get();
        }
        continue;
      }
      ++i;
      while (i < fmt_str.size() && std::isdigit(static_cast<unsigned char>(fmt_str[i])) != 0) {
        ++i;
      }
      if (i >= fmt_str.size()) {
        break;
      }
      const char spec = static_cast<char>(std::tolower(static_cast<unsigned char>(fmt_str[i])));
      if (spec == '%') {
        if (fs.peek() == '%') {
          (void)fs.get();
        }
        continue;
      }
      if (arg_idx >= out_lvals.size()) {
        break;
      }
      const std::optional<ir::IrLvalue>& dst = out_lvals[arg_idx++];
      if (spec == 's') {
        std::string tok;
        if (!(fs >> tok)) {
          break;
        }
        if (dst.has_value() && mut_state_for_calls_ != nullptr) {
          CommitBlockingLvalue(design, *mut_state_for_calls_, *dst, Logic4::Zero(dst->width),
                               target_locs, now, current_proc_, std::string_view(tok));
        }
        ++matched;
      } else if (spec == 'c') {
        int cval = fs.get();
        if (cval == std::char_traits<char>::eof()) {
          break;
        }
        if (dst.has_value() && mut_state_for_calls_ != nullptr) {
          CommitBlockingLvalue(design, *mut_state_for_calls_, *dst,
                               Logic4::FromU64(dst->width, static_cast<uint64_t>(cval), false),
                               target_locs, now, current_proc_);
        }
        ++matched;
      } else if (spec == 'd' || spec == 'u' || spec == 'h' || spec == 'x' || spec == 'o' ||
                 spec == 'b') {
        std::string tok;
        if (!(fs >> tok)) {
          break;
        }
        uint32_t w = dst.has_value() ? dst->width : 32u;
        bool sg = dst.has_value() ? dst->is_signed : (spec == 'd');
        Logic4 parsed = Logic4::Zero(w, sg);
        if (spec == 'd') {
          const int64_t v = std::strtoll(tok.c_str(), nullptr, 10);
          parsed = Logic4::FromI64(w, v, sg);
        } else if (spec == 'u') {
          const uint64_t v = std::strtoull(tok.c_str(), nullptr, 10);
          parsed = Logic4::FromU64(w, v, sg);
        } else if (spec == 'h' || spec == 'x') {
          const uint64_t v = std::strtoull(tok.c_str(), nullptr, 16);
          parsed = Logic4::FromU64(w, v, sg);
        } else if (spec == 'o') {
          const uint64_t v = std::strtoull(tok.c_str(), nullptr, 8);
          parsed = Logic4::FromU64(w, v, sg);
        } else if (spec == 'b') {
          const uint64_t v = std::strtoull(tok.c_str(), nullptr, 2);
          parsed = Logic4::FromU64(w, v, sg);
        }
        if (dst.has_value() && mut_state_for_calls_ != nullptr) {
          CommitBlockingLvalue(design, *mut_state_for_calls_, *dst, parsed, target_locs, now,
                               current_proc_);
        }
        ++matched;
      }
    }
    return matched;
  }

  bool PerformCheckedCast(const ir::SimDesign& design, StateBuffer& state,
                          const ir::IrLvalue& dest_lv, const Logic4& src_bits,
                          std::optional<std::string_view> src_str, std::vector<Logic4>& target_locs,
                          uint64_t now, ProcessId driver) {
    // 1. Class handle checked inheritance cast (IEEE 1800-2023 §6.24.2).
    if (dest_lv.hvl_kind == ir::HvlKind::kClassObject && dest_lv.class_id.IsValid()) {
      const auto h = static_cast<uint32_t>(src_bits.ToU64().value_or(0));
      if (h == 0u) {
        // `null` casts cleanly to any class handle.
        CommitBlockingLvalue(design, state, dest_lv, Logic4::Zero(64, false), target_locs, now,
                             driver);
        return true;
      }
      const auto* obj = hvl_heap.GetObject(ObjectId(h));
      if (obj == nullptr) {
        return false;
      }
      ClassId cur = obj->class_id;
      for (uint32_t guard = 0; guard < 64u && cur.IsValid(); ++guard) {
        if (cur == dest_lv.class_id) {
          CommitBlockingLvalue(design, state, dest_lv, src_bits, target_locs, now, driver);
          return true;
        }
        cur = design.classes[cur.Index()].base_class;
      }
      return false;
    }

    // 2. Enum value membership checked cast (IEEE 1800-2023 §6.19.4).
    if (dest_lv.enum_id.has_value() && *dest_lv.enum_id < design.enums.size()) {
      const ir::SimEnumDef& edef = design.enums[*dest_lv.enum_id];
      const Logic4 resized = src_bits.Resize(edef.width, edef.is_signed);
      for (const auto& [mname, mval] : edef.members) {
        (void)mname;
        if (EvalCaseEq(resized, mval, false).IsTrue()) {
          CommitBlockingLvalue(design, state, dest_lv, resized, target_locs, now, driver);
          return true;
        }
      }
      return false;
    }

    // 3. Fallback: assign directly.
    CommitBlockingLvalue(design, state, dest_lv, src_bits, target_locs, now, driver, src_str);
    return true;
  }

  // ===========================================================================
  // Value & Expression Evaluation (Read-Only on `state` for Parallel Safety!)
  // ===========================================================================

  struct EvalVal {
    bool is_string = false;
    bool is_real = false;
    double real_val = 0.0;
    Logic4 logic = Logic4::Zero(1);
    std::string str;
  };

  static double EvalValAsDouble(const EvalVal& v) noexcept {
    if (v.is_real) {
      return v.real_val;
    }
    if (v.logic.IsSigned()) {
      return static_cast<double>(
          static_cast<int64_t>(v.logic.Resize(64, true).ToU64().value_or(0)));
    }
    return static_cast<double>(v.logic.ToU64().value_or(0));
  }

  EvalVal EvalExpr(const ir::SimDesign& design, const StateBuffer& state, const ir::IrExpr& expr,
                   const std::vector<Logic4>& locals, uint64_t now, uint32_t rec_depth,
                   std::optional<uint32_t> ctx_width = std::nullopt) {
    return std::visit(
        [&](const auto& node) -> EvalVal {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, ir::ConstExpr>) {
            if (node.is_real) {
              const auto rv = std::bit_cast<double>(node.value.ToU64().value_or(0));
              return EvalVal{
                  .is_string = false, .is_real = true, .real_val = rv, .logic = node.value};
            }
            if (node.is_unsized_fill && ctx_width.has_value()) {
              return EvalVal{.is_string = false, .logic = FillBits(*ctx_width, node.fill_bit)};
            }
            return EvalVal{.is_string = false, .logic = node.value};
          } else if constexpr (std::is_same_v<T, ir::StringConstExpr>) {
            return EvalVal{.is_string = true, .logic = Logic4::Zero(1), .str = node.value};
          } else if constexpr (std::is_same_v<T, ir::SignalReadExpr>) {
            const ir::SimSignal& meta = design.signals[node.signal.Index()];
            if (meta.hvl_kind == ir::HvlKind::kString) {
              const std::string& sv = (node.signal.Index() < string_signals.size())
                                          ? string_signals[node.signal.Index()]
                                          : std::string{};
              return EvalVal{.is_string = true, .logic = Logic4::Zero(1), .str = sv};
            }
            const auto r = state.ReadEffective(node.signal);
            return EvalVal{.is_string = false, .logic = r.has_value() ? *r : Logic4::AllX(1)};
          } else if constexpr (std::is_same_v<T, ir::LocalReadExpr>) {
            if (node.slot < locals.size()) {
              if (current_local_metas_ != nullptr && node.slot < current_local_metas_->size()) {
                const ir::LocalSlotMeta& lm = (*current_local_metas_)[node.slot];
                if (lm.hvl_kind == ir::HvlKind::kString) {
                  const uint64_t sid = locals[node.slot].ToU64().value_or(0);
                  return EvalVal{
                      .is_string = true, .logic = Logic4::Zero(1), .str = LookupLocalString(sid)};
                }
                if (lm.is_real) {
                  const auto rv = std::bit_cast<double>(locals[node.slot].ToU64().value_or(0));
                  return EvalVal{.is_string = false,
                                 .is_real = true,
                                 .real_val = rv,
                                 .logic = locals[node.slot]};
                }
              }
              return EvalVal{.is_string = false, .logic = locals[node.slot]};
            }
            return EvalVal{.is_string = false, .logic = Logic4::AllX(node.width, node.is_signed)};
          } else if constexpr (std::is_same_v<T, ir::ArrayReadExpr>) {
            const ir::SimArray& arr = design.arrays[node.array.Index()];
            const auto lin =
                EvalArrayLinearIndex(design, state, arr, node.indices, locals, now, rec_depth);
            if (!lin.has_value()) {
              return EvalVal{
                  .is_string = false,
                  .logic = arr.elem_four_state ? Logic4::AllX(arr.elem_width, arr.elem_signed)
                                               : Logic4::Zero(arr.elem_width, arr.elem_signed),
              };
            }
            const auto v = state.ReadArrayElem(node.array, *lin);
            return EvalVal{.is_string = false,
                           .logic = v.has_value() ? *v : Logic4::AllX(arr.elem_width)};
          } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
            const EvalVal op =
                EvalExpr(design, state, *node.operand, locals, now, rec_depth, ctx_width);
            return EvalVal{.is_string = false, .logic = EvalUnary(node.op, op.logic)};
          } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
            const EvalVal l = EvalExpr(design, state, *node.lhs, locals, now, rec_depth);
            const EvalVal r = EvalExpr(design, state, *node.rhs, locals, now, rec_depth);
            if (l.is_string && r.is_string) {
              if (node.op == ir::IrBinaryOp::kEq || node.op == ir::IrBinaryOp::kCaseEq) {
                return EvalVal{.is_string = false, .logic = Bool1(l.str == r.str)};
              }
              if (node.op == ir::IrBinaryOp::kNeq || node.op == ir::IrBinaryOp::kCaseNeq) {
                return EvalVal{.is_string = false, .logic = Bool1(l.str != r.str)};
              }
            }
            if (l.is_real || r.is_real) {
              const double ld = EvalValAsDouble(l);
              const double rd = EvalValAsDouble(r);
              switch (node.op) {
                case ir::IrBinaryOp::kAdd:
                case ir::IrBinaryOp::kSub:
                case ir::IrBinaryOp::kMul:
                case ir::IrBinaryOp::kDiv: {
                  double res = 0.0;
                  if (node.op == ir::IrBinaryOp::kAdd)
                    res = ld + rd;
                  else if (node.op == ir::IrBinaryOp::kSub)
                    res = ld - rd;
                  else if (node.op == ir::IrBinaryOp::kMul)
                    res = ld * rd;
                  else
                    res = (rd != 0.0) ? (ld / rd) : 0.0;
                  return EvalVal{.is_string = false,
                                 .is_real = true,
                                 .real_val = res,
                                 .logic = Logic4::FromU64(64, std::bit_cast<uint64_t>(res), false)};
                }
                case ir::IrBinaryOp::kEq:
                case ir::IrBinaryOp::kCaseEq:
                  return EvalVal{.is_string = false, .logic = Bool1(ld == rd)};
                case ir::IrBinaryOp::kNeq:
                case ir::IrBinaryOp::kCaseNeq:
                  return EvalVal{.is_string = false, .logic = Bool1(ld != rd)};
                case ir::IrBinaryOp::kLt:
                  return EvalVal{.is_string = false, .logic = Bool1(ld < rd)};
                case ir::IrBinaryOp::kLe:
                  return EvalVal{.is_string = false, .logic = Bool1(ld <= rd)};
                case ir::IrBinaryOp::kGt:
                  return EvalVal{.is_string = false, .logic = Bool1(ld > rd)};
                case ir::IrBinaryOp::kGe:
                  return EvalVal{.is_string = false, .logic = Bool1(ld >= rd)};
                default:
                  break;
              }
            }
            return EvalVal{.is_string = false, .logic = EvalBinary(node.op, l.logic, r.logic)};
          } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
            const EvalVal c = EvalExpr(design, state, *node.cond, locals, now, rec_depth);
            if (c.logic.IsKnown()) {
              return EvalExpr(design, state, c.logic.IsTrue() ? *node.then_expr : *node.else_expr,
                              locals, now, rec_depth, ctx_width);
            }
            const EvalVal tv =
                EvalExpr(design, state, *node.then_expr, locals, now, rec_depth, ctx_width);
            const EvalVal ev =
                EvalExpr(design, state, *node.else_expr, locals, now, rec_depth, ctx_width);
            const uint32_t w = std::max(tv.logic.Width(), ev.logic.Width());
            const bool sg = tv.logic.IsSigned() && ev.logic.IsSigned();
            const Logic4 st = tv.logic.Resize(w, sg);
            const Logic4 se = ev.logic.Resize(w, sg);
            Logic4 out(w, sg);
            for (uint32_t b = 0; b < w; ++b) {
              out.SetBit(b, (st.Bit(b) == se.Bit(b)) ? st.Bit(b) : Bit4::kX);
            }
            return EvalVal{.is_string = false, .logic = std::move(out)};
          } else if constexpr (std::is_same_v<T, ir::ConcatIrExpr>) {
            std::vector<EvalVal> evals;
            bool any_str = false;
            for (const ir::IrExprPtr& p : node.parts) {
              EvalVal pv = EvalExpr(design, state, *p, locals, now, rec_depth);
              any_str = any_str || pv.is_string;
              evals.push_back(std::move(pv));
            }
            if (any_str) {
              std::string cat;
              for (const EvalVal& pv : evals) {
                cat += pv.is_string ? pv.str : FormatDecimal(pv.logic, true);
              }
              return EvalVal{.is_string = true, .logic = Logic4::Zero(1), .str = std::move(cat)};
            }
            uint32_t total_w = 0;
            for (const EvalVal& pv : evals) {
              total_w += pv.logic.Width();
            }
            Logic4 out(std::max<uint32_t>(1, total_w), false);
            uint32_t cursor = total_w;
            for (const EvalVal& pv : evals) {
              cursor -= pv.logic.Width();
              for (uint32_t b = 0; b < pv.logic.Width(); ++b) {
                out.SetBit(cursor + b, pv.logic.Bit(b));
              }
            }
            return EvalVal{.is_string = false, .logic = std::move(out)};
          } else if constexpr (std::is_same_v<T, ir::ReplicateIrExpr>) {
            std::vector<Logic4> parts;
            uint32_t unit_w = 0;
            for (const ir::IrExprPtr& p : node.parts) {
              EvalVal pv = EvalExpr(design, state, *p, locals, now, rec_depth);
              unit_w += pv.logic.Width();
              parts.push_back(std::move(pv.logic));
            }
            const uint32_t total_w = std::max<uint32_t>(1, unit_w * node.count);
            Logic4 out(total_w, false);
            uint32_t cursor = unit_w * node.count;
            for (uint32_t rep = 0; rep < node.count; ++rep) {
              for (const Logic4& p : parts) {
                cursor -= p.Width();
                for (uint32_t b = 0; b < p.Width(); ++b) {
                  out.SetBit(cursor + b, p.Bit(b));
                }
              }
            }
            return EvalVal{.is_string = false, .logic = std::move(out)};
          } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
            const EvalVal base = EvalExpr(design, state, *node.base, locals, now, rec_depth);
            const EvalVal idx = EvalExpr(design, state, *node.lsb_expr, locals, now, rec_depth);
            if (!idx.logic.IsKnown()) {
              return EvalVal{.is_string = false,
                             .logic = Logic4::AllX(node.width, node.result_signed)};
            }
            const auto raw_idx = static_cast<int64_t>(
                idx.logic.Resize(64, idx.logic.IsSigned()).ToU64().value_or(0));
            return EvalVal{
                .is_string = false,
                .logic = ExtractSlice(base.logic, raw_idx, node.width, node.result_signed),
            };
          } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
            const std::optional<uint32_t> hint =
                node.target_width > 0 ? std::optional<uint32_t>(node.target_width) : ctx_width;
            const EvalVal op = EvalExpr(design, state, *node.operand, locals, now, rec_depth, hint);
            if (node.to_real) {
              const double rv = EvalValAsDouble(op);
              return EvalVal{.is_string = false,
                             .is_real = true,
                             .real_val = rv,
                             .logic = Logic4::FromU64(64, std::bit_cast<uint64_t>(rv), false)};
            }
            if (node.from_real_to_int && op.is_real) {
              const uint32_t w = node.target_width > 0 ? node.target_width : 32u;
              const bool sg = node.target_signed.value_or(true);
              const auto iv = static_cast<int64_t>(std::llround(op.real_val));
              return EvalVal{.is_string = false, .logic = Logic4::FromI64(w, iv, sg)};
            }
            const uint32_t w = node.target_width > 0 ? node.target_width : op.logic.Width();
            const bool sg = node.target_signed.value_or(op.logic.IsSigned());
            return EvalVal{.is_string = false, .logic = op.logic.Resize(w, sg)};
          } else if constexpr (std::is_same_v<T, ir::SysFuncIrExpr>) {
            switch (node.kind) {
              case ir::SysFuncKind::kTime:
                return EvalVal{.is_string = false, .logic = Logic4::FromU64(64, now, false)};
              case ir::SysFuncKind::kStime:
                return EvalVal{.is_string = false,
                               .logic = Logic4::FromU64(32, now & 0xFFFF'FFFFu, false)};
              case ir::SysFuncKind::kSigned: {
                if (node.args.empty())
                  return EvalVal{};
                const EvalVal a = EvalExpr(design, state, *node.args[0], locals, now, rec_depth);
                return EvalVal{.is_string = false, .logic = a.logic.Resize(a.logic.Width(), true)};
              }
              case ir::SysFuncKind::kUnsigned: {
                if (node.args.empty())
                  return EvalVal{};
                const EvalVal a = EvalExpr(design, state, *node.args[0], locals, now, rec_depth);
                return EvalVal{.is_string = false, .logic = a.logic.Resize(a.logic.Width(), false)};
              }
              case ir::SysFuncKind::kClog2: {
                if (node.args.empty())
                  return EvalVal{};
                const EvalVal a = EvalExpr(design, state, *node.args[0], locals, now, rec_depth);
                const uint64_t v = a.logic.ToU64().value_or(0);
                uint32_t bits = 0;
                if (v > 1u) {
                  uint64_t x = v - 1u;
                  while (x > 0u) {
                    x >>= 1u;
                    ++bits;
                  }
                }
                return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, bits, true)};
              }
              case ir::SysFuncKind::kBits: {
                if (node.args.empty())
                  return EvalVal{};
                const EvalVal a = EvalExpr(design, state, *node.args[0], locals, now, rec_depth);
                return EvalVal{.is_string = false,
                               .logic = Logic4::FromU64(32, a.logic.Width(), true)};
              }
              case ir::SysFuncKind::kOneHot:
              case ir::SysFuncKind::kOneHot0:
              case ir::SysFuncKind::kCountOnes: {
                if (node.args.empty())
                  return EvalVal{};
                const EvalVal a = EvalExpr(design, state, *node.args[0], locals, now, rec_depth);
                uint32_t ones = 0;
                for (uint32_t b = 0; b < a.logic.Width(); ++b) {
                  if (a.logic.Bit(b) == Bit4::kOne) {
                    ++ones;
                  }
                }
                if (node.kind == ir::SysFuncKind::kCountOnes) {
                  return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, ones, true)};
                }
                const bool ok =
                    (node.kind == ir::SysFuncKind::kOneHot) ? (ones == 1u) : (ones <= 1u);
                return EvalVal{.is_string = false, .logic = Bool1(ok)};
              }
              case ir::SysFuncKind::kSformatf: {
                ir::DisplayIrStmt fake;
                fake.kind = ir::DisplayKind::kWrite;
                // Format without trailing newline using FormatDisplay logic.
                std::string formatted = FormatDisplayArgs(design, state, node.args, locals, now);
                return EvalVal{
                    .is_string = true, .logic = Logic4::Zero(1), .str = std::move(formatted)};
              }
              case ir::SysFuncKind::kCast: {
                if (node.args.size() < 2u || node.arg_lvals.empty() ||
                    !node.arg_lvals[0].has_value() || mut_state_for_calls_ == nullptr) {
                  return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
                }
                const EvalVal src_v =
                    EvalExpr(design, state, *node.args[1], locals, now, rec_depth + 1);
                std::vector<Logic4> fallback_locs = locals;
                std::vector<Logic4>& target_locs = (caller_locals_for_calls_ != nullptr)
                                                       ? *caller_locals_for_calls_
                                                       : fallback_locs;
                const bool ok = PerformCheckedCast(
                    design, *mut_state_for_calls_, *node.arg_lvals[0], src_v.logic,
                    src_v.is_string ? std::optional<std::string_view>(src_v.str) : std::nullopt,
                    target_locs, now, current_proc_);
                return EvalVal{.is_string = false,
                               .logic = Logic4::FromU64(32, ok ? 1u : 0u, true)};
              }
              case ir::SysFuncKind::kProcessSelf: {
                const uint64_t ph =
                    current_proc_.IsValid() ? (static_cast<uint64_t>(current_proc_.raw) + 1u) : 0u;
                return EvalVal{.is_string = false, .logic = Logic4::FromU64(64, ph, false)};
              }
              case ir::SysFuncKind::kFopen: {
                if (node.args.empty()) {
                  return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
                }
                const EvalVal pv =
                    EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1);
                std::string mode = "w";
                if (node.args.size() >= 2u) {
                  const EvalVal mv =
                      EvalExpr(design, state, *node.args[1], locals, now, rec_depth + 1);
                  if (mv.is_string && !mv.str.empty()) {
                    mode = mv.str;
                  }
                }
                const int32_t fd = ExecFopen(pv.str, mode);
                return EvalVal{.is_string = false, .logic = Logic4::FromI64(32, fd, true)};
              }
              case ir::SysFuncKind::kFeof: {
                if (node.args.empty()) {
                  return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, 1u, true)};
                }
                const auto fd = static_cast<int32_t>(
                    EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1)
                        .logic.Resize(32, true)
                        .ToU64()
                        .value_or(0));
                const auto fit = open_files.find(fd);
                const bool at_eof = (fit == open_files.end() || !fit->second->stream.is_open() ||
                                     fit->second->stream.peek() == std::char_traits<char>::eof());
                return EvalVal{.is_string = false,
                               .logic = Logic4::FromU64(32, at_eof ? 1u : 0u, true)};
              }
              case ir::SysFuncKind::kFgets: {
                if (node.args.size() < 2u || node.arg_lvals.empty() ||
                    !node.arg_lvals[0].has_value() || mut_state_for_calls_ == nullptr) {
                  return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
                }
                const auto fd = static_cast<int32_t>(
                    EvalExpr(design, state, *node.args[1], locals, now, rec_depth + 1)
                        .logic.Resize(32, true)
                        .ToU64()
                        .value_or(0));
                const auto fit = open_files.find(fd);
                if (fit == open_files.end() || !fit->second->stream.is_open()) {
                  return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
                }
                std::string line;
                if (!std::getline(fit->second->stream, line)) {
                  return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
                }
                if (!fit->second->stream.eof()) {
                  line.push_back('\n');
                }
                std::vector<Logic4> fallback_locs = locals;
                std::vector<Logic4>& target_locs = (caller_locals_for_calls_ != nullptr)
                                                       ? *caller_locals_for_calls_
                                                       : fallback_locs;
                CommitBlockingLvalue(design, *mut_state_for_calls_, *node.arg_lvals[0],
                                     Logic4::Zero(64), target_locs, now, current_proc_,
                                     std::string_view(line));
                return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, line.size(), true)};
              }
              case ir::SysFuncKind::kFscanf: {
                if (node.args.size() < 2u) {
                  return EvalVal{.is_string = false, .logic = Logic4::FromI64(32, -1, true)};
                }
                const auto fd = static_cast<int32_t>(
                    EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1)
                        .logic.Resize(32, true)
                        .ToU64()
                        .value_or(0));
                const EvalVal fmt_v =
                    EvalExpr(design, state, *node.args[1], locals, now, rec_depth + 1);
                std::vector<Logic4> fallback_locs = locals;
                std::vector<Logic4>& target_locs = (caller_locals_for_calls_ != nullptr)
                                                       ? *caller_locals_for_calls_
                                                       : fallback_locs;
                const int32_t n =
                    ExecFscanfImpl(design, fd, fmt_v.str, node.arg_lvals, 2u, target_locs, now);
                return EvalVal{.is_string = false, .logic = Logic4::FromI64(32, n, true)};
              }
              case ir::SysFuncKind::kGetCoverage: {
                double pct = 0.0;
                if (owner_kernel_ != nullptr && owner_kernel_->coverage_ != nullptr) {
                  pct = owner_kernel_->coverage_->GetTotalCoverage();
                }
                return EvalVal{
                    .is_string = false,
                    .logic = Logic4::FromI64(32, static_cast<int64_t>(std::llround(pct)), true),
                };
              }
              case ir::SysFuncKind::kPast: {
                if (node.args.empty()) {
                  return EvalVal{.is_string = false, .logic = Logic4::AllX(1)};
                }
                uint32_t n = 1u;
                if (node.args.size() >= 2u) {
                  const EvalVal nv =
                      EvalExpr(design, state, *node.args[1], locals, now, rec_depth + 1);
                  n = std::max<uint32_t>(1u, static_cast<uint32_t>(nv.logic.ToU64().value_or(1)));
                }
                if (active_sva_history_ != nullptr && !active_sva_history_->empty()) {
                  const size_t hsz = active_sva_history_->size();
                  const size_t idx = (hsz >= n) ? (hsz - n) : 0u;
                  const StateBuffer& past_st = (*active_sva_history_)[idx];
                  return EvalExpr(design, past_st, *node.args[0], locals, now, rec_depth + 1);
                }
                return EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1);
              }
              case ir::SysFuncKind::kRose:
              case ir::SysFuncKind::kFell:
              case ir::SysFuncKind::kStable: {
                if (node.args.empty()) {
                  return EvalVal{.is_string = false, .logic = Bool1(false)};
                }
                const EvalVal cur_v =
                    EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1);
                EvalVal prev_v = cur_v;
                if (active_sva_history_ != nullptr && !active_sva_history_->empty()) {
                  prev_v = EvalExpr(design, active_sva_history_->back(), *node.args[0], locals, now,
                                    rec_depth + 1);
                }
                if (node.kind == ir::SysFuncKind::kStable) {
                  return EvalVal{.is_string = false,
                                 .logic = EvalCaseEq(prev_v.logic, cur_v.logic, false)};
                }
                const Bit4 pb = prev_v.logic.Bit(0);
                const Bit4 cb = cur_v.logic.Bit(0);
                if (node.kind == ir::SysFuncKind::kRose) {
                  return EvalVal{.is_string = false,
                                 .logic = Bool1(pb != Bit4::kOne && cb == Bit4::kOne)};
                }
                return EvalVal{.is_string = false,
                               .logic = Bool1(pb != Bit4::kZero && cb == Bit4::kZero)};
              }
            }
            return EvalVal{};
          } else if constexpr (std::is_same_v<T, ir::FuncCallIrExpr>) {
            return EvalPureOrMutatingFunc(design, state, node, locals, now, rec_depth);
          } else if constexpr (std::is_same_v<T, ir::ThisIrExpr>) {
            const uint32_t raw = current_this_.IsValid() ? current_this_.raw : 0u;
            return EvalVal{.is_string = false, .logic = Logic4::FromU64(64, raw, false)};
          } else if constexpr (std::is_same_v<T, ir::NullIrExpr>) {
            return EvalVal{.is_string = false, .logic = Logic4::Zero(64, false)};
          } else if constexpr (std::is_same_v<T, ir::DollarIrExpr>) {
            // Sentinel `$` (max uint32) interpreted by queue indexing.
            return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, 0xFFFF'FFFFu, false)};
          } else if constexpr (std::is_same_v<T, ir::ScopeHandleIrExpr>) {
            return EvalVal{
                .is_string = false,
                .logic = Logic4::FromU64(64, static_cast<uint64_t>(node.interface_scope.raw) + 1u,
                                         false),
            };
          } else if constexpr (std::is_same_v<T, ir::HvlNewIrExpr>) {
            return EvalHvlNew(design, state, node, locals, now, rec_depth);
          } else if constexpr (std::is_same_v<T, ir::HvlMethodCallIrExpr>) {
            return EvalHvlMethodExpr(design, state, node, locals, now, rec_depth);
          } else if constexpr (std::is_same_v<T, ir::HvlIndexReadIrExpr>) {
            return EvalHvlIndexRead(design, state, node, locals, now, rec_depth);
          } else if constexpr (std::is_same_v<T, ir::ObjFieldReadIrExpr>) {
            return EvalObjFieldRead(design, state, node, locals, now, rec_depth);
          } else if constexpr (std::is_same_v<T, ir::RandomizeIrExpr>) {
            return EvalRandomizeExpr(design, state, node, locals, now, rec_depth);
          } else if constexpr (std::is_same_v<T, ir::CrvModeIrExpr>) {
            return EvalCrvModeExpr(design, state, node, locals, now, rec_depth);
          } else if constexpr (std::is_same_v<T, ir::CovTypeQueryIrExpr>) {
            double pct = 0.0;
            if (owner_kernel_ != nullptr && owner_kernel_->coverage_ != nullptr) {
              pct = owner_kernel_->coverage_->GetTypeCoverage(node.covergroup_type);
            }
            return EvalVal{
                .is_string = false,
                .logic = Logic4::FromI64(32, static_cast<int64_t>(std::llround(pct)), true),
            };
          }
        },
        expr.node);
  }

  std::optional<uint32_t> EvalArrayLinearIndex(const ir::SimDesign& design,
                                               const StateBuffer& state, const ir::SimArray& arr,
                                               const std::vector<ir::IrExprPtr>& idx_exprs,
                                               const std::vector<Logic4>& locals, uint64_t now,
                                               uint32_t rec_depth) {
    if (idx_exprs.size() != arr.dims.size()) {
      return std::nullopt;
    }
    uint32_t linear = 0;
    for (size_t d = 0; d < arr.dims.size(); ++d) {
      const EvalVal iv = EvalExpr(design, state, *idx_exprs[d], locals, now, rec_depth);
      if (!iv.logic.IsKnown()) {
        return std::nullopt;
      }
      const auto idx_i64 =
          static_cast<int64_t>(iv.logic.Resize(64, iv.logic.IsSigned()).ToU64().value_or(0));
      const auto norm = arr.NormalizeIndex(d, idx_i64);
      if (!norm.has_value()) {
        return std::nullopt;
      }
      linear = linear * arr.dims[d].count + *norm;
    }
    return linear;
  }

  /// Evaluates a function call cleanly. When called from a parallel worker (`mut_state ==
  /// nullptr`), only pure combinational reads are performed; when called from procedural context,
  /// `output` / `inout` / `ref` arguments and `static` locals update live state!
  StateBuffer* mut_state_for_calls_ = nullptr;
  std::vector<Logic4>* caller_locals_for_calls_ = nullptr;
  Kernel* owner_kernel_ = nullptr;
  ProcessId current_proc_ = ProcessId::Invalid();
  ObjectId current_this_ = ObjectId::Invalid();

  EvalVal EvalHvlNew(const ir::SimDesign& design, const StateBuffer& state,
                     const ir::HvlNewIrExpr& ne, const std::vector<Logic4>& locals, uint64_t now,
                     uint32_t rec_depth) {
    if (ne.kind == ir::HvlKind::kSemaphore) {
      int64_t keys = 0;
      if (ne.size_or_bound != nullptr) {
        const EvalVal kv = EvalExpr(design, state, *ne.size_or_bound, locals, now, rec_depth);
        keys = static_cast<int64_t>(kv.logic.Resize(64, kv.logic.IsSigned()).ToU64().value_or(0));
      }
      const uint32_t h = hvl_heap.AllocSemaphore(keys);
      return EvalVal{.is_string = false, .logic = Logic4::FromU64(64, h, false)};
    }
    if (ne.kind == ir::HvlKind::kMailbox) {
      uint32_t bound = 0;
      if (ne.size_or_bound != nullptr) {
        const EvalVal bv = EvalExpr(design, state, *ne.size_or_bound, locals, now, rec_depth);
        bound = static_cast<uint32_t>(bv.logic.ToU64().value_or(0));
      }
      const uint32_t h = hvl_heap.AllocMailbox(bound);
      return EvalVal{.is_string = false, .logic = Logic4::FromU64(64, h, false)};
    }
    if (ne.kind == ir::HvlKind::kDynArray) {
      uint32_t sz = 0;
      if (ne.size_or_bound != nullptr) {
        const EvalVal sv = EvalExpr(design, state, *ne.size_or_bound, locals, now, rec_depth);
        sz = static_cast<uint32_t>(sv.logic.ToU64().value_or(0));
      }
      const uint32_t h = hvl_heap.AllocDynArray(32, true, false);
      if (auto* da = hvl_heap.GetDynArray(h); da != nullptr) {
        da->elems.resize(sz, HvlValue::FromLogic(Logic4::Zero(32, true)));
      }
      return EvalVal{.is_string = false, .logic = Logic4::FromU64(64, h, false)};
    }
    if (ne.kind == ir::HvlKind::kClassObject && ne.class_id.IsValid() &&
        ne.class_id.Index() < design.classes.size()) {
      const ir::SimClassDef& cdef = design.classes[ne.class_id.Index()];
      const ObjectId oid = hvl_heap.AllocObject(ne.class_id, cdef.fields.size());
      if (auto* obj = hvl_heap.GetObject(oid); obj != nullptr) {
        for (size_t i = 0; i < cdef.fields.size(); ++i) {
          if (cdef.fields[i].is_array) {
            const uint32_t dh = hvl_heap.AllocDynArray(cdef.fields[i].elem_width,
                                                       cdef.fields[i].elem_signed, false);
            if (cdef.fields[i].fixed_array_size > 0u) {
              if (auto* da = hvl_heap.GetDynArray(dh); da != nullptr) {
                da->elems.resize(cdef.fields[i].fixed_array_size,
                                 HvlValue::FromLogic(Logic4::Zero(cdef.fields[i].elem_width,
                                                                  cdef.fields[i].elem_signed)));
              }
            }
            // Re-fetch obj after potential vector growth (AllocDynArray touches dyn_arrays_, not
            // objects_)
            obj->fields[i] = HvlValue::FromHandle(dh);
          } else {
            obj->fields[i] = HvlValue::FromLogic(cdef.fields[i].init_val);
          }
        }
      }
      if (cdef.constructor_id.has_value()) {
        const ObjectId saved = current_this_;
        current_this_ = oid;
        ir::FuncCallIrExpr ctor;
        ctor.subprogram_id = *cdef.constructor_id;
        for (const ir::IrExprPtr& a : ne.args) {
          const EvalVal av = EvalExpr(design, state, *a, locals, now, rec_depth + 1);
          ctor.args.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
              .node = av.is_string ? ir::IrExprVariant(ir::StringConstExpr{.value = av.str})
                                   : ir::IrExprVariant(ir::ConstExpr{.value = av.logic}),
              .loc = a->loc,
          }));
        }
        (void)EvalPureOrMutatingFunc(design, state, ctor, locals, now, rec_depth + 1);
        current_this_ = saved;
      }
      return EvalVal{.is_string = false, .logic = Logic4::FromU64(64, oid.raw, false)};
    }
    if (ne.kind == ir::HvlKind::kCovergroup && ne.covergroup_id.has_value() &&
        *ne.covergroup_id < design.covergroups.size()) {
      if (owner_kernel_ == nullptr || owner_kernel_->coverage_ == nullptr) {
        runtime_error = Error::Make(
            ErrorCode::kUnsupportedConstruct,
            "covergroup instantiation requires a CoverageCollector (disabled in --sim-only mode "
            "or built with SVL_ENABLE_FC4SC=OFF)",
            SourceLoc::Unknown());
        stop_requested = true;
        return EvalVal{.is_string = false, .logic = Logic4::Zero(64, false)};
      }
      const ir::SimCovergroup& scg = design.covergroups[*ne.covergroup_id];
      const std::string iname = ne.inst_name.empty() ? scg.name : ne.inst_name;
      auto inst_res = owner_kernel_->coverage_->Instantiate(scg.name, iname);
      if (!inst_res.has_value()) {
        runtime_error = std::move(inst_res).error();
        stop_requested = true;
        return EvalVal{.is_string = false, .logic = Logic4::Zero(64, false)};
      }
      const uint32_t cg_h =
          hvl_heap.AllocCovergroup(*ne.covergroup_id, *inst_res, current_this_, iname);
      if (!scg.event_sensitivity.empty()) {
        event_cov_triggers.push_back(
            EventCovTrigger{.cg_handle = cg_h, .cg_id = *ne.covergroup_id});
      }
      return EvalVal{.is_string = false, .logic = Logic4::FromU64(64, cg_h, false)};
    }
    return EvalVal{.is_string = false, .logic = Logic4::Zero(64, false)};
  }

  ir::HvlKind InferReceiverHvlKind(const ir::SimDesign& design, const ir::IrExpr& recv) const {
    if (const auto* sr = std::get_if<ir::SignalReadExpr>(&recv.node); sr != nullptr) {
      return design.signals[sr->signal.Index()].hvl_kind;
    }
    if (const auto* lr = std::get_if<ir::LocalReadExpr>(&recv.node); lr != nullptr) {
      if (current_local_metas_ != nullptr && lr->slot < current_local_metas_->size()) {
        return (*current_local_metas_)[lr->slot].hvl_kind;
      }
    }
    if (std::holds_alternative<ir::ThisIrExpr>(recv.node)) {
      return ir::HvlKind::kClassObject;
    }
    if (const auto* sf = std::get_if<ir::SysFuncIrExpr>(&recv.node);
        sf != nullptr && sf->kind == ir::SysFuncKind::kProcessSelf) {
      return ir::HvlKind::kProcess;
    }
    if (const auto* of = std::get_if<ir::ObjFieldReadIrExpr>(&recv.node); of != nullptr) {
      for (const ir::SimClassDef& cdef : design.classes) {
        if (const auto fit = cdef.field_index.find(of->field_name); fit != cdef.field_index.end()) {
          if (cdef.fields[fit->second].hvl_kind != ir::HvlKind::kNone) {
            return cdef.fields[fit->second].hvl_kind;
          }
        }
      }
    }
    return ir::HvlKind::kNone;
  }

  std::optional<uint32_t> InferReceiverEnumId(const ir::SimDesign& design,
                                              const ir::IrExpr& recv) const {
    if (const auto* sr = std::get_if<ir::SignalReadExpr>(&recv.node); sr != nullptr) {
      return design.signals[sr->signal.Index()].enum_id;
    }
    if (const auto* lr = std::get_if<ir::LocalReadExpr>(&recv.node); lr != nullptr) {
      if (current_local_metas_ != nullptr && lr->slot < current_local_metas_->size()) {
        return (*current_local_metas_)[lr->slot].enum_id;
      }
    }
    return std::nullopt;
  }

  EvalVal EvalHvlIndexRead(const ir::SimDesign& design, const StateBuffer& state,
                           const ir::HvlIndexReadIrExpr& rd, const std::vector<Logic4>& locals,
                           uint64_t now, uint32_t rec_depth) {
    uint32_t h = 0u;
    if (rd.handle_expr != nullptr) {
      const EvalVal hv = EvalExpr(design, state, *rd.handle_expr, locals, now, rec_depth + 1);
      h = static_cast<uint32_t>(hv.logic.ToU64().value_or(0));
    } else if (rd.handle_sig.IsValid()) {
      h = static_cast<uint32_t>(
          state.ReadEffective(rd.handle_sig).value_or(Logic4::Zero(64)).ToU64().value_or(0));
    } else if (rd.local_slot.has_value() && *rd.local_slot < locals.size()) {
      h = static_cast<uint32_t>(locals[*rd.local_slot].ToU64().value_or(0));
    }
    const EvalVal kv = EvalExpr(design, state, *rd.key_expr, locals, now, rec_depth);

    if (rd.kind == ir::HvlKind::kQueue) {
      if (const auto* q = hvl_heap.GetQueue(h); q != nullptr && !q->elems.empty()) {
        const uint64_t idx = kv.logic.ToU64().value_or(0);
        const size_t pos =
            (idx == 0xFFFF'FFFFu) ? (q->elems.size() - 1u) : static_cast<size_t>(idx);
        if (pos < q->elems.size()) {
          const HvlValue& e = q->elems[pos];
          return EvalVal{.is_string = e.is_string, .logic = e.bits, .str = e.str};
        }
      }
      return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
    }
    if (rd.kind == ir::HvlKind::kDynArray) {
      if (const auto* da = hvl_heap.GetDynArray(h); da != nullptr) {
        const auto pos = static_cast<size_t>(kv.logic.ToU64().value_or(0));
        if (pos < da->elems.size()) {
          const HvlValue& e = da->elems[pos];
          return EvalVal{.is_string = e.is_string, .logic = e.bits, .str = e.str};
        }
      }
      return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
    }
    if (rd.kind == ir::HvlKind::kAssocArray) {
      if (const auto* aa = hvl_heap.GetAssocArray(h); aa != nullptr) {
        if (aa->key_is_string) {
          if (const auto it = aa->str_map.find(kv.str); it != aa->str_map.end()) {
            return EvalVal{
                .is_string = it->second.is_string, .logic = it->second.bits, .str = it->second.str};
          }
        } else {
          const auto key =
              static_cast<int64_t>(kv.logic.Resize(64, kv.logic.IsSigned()).ToU64().value_or(0));
          if (const auto it = aa->int_map.find(key); it != aa->int_map.end()) {
            return EvalVal{
                .is_string = it->second.is_string, .logic = it->second.bits, .str = it->second.str};
          }
        }
      }
      return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
    }
    return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
  }

  EvalVal EvalObjFieldRead(const ir::SimDesign& design, const StateBuffer& state,
                           const ir::ObjFieldReadIrExpr& rd, const std::vector<Logic4>& locals,
                           uint64_t now, uint32_t rec_depth) {
    const EvalVal base = EvalExpr(design, state, *rd.obj_expr, locals, now, rec_depth);
    const auto raw_handle = static_cast<uint32_t>(base.logic.ToU64().value_or(0));
    const ir::HvlKind rkind = InferReceiverHvlKind(design, *rd.obj_expr);

    // Virtual interface or clocking block (`ScopeHandleIrExpr` or `kVirtualInterface`)!
    if (std::holds_alternative<ir::ScopeHandleIrExpr>(rd.obj_expr->node) ||
        rkind == ir::HvlKind::kVirtualInterface) {
      if (raw_handle > 0u && (raw_handle - 1u) < design.scopes.size()) {
        const ir::SimScope& sc = design.scopes[raw_handle - 1u];
        for (SignalId sid : sc.signals) {
          if (design.signals[sid.Index()].name == rd.field_name) {
            if (rd.input_skew > 0 && track_clocking_history && sid.Index() < sig_history.size() &&
                !sig_history[sid.Index()].empty()) {
              const uint64_t sample_t = (now >= rd.input_skew) ? (now - rd.input_skew) : 0u;
              const auto& hist = sig_history[sid.Index()];
              Logic4 sampled = hist.front().second;
              for (const auto& [ht, hv] : hist) {
                if (ht <= sample_t) {
                  sampled = hv;
                } else {
                  break;
                }
              }
              return EvalVal{.is_string = false, .logic = std::move(sampled)};
            }
            const StateBuffer& src_buf =
                (rd.preponed_sample && preponed_state.SignalCount() == state.SignalCount())
                    ? preponed_state
                    : state;
            return EvalVal{
                .is_string = false,
                .logic = src_buf.ReadEffective(sid).value_or(Logic4::AllX(1)),
            };
          }
        }
      }
      return EvalVal{.is_string = false, .logic = Logic4::AllX(1)};
    }

    // Class object field read (`this.x` / `obj.x`).
    if (const auto* obj = hvl_heap.GetObject(ObjectId(raw_handle)); obj != nullptr) {
      const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
      if (const auto fit = cdef.field_index.find(rd.field_name); fit != cdef.field_index.end()) {
        const HvlValue& fv = obj->fields[fit->second];
        return EvalVal{.is_string = fv.is_string, .logic = fv.bits, .str = fv.str};
      }
    }
    return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
  }

  EvalVal EvalHvlMethodExpr(const ir::SimDesign& design, const StateBuffer& state,
                            const ir::HvlMethodCallIrExpr& mc, const std::vector<Logic4>& locals,
                            uint64_t now, uint32_t rec_depth) {
    const EvalVal recv = EvalExpr(design, state, *mc.receiver, locals, now, rec_depth);
    const ir::HvlKind rkind = InferReceiverHvlKind(design, *mc.receiver);
    const auto h = static_cast<uint32_t>(recv.logic.ToU64().value_or(0));

    // Enum methods (IEEE 1800-2023 §6.19.5: first, last, next, prev, num, name)
    if (const auto eid = InferReceiverEnumId(design, *mc.receiver);
        eid.has_value() && *eid < design.enums.size()) {
      const ir::SimEnumDef& edef = design.enums[*eid];
      if (!edef.members.empty()) {
        if (mc.method == "first") {
          return EvalVal{.is_string = false, .logic = edef.members.front().second};
        }
        if (mc.method == "last") {
          return EvalVal{.is_string = false, .logic = edef.members.back().second};
        }
        if (mc.method == "num") {
          return EvalVal{.is_string = false,
                         .logic = Logic4::FromU64(32, edef.members.size(), true)};
        }
        const Logic4 cur = recv.logic.Resize(edef.width, edef.is_signed);
        std::optional<size_t> cur_idx;
        for (size_t i = 0; i < edef.members.size(); ++i) {
          if (EvalCaseEq(cur, edef.members[i].second, false).IsTrue()) {
            cur_idx = i;
            break;
          }
        }
        if (mc.method == "name") {
          return EvalVal{
              .is_string = true,
              .logic = Logic4::Zero(1),
              .str = cur_idx.has_value() ? edef.members[*cur_idx].first : std::string{},
          };
        }
        if (mc.method == "next" || mc.method == "prev") {
          int64_t step = 1;
          if (!mc.args.empty()) {
            const EvalVal sv = EvalExpr(design, state, *mc.args[0], locals, now, rec_depth + 1);
            step =
                static_cast<int64_t>(sv.logic.Resize(64, sv.logic.IsSigned()).ToU64().value_or(1));
          }
          if (!cur_idx.has_value()) {
            return EvalVal{.is_string = false, .logic = edef.members.front().second};
          }
          const auto n = static_cast<int64_t>(edef.members.size());
          const int64_t delta = (mc.method == "next") ? step : -step;
          int64_t next_idx = (static_cast<int64_t>(*cur_idx) + delta) % n;
          if (next_idx < 0) {
            next_idx += n;
          }
          return EvalVal{.is_string = false,
                         .logic = edef.members[static_cast<size_t>(next_idx)].second};
        }
      }
    }

    // `process::self()` status method (IEEE 1800-2023 §9.7)
    if (rkind == ir::HvlKind::kProcess && mc.method == "status") {
      int64_t st_code = 0;  // FINISHED
      if (h > 0u && (h - 1u) < procs.size()) {
        const ProcRuntime& target = procs[h - 1u];
        if (target.killed) {
          st_code = 4;  // KILLED
        } else if (target.finished) {
          st_code = 0;  // FINISHED
        } else if (target.suspended) {
          st_code = 3;  // SUSPENDED
        } else if (ProcessId(h - 1u) == current_proc_) {
          st_code = 1;  // RUNNING
        } else {
          st_code = 2;  // WAITING
        }
      }
      return EvalVal{.is_string = false, .logic = Logic4::FromI64(32, st_code, true)};
    }

    // String methods (IEEE 1800 §6.16)
    if (recv.is_string || rkind == ir::HvlKind::kString) {
      if (mc.method == "len") {
        return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, recv.str.size(), true)};
      }
      if (mc.method == "toupper") {
        std::string s = recv.str;
        for (char& c : s)
          c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        return EvalVal{.is_string = true, .logic = Logic4::Zero(1), .str = std::move(s)};
      }
      if (mc.method == "tolower") {
        std::string s = recv.str;
        for (char& c : s)
          c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return EvalVal{.is_string = true, .logic = Logic4::Zero(1), .str = std::move(s)};
      }
      if (mc.method == "substr" && mc.args.size() >= 2) {
        const auto i = static_cast<size_t>(
            EvalExpr(design, state, *mc.args[0], locals, now, rec_depth).logic.ToU64().value_or(0));
        const auto j = static_cast<size_t>(
            EvalExpr(design, state, *mc.args[1], locals, now, rec_depth).logic.ToU64().value_or(0));
        if (i <= j && j < recv.str.size()) {
          return EvalVal{
              .is_string = true, .logic = Logic4::Zero(1), .str = recv.str.substr(i, j - i + 1u)};
        }
        return EvalVal{.is_string = true, .logic = Logic4::Zero(1), .str = {}};
      }
      if (mc.method == "atoi") {
        return EvalVal{
            .is_string = false,
            .logic = Logic4::FromI64(32, std::strtoll(recv.str.c_str(), nullptr, 10), true)};
      }
    }

    // Covergroup methods (`get_inst_coverage`, `get_coverage`, `sample`, `start`, `stop`)
    if (rkind == ir::HvlKind::kCovergroup) {
      const auto* cg_slot = hvl_heap.GetCovergroup(h);
      if (cg_slot != nullptr && owner_kernel_ != nullptr && owner_kernel_->coverage_ != nullptr &&
          cg_slot->covergroup_id < design.covergroups.size()) {
        const ir::SimCovergroup& scg = design.covergroups[cg_slot->covergroup_id];
        if (mc.method == "get_inst_coverage") {
          const double pct = owner_kernel_->coverage_->GetInstCoverage(cg_slot->collector_handle);
          return EvalVal{
              .is_string = false,
              .logic = Logic4::FromI64(32, static_cast<int64_t>(std::llround(pct)), true)};
        }
        if (mc.method == "get_coverage") {
          const double pct = owner_kernel_->coverage_->GetTypeCoverage(scg.name);
          return EvalVal{
              .is_string = false,
              .logic = Logic4::FromI64(32, static_cast<int64_t>(std::llround(pct)), true)};
        }
        if (mc.method == "sample") {
          SampleCovergroupInstance(design, state, h, mc.args, locals, now, rec_depth + 1);
          return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
        }
        if (mc.method == "start") {
          owner_kernel_->coverage_->Start(cg_slot->collector_handle);
          return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
        }
        if (mc.method == "stop") {
          owner_kernel_->coverage_->Stop(cg_slot->collector_handle);
          return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
        }
      }
      return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
    }

    // Event `.triggered` (IEEE 1800 §15.5.3)
    if (rkind == ir::HvlKind::kEvent && mc.method == "triggered") {
      const auto* ev = hvl_heap.GetEvent(h);
      const bool trig =
          (ev != nullptr && ev->last_triggered_time.has_value() && *ev->last_triggered_time == now);
      return EvalVal{.is_string = false, .logic = Bool1(trig)};
    }

    // Semaphore `.try_get(n)`
    if (rkind == ir::HvlKind::kSemaphore && mc.method == "try_get") {
      int64_t n = 1;
      if (!mc.args.empty()) {
        n = static_cast<int64_t>(
            EvalExpr(design, state, *mc.args[0], locals, now, rec_depth).logic.ToU64().value_or(1));
      }
      if (auto* sem = hvl_heap.GetSemaphore(h); sem != nullptr && sem->keys >= n) {
        sem->keys -= n;
        return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, 1, true)};
      }
      return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
    }

    // Mailbox `.num()`, `.try_put()`, `.try_get()`, `.try_peek()`
    if (rkind == ir::HvlKind::kMailbox) {
      auto* mb = hvl_heap.GetMailbox(h);
      if (mb == nullptr)
        return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
      if (mc.method == "num") {
        return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, mb->queue.size(), true)};
      }
      if (mc.method == "try_put" && !mc.args.empty()) {
        if (mb->bound == 0u || mb->queue.size() < mb->bound) {
          const EvalVal item = EvalExpr(design, state, *mc.args[0], locals, now, rec_depth);
          mb->queue.push_back(item.is_string ? HvlValue::FromString(item.str)
                                             : HvlValue::FromLogic(item.logic));
          if (!mb->get_waiters.empty()) {
            const ProcessId w = mb->get_waiters.front();
            mb->get_waiters.pop_front();
            EnqueueActive(w);
          }
          return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, 1, true)};
        }
        return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
      }
      if ((mc.method == "try_get" || mc.method == "try_peek") && !mc.arg_lvals.empty()) {
        if (!mb->queue.empty()) {
          const HvlValue val = mb->queue.front();
          if (mc.method == "try_get") {
            mb->queue.pop_front();
            if (!mb->put_waiters.empty()) {
              const ProcessId w = mb->put_waiters.front();
              mb->put_waiters.pop_front();
              EnqueueActive(w);
            }
          }
          const std::optional<ir::IrLvalue>& dst = mc.arg_lvals[0];
          if (dst.has_value() && mut_state_for_calls_ != nullptr) {
            std::vector<Logic4> tmp_locs = locals;
            std::vector<Logic4>& target_locs =
                (caller_locals_for_calls_ != nullptr) ? *caller_locals_for_calls_ : tmp_locs;
            CommitBlockingLvalue(design, *mut_state_for_calls_, *dst, val.bits, target_locs, now,
                                 current_proc_);
          }
          return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, 1, true)};
        }
        return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
      }
    }

    // Queue methods (`size`, `pop_front`, `pop_back`)
    if (rkind == ir::HvlKind::kQueue) {
      auto* q = hvl_heap.GetQueue(h);
      if (q == nullptr)
        return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
      if (mc.method == "size") {
        return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, q->elems.size(), true)};
      }
      if (mc.method == "pop_front" && !q->elems.empty()) {
        HvlValue v = std::move(q->elems.front());
        q->elems.pop_front();
        return EvalVal{
            .is_string = v.is_string, .logic = std::move(v.bits), .str = std::move(v.str)};
      }
      if (mc.method == "pop_back" && !q->elems.empty()) {
        HvlValue v = std::move(q->elems.back());
        q->elems.pop_back();
        return EvalVal{
            .is_string = v.is_string, .logic = std::move(v.bits), .str = std::move(v.str)};
      }
    }

    // Dynamic array `.size()`
    if (rkind == ir::HvlKind::kDynArray && mc.method == "size") {
      const auto* da = hvl_heap.GetDynArray(h);
      const size_t sz = (da != nullptr) ? da->elems.size() : 0u;
      return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, sz, true)};
    }

    // Associative array `.num()`, `.size()`, `.exists(k)`
    if (rkind == ir::HvlKind::kAssocArray) {
      const auto* aa = hvl_heap.GetAssocArray(h);
      if (aa == nullptr)
        return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
      if (mc.method == "num" || mc.method == "size") {
        const size_t n = aa->key_is_string ? aa->str_map.size() : aa->int_map.size();
        return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, n, true)};
      }
      if (mc.method == "exists" && !mc.args.empty()) {
        const EvalVal kv = EvalExpr(design, state, *mc.args[0], locals, now, rec_depth);
        bool found = false;
        if (aa->key_is_string) {
          found = aa->str_map.contains(kv.str);
        } else {
          const auto key =
              static_cast<int64_t>(kv.logic.Resize(64, kv.logic.IsSigned()).ToU64().value_or(0));
          found = aa->int_map.contains(key);
        }
        return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, found ? 1u : 0u, true)};
      }
    }

    // OOP Class virtual method call (`obj.compute(...)`)!
    if (const auto* obj = hvl_heap.GetObject(ObjectId(h)); obj != nullptr) {
      const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
      if (const auto mit = cdef.vtable.find(mc.method); mit != cdef.vtable.end()) {
        const ObjectId saved = current_this_;
        current_this_ = ObjectId(h);
        ir::FuncCallIrExpr call;
        call.subprogram_id = mit->second;
        for (const ir::IrExprPtr& a : mc.args) {
          const EvalVal av = EvalExpr(design, state, *a, locals, now, rec_depth + 1);
          call.args.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
              .node = av.is_string ? ir::IrExprVariant(ir::StringConstExpr{.value = av.str})
                                   : ir::IrExprVariant(ir::ConstExpr{.value = av.logic}),
              .loc = a->loc,
          }));
        }
        const EvalVal res = EvalPureOrMutatingFunc(design, state, call, locals, now, rec_depth + 1);
        current_this_ = saved;
        return res;
      }
    }

    return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
  }

  void SampleCovergroupInstance(const ir::SimDesign& design, const StateBuffer& state,
                                uint32_t cg_handle, const std::vector<ir::IrExprPtr>& args,
                                const std::vector<Logic4>& caller_locals, uint64_t now,
                                uint32_t rec_depth) {
    if (owner_kernel_ == nullptr || owner_kernel_->coverage_ == nullptr) {
      return;
    }
    const auto* slot = hvl_heap.GetCovergroup(cg_handle);
    if (slot == nullptr || slot->covergroup_id >= design.covergroups.size()) {
      return;
    }
    const ir::SimCovergroup& scg = design.covergroups[slot->covergroup_id];
    std::vector<Logic4> cg_locals;
    cg_locals.reserve(scg.sample_arg_slots.size());
    for (size_t i = 0; i < scg.sample_arg_slots.size(); ++i) {
      if (i < args.size()) {
        const EvalVal av = EvalExpr(design, state, *args[i], caller_locals, now, rec_depth + 1);
        cg_locals.push_back(
            av.logic.Resize(scg.sample_arg_slots[i].width, scg.sample_arg_slots[i].is_signed));
      } else {
        cg_locals.push_back(scg.sample_arg_slots[i].init_val);
      }
    }

    const ObjectId saved_this = current_this_;
    const auto* saved_lmeta = current_local_metas_;
    if (slot->owner_obj.IsValid()) {
      current_this_ = slot->owner_obj;
    }
    current_local_metas_ = &scg.sample_arg_slots;

    std::vector<SamplePointValue> vals;
    vals.reserve(scg.runtime_coverpoints.size());
    for (const ir::SimCoverpointRuntime& cp : scg.runtime_coverpoints) {
      SamplePointValue sp;
      sp.coverpoint_name = cp.name;
      sp.is_signed = cp.is_signed;
      if (cp.iff_expr != nullptr) {
        const EvalVal iv = EvalExpr(design, state, *cp.iff_expr, cg_locals, now, rec_depth + 1);
        sp.iff_pass = iv.logic.IsTrue();
      }
      if (sp.iff_pass && cp.expr != nullptr) {
        const EvalVal ev = EvalExpr(design, state, *cp.expr, cg_locals, now, rec_depth + 1);
        sp.has_xz = !ev.logic.IsKnown();
        if (!sp.has_xz) {
          const Logic4 sized = ev.logic.Resize(cp.width, cp.is_signed);
          if (cp.is_signed) {
            sp.signed_val = static_cast<int64_t>(sized.Resize(64, true).ToU64().value_or(0));
            sp.unsigned_val = static_cast<uint64_t>(sp.signed_val);
          } else {
            sp.unsigned_val = sized.ToU64().value_or(0);
            sp.signed_val = static_cast<int64_t>(sp.unsigned_val);
          }
        }
      }
      vals.push_back(std::move(sp));
    }

    current_this_ = saved_this;
    current_local_metas_ = saved_lmeta;

    auto res = owner_kernel_->coverage_->Sample(slot->collector_handle, now, vals);
    if (!res.has_value()) {
      runtime_error = std::move(res).error();
      stop_requested = true;
      return;
    }
    for (IllegalBinHit& hit : *res) {
      if (owner_kernel_->hook_ != nullptr) {
        owner_kernel_->hook_->OnIllegalBinHit(hit);
      }
      illegal_bin_hits.push_back(std::move(hit));
    }
  }

  void ExecCovDbStmt(const ir::SimDesign& design, const StateBuffer& state,
                     const ir::CovDbIrStmt& stmt, const std::vector<Logic4>& locals, uint64_t now,
                     uint32_t rec_depth) {
    if (owner_kernel_ == nullptr || owner_kernel_->coverage_ == nullptr ||
        stmt.path_expr == nullptr) {
      return;
    }
    const EvalVal pv = EvalExpr(design, state, *stmt.path_expr, locals, now, rec_depth + 1);
    const std::string path = pv.str;
    if (stmt.is_load) {
      auto res = owner_kernel_->coverage_->LoadUcis(path);
      if (!res.has_value()) {
        runtime_error = std::move(res).error();
        stop_requested = true;
      }
    } else {
      auto st = owner_kernel_->coverage_->SetDbName(path);
      if (!st.has_value()) {
        runtime_error = std::move(st).error();
        stop_requested = true;
      }
    }
  }

  EvalVal EvalRandomizeExpr(const ir::SimDesign& design, const StateBuffer& state,
                            const ir::RandomizeIrExpr& re, const std::vector<Logic4>& locals,
                            uint64_t now, uint32_t rec_depth) {
    if (owner_kernel_ == nullptr || owner_kernel_->solver_ == nullptr) {
      runtime_error = Error::Make(
          ErrorCode::kUnsupportedConstruct,
          "randomize() invoked without a ConstraintSolver attached (disabled in --sim-only mode "
          "or built with SVL_ENABLE_CRAVE=OFF)",
          re.receiver != nullptr ? re.receiver->loc : SourceLoc::Unknown());
      stop_requested = true;
      return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
    }
    ConstraintSolver& solver = *owner_kernel_->solver_;

    SolveRequest req;
    if (re.inline_constraint.has_value()) {
      req.inline_constraints.push_back(*re.inline_constraint);
    }
    for (const auto& [cap_name, cap_expr] : re.captured_state) {
      const EvalVal cv = EvalExpr(design, state, *cap_expr, locals, now, rec_depth + 1);
      req.state_values.insert_or_assign(cap_name, cv.logic);
    }

    if (re.is_std_randomize) {
      req.class_id = ClassId::Invalid();
      req.object_id = ObjectId::Invalid();
      req.adhoc_fields = re.std_target_decls;
      auto res = solver.Solve(req);
      if (!res.has_value()) {
        runtime_error = std::move(res).error();
        stop_requested = true;
        return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
      }
      if (!res->sat) {
        return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
      }
      if (mut_state_for_calls_ != nullptr) {
        std::vector<Logic4> tmp_locs = locals;
        std::vector<Logic4>& target_locs =
            (caller_locals_for_calls_ != nullptr) ? *caller_locals_for_calls_ : tmp_locs;
        for (size_t i = 0; i < re.std_targets.size() && i < re.std_target_names.size(); ++i) {
          if (const auto ait = res->assignments.find(re.std_target_names[i]);
              ait != res->assignments.end()) {
            CommitBlockingLvalue(design, *mut_state_for_calls_, re.std_targets[i], ait->second,
                                 target_locs, now, current_proc_);
          }
        }
      }
      return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, 1u, true)};
    }

    // Class object `obj.randomize() [with { ... }]` (IEEE 1800-2023 §18.6)
    const EvalVal rv = EvalExpr(design, state, *re.receiver, locals, now, rec_depth + 1);
    const auto raw_h = static_cast<uint32_t>(rv.logic.ToU64().value_or(0));
    const ObjectId oid(raw_h);
    auto* obj = hvl_heap.GetObject(oid);
    if (obj == nullptr || !obj->class_id.IsValid() ||
        obj->class_id.Index() >= design.classes.size()) {
      runtime_error = Error::Make(ErrorCode::kRuntime, "null object dereference in randomize()",
                                  re.receiver->loc);
      stop_requested = true;
      return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
    }
    const ClassId cid = obj->class_id;
    const ir::SimClassDef& cdef = design.classes[cid.Index()];

    // 1. Invoke `pre_randomize()` hook if defined on class or base class (IEEE §18.6.1).
    if (const auto mit = cdef.vtable.find("pre_randomize"); mit != cdef.vtable.end()) {
      const ObjectId saved = current_this_;
      current_this_ = oid;
      ir::FuncCallIrExpr hook_call;
      hook_call.subprogram_id = mit->second;
      (void)EvalPureOrMutatingFunc(design, state, hook_call, locals, now, rec_depth + 1);
      current_this_ = saved;
      obj = hvl_heap.GetObject(oid);
      if (obj == nullptr) {
        return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
      }
    }

    // 2. Snapshot current field values, array values, and mode maps into SolveRequest.
    req.class_id = cid;
    req.object_id = oid;
    req.field_rand_mode = obj->field_rand_mode;
    req.constraint_mode = obj->constraint_mode;
    for (size_t i = 0; i < cdef.fields.size() && i < obj->fields.size(); ++i) {
      const ir::ClassFieldMeta& fm = cdef.fields[i];
      if (fm.is_array) {
        const uint32_t dh = obj->fields[i].AsHandle();
        std::vector<Logic4> elems;
        if (const auto* da = hvl_heap.GetDynArray(dh); da != nullptr) {
          elems.reserve(da->elems.size());
          for (const HvlValue& ev : da->elems) {
            elems.push_back(ev.bits.Resize(fm.elem_width, fm.elem_signed));
          }
        }
        req.array_values.insert_or_assign(fm.name, std::move(elems));
      } else {
        req.state_values.insert_or_assign(fm.name,
                                          obj->fields[i].bits.Resize(fm.width, fm.is_signed));
      }
    }

    // 3. Call ConstraintSolver::Solve().
    auto res = solver.Solve(req);
    if (!res.has_value()) {
      runtime_error = std::move(res).error();
      stop_requested = true;
      return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
    }
    if (!res->sat) {
      return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
    }

    // 4. Write solved assignments back to object fields (respecting rand_mode).
    obj = hvl_heap.GetObject(oid);
    if (obj != nullptr) {
      for (size_t i = 0; i < cdef.fields.size() && i < obj->fields.size(); ++i) {
        const ir::ClassFieldMeta& fm = cdef.fields[i];
        if (fm.rand_qual == ir::RandQualifier::kNone) {
          continue;
        }
        if (const auto mit = obj->field_rand_mode.find(fm.name);
            mit != obj->field_rand_mode.end() && !mit->second) {
          continue;
        }
        if (fm.is_array) {
          if (const auto ait = res->array_assignments.find(fm.name);
              ait != res->array_assignments.end()) {
            uint32_t dh = obj->fields[i].AsHandle();
            if (dh == 0u) {
              dh = hvl_heap.AllocDynArray(fm.elem_width, fm.elem_signed, false);
              obj = hvl_heap.GetObject(oid);
              if (obj == nullptr) {
                break;
              }
              obj->fields[i] = HvlValue::FromHandle(dh);
            }
            if (auto* da = hvl_heap.GetDynArray(dh); da != nullptr) {
              da->elems.clear();
              da->elems.reserve(ait->second.size());
              for (const Logic4& ev : ait->second) {
                da->elems.push_back(
                    HvlValue::FromLogic(ev.Resize(fm.elem_width, fm.elem_signed).ToTwoState()));
              }
            }
          }
        } else if (const auto ait = res->assignments.find(fm.name); ait != res->assignments.end()) {
          Logic4 v = ait->second.Resize(fm.width, fm.is_signed);
          if (!fm.four_state) {
            v = v.ToTwoState();
          }
          obj->fields[i] = HvlValue::FromLogic(std::move(v));
        }
      }
    }

    // 5. Invoke `post_randomize()` hook if defined (IEEE §18.6.1).
    if (const auto mit = cdef.vtable.find("post_randomize"); mit != cdef.vtable.end()) {
      const ObjectId saved = current_this_;
      current_this_ = oid;
      ir::FuncCallIrExpr hook_call;
      hook_call.subprogram_id = mit->second;
      (void)EvalPureOrMutatingFunc(design, state, hook_call, locals, now, rec_depth + 1);
      current_this_ = saved;
    }

    return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, 1u, true)};
  }

  EvalVal EvalCrvModeExpr(const ir::SimDesign& design, const StateBuffer& state,
                          const ir::CrvModeIrExpr& mq, const std::vector<Logic4>& locals,
                          uint64_t now, uint32_t rec_depth) {
    const EvalVal ov = EvalExpr(design, state, *mq.obj_expr, locals, now, rec_depth + 1);
    const auto raw_h = static_cast<uint32_t>(ov.logic.ToU64().value_or(0));
    const auto* obj = hvl_heap.GetObject(ObjectId(raw_h));
    if (obj == nullptr || !obj->class_id.IsValid() ||
        obj->class_id.Index() >= design.classes.size()) {
      return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
    }
    if (mq.is_constraint_mode) {
      if (const auto it = obj->constraint_mode.find(mq.target_name);
          it != obj->constraint_mode.end()) {
        return EvalVal{.is_string = false,
                       .logic = Logic4::FromU64(32, it->second ? 1u : 0u, true)};
      }
      return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, 1u, true)};
    }
    if (const auto it = obj->field_rand_mode.find(mq.target_name);
        it != obj->field_rand_mode.end()) {
      return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, it->second ? 1u : 0u, true)};
    }
    const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
    if (const auto fit = cdef.field_index.find(mq.target_name); fit != cdef.field_index.end()) {
      const bool on = cdef.fields[fit->second].rand_qual != ir::RandQualifier::kNone;
      return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, on ? 1u : 0u, true)};
    }
    return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
  }

  void ExecCrvModeStmt(const ir::SimDesign& design, const StateBuffer& state,
                       const ir::CrvModeIrStmt& ms, const std::vector<Logic4>& locals, uint64_t now,
                       uint32_t rec_depth) {
    const EvalVal ov = EvalExpr(design, state, *ms.obj_expr, locals, now, rec_depth + 1);
    const auto raw_h = static_cast<uint32_t>(ov.logic.ToU64().value_or(0));
    auto* obj = hvl_heap.GetObject(ObjectId(raw_h));
    if (obj == nullptr || !obj->class_id.IsValid() ||
        obj->class_id.Index() >= design.classes.size()) {
      return;
    }
    const EvalVal vv = EvalExpr(design, state, *ms.value_expr, locals, now, rec_depth + 1);
    const bool enable = vv.logic.IsTrue();
    const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
    if (ms.is_constraint_mode) {
      if (ms.target_name.empty()) {
        for (const ir::ConstraintClassIR& cc : design.constraint_classes) {
          if (cc.class_id == obj->class_id) {
            for (const ir::ConstraintBlockIR& blk : cc.constraints) {
              obj->constraint_mode.insert_or_assign(blk.name, enable);
            }
          }
        }
      } else {
        obj->constraint_mode.insert_or_assign(ms.target_name, enable);
      }
    } else {
      if (ms.target_name.empty()) {
        for (const ir::ClassFieldMeta& fm : cdef.fields) {
          if (fm.rand_qual != ir::RandQualifier::kNone) {
            obj->field_rand_mode.insert_or_assign(fm.name, enable);
          }
        }
      } else {
        obj->field_rand_mode.insert_or_assign(ms.target_name, enable);
      }
    }
  }

  EvalVal EvalDpiCall(const ir::SimDesign& design, const StateBuffer& state,
                      const ir::SimSubprogram& sub, const std::vector<ir::IrExprPtr>& args,
                      const std::vector<std::optional<ir::IrLvalue>>& arg_lvals,
                      const std::vector<Logic4>& caller_locals, uint64_t now, uint32_t rec_depth) {
    std::vector<DpiArgVal> dpi_args;
    dpi_args.reserve(sub.args.size());
    for (size_t i = 0; i < sub.args.size(); ++i) {
      DpiArgVal dv;
      dv.bits = Logic4::Zero(sub.args[i].width, sub.args[i].is_signed);
      if (sub.args[i].dir != ir::ArgDir::kOutput && i < args.size()) {
        const EvalVal av =
            EvalExpr(design, state, *args[i], caller_locals, now, rec_depth + 1, sub.args[i].width);
        dv.is_string = av.is_string || (sub.args[i].dpi_type == ir::DpiTypeKind::kString);
        dv.is_real = av.is_real || (sub.args[i].dpi_type == ir::DpiTypeKind::kReal);
        dv.real_val = dv.is_real ? EvalValAsDouble(av) : 0.0;
        dv.str = av.str;
        dv.bits = dv.is_real ? Logic4::FromU64(64, std::bit_cast<uint64_t>(dv.real_val), false)
                             : av.logic.Resize(sub.args[i].width, sub.args[i].is_signed);
      } else {
        dv.is_string = (sub.args[i].dpi_type == ir::DpiTypeKind::kString);
        dv.is_real = (sub.args[i].dpi_type == ir::DpiTypeKind::kReal);
      }
      dpi_args.push_back(std::move(dv));
    }

    // Built-in IEEE 1801 `package UPF;` DPI-C bridge (`systemc_lp_upf_pkg.sv`):
    // routes directly into the attached `sim::PowerIntentEngine` so standard SV
    // `import UPF::*;` testbenches work out-of-the-box without external `-sv_lib`.
    if (owner_kernel_ != nullptr && owner_kernel_->lp_ != nullptr &&
        sub.dpi_c_name.starts_with("sclp_dpi_")) {
      PowerIntentEngine& lp = *owner_kernel_->lp_;
      const std::string_view arg0 =
          !dpi_args.empty() ? std::string_view(dpi_args[0].str) : std::string_view{};
      const double arg1 = (dpi_args.size() >= 2u) ? dpi_args[1].real_val : 1.0;

      auto apply_immediate_lp = [&]() {
        if (mut_state_for_calls_ == nullptr) {
          return;
        }
        std::vector<SignalId> changed;
        if (auto st = lp.OnPostDelta(now, current_delta, *mut_state_for_calls_, changed);
            !st.has_value()) {
          runtime_error = st.error();
          stop_requested = true;
          return;
        }
        auto pevs = lp.DrainPendingEvents();
        for (auto& ev : pevs) {
          if (owner_kernel_->hook_ != nullptr) {
            owner_kernel_->hook_->OnPowerDomainEvent(ev);
          }
          power_events.push_back(std::move(ev));
        }
        auto psts = lp.DrainPendingPstTransitions();
        for (auto& tr : psts) {
          if (owner_kernel_->hook_ != nullptr) {
            owner_kernel_->hook_->OnPstTransitionEvent(tr);
          }
          pst_transitions.push_back(std::move(tr));
        }
        for (SignalId sig : changed) {
          if (!sig.IsValid() || sig.Index() >= design.signals.size()) {
            continue;
          }
          if (const auto cur = mut_state_for_calls_->ReadEffective(sig); cur.has_value()) {
            const Logic4 prev =
                (sig.Index() < lp_prev_state.size()) ? lp_prev_state[sig.Index()] : *cur;
            OnSignalChanged(sig, prev, *cur, ProcessId::Invalid());
          }
        }
      };

      if (sub.dpi_c_name == "sclp_dpi_supply_on") {
        const bool ok = lp.SupplyOn(arg0, arg1);
        apply_immediate_lp();
        return EvalVal{.is_string = false, .logic = Bool1(ok)};
      }
      if (sub.dpi_c_name == "sclp_dpi_supply_off") {
        const bool ok = lp.SupplyOff(arg0);
        apply_immediate_lp();
        return EvalVal{.is_string = false, .logic = Bool1(ok)};
      }
      if (sub.dpi_c_name == "sclp_dpi_supply_partial_on") {
        const bool ok = lp.SupplyPartialOn(arg0, arg1);
        apply_immediate_lp();
        return EvalVal{.is_string = false, .logic = Bool1(ok)};
      }
      if (sub.dpi_c_name == "sclp_dpi_get_supply_state") {
        return EvalVal{.is_string = false,
                       .logic = Logic4::FromI64(32, lp.GetSupplyState(arg0), true)};
      }
      if (sub.dpi_c_name == "sclp_dpi_get_supply_voltage") {
        const double v = lp.GetSupplyVoltage(arg0);
        return EvalVal{.is_string = false,
                       .is_real = true,
                       .real_val = v,
                       .logic = Logic4::FromU64(64, std::bit_cast<uint64_t>(v), false)};
      }
      if (sub.dpi_c_name == "sclp_dpi_get_domain_simstate") {
        return EvalVal{.is_string = false,
                       .logic = Logic4::FromI64(32, lp.GetDomainSimstateInt(arg0), true)};
      }
    }

    if (owner_kernel_ == nullptr || owner_kernel_->dpi_ == nullptr) {
      runtime_error = Error::Make(
          ErrorCode::kRuntime,
          fmt::format("DPI-C import '{}' invoked without loaded library (-sv_lib)", sub.dpi_c_name),
          sub.loc);
      stop_requested = true;
      return EvalVal{.is_string = false,
                     .logic = Logic4::AllX(sub.return_width, sub.return_signed)};
    }

    std::string_view scope_path;
    if (sub.dpi_scope.IsValid() && sub.dpi_scope.Index() < design.scopes.size()) {
      scope_path = design.scopes[sub.dpi_scope.Index()].full_path;
    } else if (current_proc_.IsValid() && current_proc_.Index() < design.processes.size()) {
      const ScopeId psc = design.processes[current_proc_.Index()].scope;
      if (psc.IsValid() && psc.Index() < design.scopes.size()) {
        scope_path = design.scopes[psc.Index()].full_path;
      }
    }

    auto res = owner_kernel_->dpi_->CallImport(sub, scope_path, dpi_args);
    if (!res.has_value()) {
      runtime_error = res.error();
      stop_requested = true;
      return EvalVal{.is_string = false,
                     .logic = Logic4::AllX(sub.return_width, sub.return_signed)};
    }

    if (mut_state_for_calls_ != nullptr) {
      for (size_t i = 0; i < sub.args.size() && i < arg_lvals.size(); ++i) {
        const std::optional<ir::IrLvalue>& lv = arg_lvals[i];
        if (sub.args[i].dir != ir::ArgDir::kInput && lv.has_value()) {
          std::vector<Logic4> fallback_locs = caller_locals;
          std::vector<Logic4>& clocs =
              (caller_locals_for_calls_ != nullptr) ? *caller_locals_for_calls_ : fallback_locs;
          CommitBlockingLvalue(design, *mut_state_for_calls_, *lv,
                               dpi_args[i].bits.Resize(sub.args[i].width, sub.args[i].is_signed),
                               clocs, now, current_proc_,
                               dpi_args[i].is_string
                                   ? std::optional<std::string_view>(dpi_args[i].str)
                                   : std::nullopt);
        }
      }
    }

    if (sub.returns_void) {
      return EvalVal{.is_string = false, .logic = Logic4::Zero(1)};
    }
    return EvalVal{
        .is_string = res->is_string,
        .is_real = res->is_real,
        .real_val = res->real_val,
        .logic = res->is_real ? Logic4::FromU64(64, std::bit_cast<uint64_t>(res->real_val), false)
                              : res->bits.Resize(sub.return_width, sub.return_signed),
        .str = std::move(res->str),
    };
  }

  EvalVal EvalPureOrMutatingFunc(const ir::SimDesign& design, const StateBuffer& state,
                                 const ir::FuncCallIrExpr& call,
                                 const std::vector<Logic4>& caller_locals, uint64_t now,
                                 uint32_t rec_depth) {
    if (rec_depth > 512u || call.subprogram_id >= design.subprograms.size()) {
      return EvalVal{.is_string = false, .logic = Logic4::AllX(32)};
    }
    const ir::SimSubprogram& sub = design.subprograms[call.subprogram_id];
    if (sub.is_dpi_import) {
      return EvalDpiCall(design, state, sub, call.args, call.arg_lvals, caller_locals, now,
                         rec_depth);
    }
    std::vector<Logic4> flocs;
    flocs.reserve(sub.locals.size());
    for (const ir::LocalSlotMeta& m : sub.locals) {
      flocs.push_back(m.init_val);
    }

    // Bind input & inout/ref argument values.
    for (size_t i = 0; i < sub.args.size() && i < call.args.size(); ++i) {
      if (sub.args[i].dir != ir::ArgDir::kOutput) {
        const EvalVal av = EvalExpr(design, state, *call.args[i], caller_locals, now, rec_depth + 1,
                                    sub.args[i].width);
        const uint32_t slot = sub.args[i].local_slot;
        if (slot < sub.locals.size() && sub.locals[slot].hvl_kind == ir::HvlKind::kString) {
          flocs[slot] = Logic4::FromU64(64, InternLocalString(av.str), false);
        } else if (sub.args[i].is_real) {
          const double rv = EvalValAsDouble(av);
          flocs[slot] = Logic4::FromU64(64, std::bit_cast<uint64_t>(rv), false);
        } else {
          flocs[slot] = av.logic.Resize(sub.args[i].width, sub.args[i].is_signed);
        }
      }
    }

    bool returned = false;
    bool broke = false;
    bool continued = false;
    const auto* saved_local_metas = current_local_metas_;
    current_local_metas_ = &sub.locals;
    for (const ir::IrStmtPtr& st : sub.body) {
      ExecSyncStmt(design, state, *st, sub, flocs, now, rec_depth + 1, returned, broke, continued);
      if (returned) {
        break;
      }
    }
    current_local_metas_ = saved_local_metas;

    // Writeback `output` / `inout` / `ref` arguments to caller!
    if (mut_state_for_calls_ != nullptr) {
      for (size_t i = 0; i < sub.args.size() && i < call.arg_lvals.size(); ++i) {
        const std::optional<ir::IrLvalue>& lv = call.arg_lvals[i];
        if (sub.args[i].dir != ir::ArgDir::kInput && lv.has_value()) {
          std::vector<Logic4>& clocs =
              (caller_locals_for_calls_ != nullptr) ? *caller_locals_for_calls_ : flocs;
          CommitBlockingLvalue(design, *mut_state_for_calls_, *lv, flocs[sub.args[i].local_slot],
                               clocs, now, current_proc_);
        }
      }
    }

    if (sub.returns_void || sub.return_slot >= flocs.size()) {
      return EvalVal{.is_string = false, .logic = Logic4::Zero(1)};
    }
    if (sub.return_is_real) {
      const auto rv = std::bit_cast<double>(flocs[sub.return_slot].ToU64().value_or(0));
      return EvalVal{
          .is_string = false, .is_real = true, .real_val = rv, .logic = flocs[sub.return_slot]};
    }
    return EvalVal{.is_string = false,
                   .logic = flocs[sub.return_slot].Resize(sub.return_width, sub.return_signed)};
  }

  void ExecSyncStmt(const ir::SimDesign& design, const StateBuffer& state, const ir::IrStmt& stmt,
                    const ir::SimSubprogram& sub, std::vector<Logic4>& locals, uint64_t now,
                    uint32_t rec_depth, bool& returned, bool& broke, bool& continued) {
    if (returned || broke || continued) {
      return;
    }
    std::visit(
        [&](const auto& node) {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
            for (const ir::IrStmtPtr& s : node.stmts) {
              ExecSyncStmt(design, state, *s, sub, locals, now, rec_depth, returned, broke,
                           continued);
              if (returned || broke || continued)
                break;
            }
          } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
            const EvalVal rhs =
                EvalExpr(design, state, *node.rhs, locals, now, rec_depth, node.lhs.width);
            if (auto* lv = std::get_if<ir::LocalLval>(&node.lhs.target)) {
              WriteLocalLval(*lv, rhs.logic, locals, design, state, now, rec_depth);
            } else if (mut_state_for_calls_ != nullptr) {
              CommitBlockingLvalue(
                  design, *mut_state_for_calls_, node.lhs, rhs.logic, locals, now, current_proc_,
                  rhs.is_string ? std::optional<std::string_view>(rhs.str) : std::nullopt);
            }
          } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
            const EvalVal c = EvalExpr(design, state, *node.cond, locals, now, rec_depth);
            if (c.logic.IsTrue()) {
              ExecSyncStmt(design, state, *node.then_branch, sub, locals, now, rec_depth, returned,
                           broke, continued);
            } else if (node.else_branch != nullptr) {
              ExecSyncStmt(design, state, *node.else_branch, sub, locals, now, rec_depth, returned,
                           broke, continued);
            }
          } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
            const EvalVal sel = EvalExpr(design, state, *node.selector, locals, now, rec_depth);
            const ir::CaseIrItem* def_item = nullptr;
            bool matched = false;
            for (const ir::CaseIrItem& item : node.items) {
              if (item.is_default) {
                def_item = &item;
                continue;
              }
              for (const ir::IrExprPtr& pat : item.patterns) {
                const EvalVal pv = EvalExpr(design, state, *pat, locals, now, rec_depth);
                const bool eq = (node.kind == ir::IrCaseKind::kCase)
                                    ? EvalCaseEq(sel.logic, pv.logic, false).IsTrue()
                                    : EvalWildEq(sel.logic, pv.logic, false).IsTrue();
                if (eq) {
                  ExecSyncStmt(design, state, *item.body, sub, locals, now, rec_depth, returned,
                               broke, continued);
                  matched = true;
                  break;
                }
              }
              if (matched)
                break;
            }
            if (!matched && def_item != nullptr) {
              ExecSyncStmt(design, state, *def_item->body, sub, locals, now, rec_depth, returned,
                           broke, continued);
            }
          } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
            for (const ir::IrStmtPtr& is : node.init) {
              ExecSyncStmt(design, state, *is, sub, locals, now, rec_depth, returned, broke,
                           continued);
            }
            uint32_t guard = 0;
            while (!returned && guard++ < 100'000u) {
              if (node.cond != nullptr) {
                const EvalVal c = EvalExpr(design, state, *node.cond, locals, now, rec_depth);
                if (!c.logic.IsTrue())
                  break;
              }
              ExecSyncStmt(design, state, *node.body, sub, locals, now, rec_depth, returned, broke,
                           continued);
              if (returned || broke) {
                broke = false;
                break;
              }
              continued = false;
              for (const ir::IrStmtPtr& ss : node.step) {
                ExecSyncStmt(design, state, *ss, sub, locals, now, rec_depth, returned, broke,
                             continued);
              }
            }
          } else if constexpr (std::is_same_v<T, ir::WhileIrStmt>) {
            uint32_t guard = 0;
            do {
              if (!node.is_do_while) {
                const EvalVal c = EvalExpr(design, state, *node.cond, locals, now, rec_depth);
                if (!c.logic.IsTrue())
                  break;
              }
              ExecSyncStmt(design, state, *node.body, sub, locals, now, rec_depth, returned, broke,
                           continued);
              if (returned || broke) {
                broke = false;
                break;
              }
              continued = false;
              if (node.is_do_while) {
                const EvalVal c = EvalExpr(design, state, *node.cond, locals, now, rec_depth);
                if (!c.logic.IsTrue())
                  break;
              }
            } while (!returned && guard++ < 100'000u);
          } else if constexpr (std::is_same_v<T, ir::RepeatIrStmt>) {
            const EvalVal cnt = EvalExpr(design, state, *node.count, locals, now, rec_depth);
            const auto n = static_cast<int64_t>(
                cnt.logic.Resize(64, cnt.logic.IsSigned()).ToU64().value_or(0));
            for (int64_t i = 0; i < n && !returned; ++i) {
              ExecSyncStmt(design, state, *node.body, sub, locals, now, rec_depth, returned, broke,
                           continued);
              if (broke) {
                broke = false;
                break;
              }
              continued = false;
            }
          } else if constexpr (std::is_same_v<T, ir::ReturnIrStmt>) {
            if (node.value != nullptr && !sub.returns_void && sub.return_slot < locals.size()) {
              const EvalVal rv =
                  EvalExpr(design, state, *node.value, locals, now, rec_depth, sub.return_width);
              locals[sub.return_slot] = rv.logic.Resize(sub.return_width, sub.return_signed);
            }
            returned = true;
          } else if constexpr (std::is_same_v<T, ir::BreakIrStmt>) {
            broke = true;
          } else if constexpr (std::is_same_v<T, ir::ContinueIrStmt>) {
            continued = true;
          } else if constexpr (std::is_same_v<T, ir::TaskCallIrStmt>) {
            ir::FuncCallIrExpr tmp{
                .subprogram_id = node.subprogram_id, .args = {}, .arg_lvals = {}};
            // Evaluate nested void-function call inside function.
            if (node.subprogram_id < design.subprograms.size()) {
              const ir::SimSubprogram& nested = design.subprograms[node.subprogram_id];
              std::vector<Logic4> nlocs;
              nlocs.reserve(nested.locals.size());
              for (const ir::LocalSlotMeta& m : nested.locals)
                nlocs.push_back(m.init_val);
              for (size_t i = 0; i < nested.args.size() && i < node.args.size(); ++i) {
                if (nested.args[i].dir != ir::ArgDir::kOutput) {
                  const EvalVal av = EvalExpr(design, state, *node.args[i], locals, now,
                                              rec_depth + 1, nested.args[i].width);
                  nlocs[nested.args[i].local_slot] =
                      av.logic.Resize(nested.args[i].width, nested.args[i].is_signed);
                }
              }
              bool nr = false;
              bool nb = false;
              bool nc = false;
              for (const ir::IrStmtPtr& st : nested.body) {
                ExecSyncStmt(design, state, *st, nested, nlocs, now, rec_depth + 1, nr, nb, nc);
                if (nr)
                  break;
              }
              if (mut_state_for_calls_ != nullptr) {
                for (size_t i = 0; i < nested.args.size() && i < node.arg_lvals.size(); ++i) {
                  if (nested.args[i].dir != ir::ArgDir::kInput && node.arg_lvals[i].has_value()) {
                    CommitBlockingLvalue(design, *mut_state_for_calls_, *node.arg_lvals[i],
                                         nlocs[nested.args[i].local_slot], locals, now,
                                         current_proc_);
                  }
                }
              }
            }
          } else if constexpr (std::is_same_v<T, ir::RandomizeIrStmt>) {
            (void)EvalRandomizeExpr(design, state, node.expr, locals, now, rec_depth + 1);
          } else if constexpr (std::is_same_v<T, ir::CrvModeIrStmt>) {
            ExecCrvModeStmt(design, state, node, locals, now, rec_depth + 1);
          } else if constexpr (std::is_same_v<T, ir::CovDbIrStmt>) {
            ExecCovDbStmt(design, state, node, locals, now, rec_depth + 1);
          } else if constexpr (std::is_same_v<T, ir::HvlMethodCallIrStmt>) {
            const EvalVal recv =
                EvalExpr(design, state, *node.receiver, locals, now, rec_depth + 1);
            const ir::HvlKind rkind = InferReceiverHvlKind(design, *node.receiver);
            const auto h = static_cast<uint32_t>(recv.logic.ToU64().value_or(0));
            if (rkind == ir::HvlKind::kCovergroup) {
              const auto* cg_slot = hvl_heap.GetCovergroup(h);
              if (cg_slot != nullptr && owner_kernel_ != nullptr &&
                  owner_kernel_->coverage_ != nullptr) {
                if (node.method == "sample") {
                  SampleCovergroupInstance(design, state, h, node.args, locals, now, rec_depth + 1);
                } else if (node.method == "start") {
                  owner_kernel_->coverage_->Start(cg_slot->collector_handle);
                } else if (node.method == "stop") {
                  owner_kernel_->coverage_->Stop(cg_slot->collector_handle);
                }
              }
            }
          }
        },
        stmt.node);
  }

  void WriteLocalLval(const ir::LocalLval& lv, const Logic4& rhs, std::vector<Logic4>& locals,
                      const ir::SimDesign& design, const StateBuffer& state, uint64_t now,
                      uint32_t rec_depth) {
    if (lv.slot >= locals.size()) {
      return;
    }
    if (!lv.slice.has_value()) {
      Logic4 v = rhs.Resize(lv.width, lv.is_signed);
      if (!lv.four_state)
        v = v.ToTwoState();
      locals[lv.slot] = std::move(v);
    } else {
      int64_t lsb = lv.slice->const_lsb;
      if (lv.slice->lsb_expr != nullptr) {
        const EvalVal iv = EvalExpr(design, state, *lv.slice->lsb_expr, locals, now, rec_depth);
        if (!iv.logic.IsKnown())
          return;
        lsb = static_cast<int64_t>(iv.logic.Resize(64, iv.logic.IsSigned()).ToU64().value_or(0));
      }
      locals[lv.slot] = ApplySliceWrite(locals[lv.slot], rhs, lsb, lv.slice->width);
    }
  }

  // ===========================================================================
  // Signal / Net / Array Writes & Fanout Wakeup
  // ===========================================================================

  void CommitSignalWrite(const ir::SimDesign& design, StateBuffer& state, SignalId sig,
                         const Logic4& new_val, ProcessId driver) {
    const ir::SimSignal& meta = design.signals[sig.Index()];
    const auto prev = state.ReadEffective(sig);
    Logic4 sized = new_val.Resize(meta.width, meta.is_signed);
    if (!meta.four_state) {
      sized = sized.ToTwoState();
    }
    const auto changed = state.Deposit(sig, sized);
    if (!changed.has_value() || !*changed) {
      return;
    }
    const auto cur = state.ReadEffective(sig);
    if (!cur.has_value() || !prev.has_value()) {
      return;
    }
    OnSignalChanged(sig, *prev, *cur, driver);
  }

  void CommitNetDriverWrite(const ir::SimDesign& design, StateBuffer& state, NetId net_id,
                            DriverId drv_id, const Logic4& slice_val, ProcessId driver) {
    const ir::SimNet& net = design.nets[net_id.Index()];
    if (drv_id.Index() >= net.drivers.size()) {
      return;
    }
    const ir::NetDriverSlot& slot = net.drivers[drv_id.Index()];
    net_drivers[net_id.Index()][drv_id.Index()] = slice_val.Resize(slot.width, false);

    // Build full-width driver vectors padded with Z outside each driver's bit slice.
    std::vector<Logic4> full_drivers;
    full_drivers.reserve(net.drivers.size());
    for (size_t i = 0; i < net.drivers.size(); ++i) {
      const ir::NetDriverSlot& ds = net.drivers[i];
      if (ds.bit_lsb == 0u && ds.width == net.width) {
        full_drivers.push_back(net_drivers[net_id.Index()][i]);
      } else {
        Logic4 padded = Logic4::AllZ(net.width, false);
        const Logic4& dv = net_drivers[net_id.Index()][i];
        for (uint32_t b = 0; b < ds.width && (ds.bit_lsb + b) < net.width; ++b) {
          padded.SetBit(ds.bit_lsb + b, dv.Bit(b));
        }
        full_drivers.push_back(std::move(padded));
      }
    }
    const Logic4 resolved = Logic4::ResolveTri(full_drivers, net.width, net.kind);
    CommitSignalWrite(design, state, net.signal, resolved, driver);
  }

  void OnSignalChanged(SignalId sig, const Logic4& old_val, const Logic4& new_val,
                       ProcessId driver) {
    if (sig.Index() < lp_prev_state.size()) {
      lp_prev_state[sig.Index()] = new_val;
    }
    if (owner_kernel_ != nullptr && owner_kernel_->hook_ != nullptr) {
      owner_kernel_->hook_->OnValueChange(owner_kernel_->now_, current_delta, sig, new_val, driver);
    }
    if (vcd.IsOpen() && owner_kernel_ != nullptr) {
      vcd.RecordChange(owner_kernel_->now_, sig, new_val);
    }

    // Wake static fanout (continuous assigns, gates, always_comb).
    // IEEE 1800-2023 §9.2.2.2: an `always_comb` process does not self-trigger on its own
    // intermediate blocking writes within the same activation.
    for (ProcessId pid : static_fanout[sig.Index()]) {
      if (pid == driver) {
        continue;
      }
      EnqueueActive(pid);
    }

    // Schedule concurrent SVA monitors triggered by this clock edge (evaluated in Observed region).
    if (sig.Index() < sva_by_clock.size() && !sva_by_clock[sig.Index()].empty() &&
        owner_kernel_ != nullptr) {
      const Bit4 old_lsb = old_val.Bit(0);
      const Bit4 new_lsb = new_val.Bit(0);
      for (uint32_t aid : sva_by_clock[sig.Index()]) {
        if (MatchesEdge(owner_kernel_->design_.assertions[aid].clock_edge, old_lsb, new_lsb)) {
          if (std::ranges::find(pending_sva_ticks, aid) == pending_sva_ticks.end()) {
            pending_sva_ticks.push_back(aid);
          }
        }
      }
    }

    // Schedule event-triggered `covergroup @(event)` instances (sampled in Observed region).
    if (!event_cov_triggers.empty() && owner_kernel_ != nullptr) {
      const Bit4 old_lsb = old_val.Bit(0);
      const Bit4 new_lsb = new_val.Bit(0);
      for (const EventCovTrigger& trig : event_cov_triggers) {
        if (trig.cg_id >= owner_kernel_->design_.covergroups.size()) {
          continue;
        }
        const ir::SimCovergroup& scg = owner_kernel_->design_.covergroups[trig.cg_id];
        for (const ir::Sensitivity& sens : scg.event_sensitivity) {
          if (sens.signal == sig && MatchesEdge(sens.edge, old_lsb, new_lsb)) {
            if (std::ranges::find(pending_cov_samples, trig.cg_handle) ==
                pending_cov_samples.end()) {
              pending_cov_samples.push_back(trig.cg_handle);
            }
            break;
          }
        }
      }
    }

    // Wake dynamic event waiters (`@(posedge clk)`, `@(negedge rst)`, `@(*)`).
    if (!dynamic_waiters[sig.Index()].empty()) {
      const Bit4 old_lsb = old_val.Bit(0);
      const Bit4 new_lsb = new_val.Bit(0);
      std::vector<DynamicWaiter> remaining;
      for (const DynamicWaiter& w : dynamic_waiters[sig.Index()]) {
        if (MatchesEdge(w.edge, old_lsb, new_lsb)) {
          if (procs[w.proc.Index()].waiting_event) {
            procs[w.proc.Index()].waiting_event = false;
            EnqueueActive(w.proc);
          }
        } else if (procs[w.proc.Index()].waiting_event) {
          remaining.push_back(w);
        }
      }
      dynamic_waiters[sig.Index()] = std::move(remaining);
    }
  }

  void EnqueueActive(ProcessId pid) {
    ProcRuntime& pr = procs[pid.Index()];
    if (!pr.queued_active && !pr.finished && !pr.suspended && !pr.killed) {
      pr.queued_active = true;
      active_queue.push_back(pid);
    }
  }

  void ScheduleClockingSkewWrite(const ir::SimDesign& design, StateBuffer& state, SignalId sig,
                                 Logic4 val, uint64_t delay, uint64_t now, ProcessId driver) {
    time_wheel[now + delay].ext_callbacks.emplace_back(
        [this, &design, &state, sig, v = std::move(val), driver]() {
          CommitSignalWrite(design, state, sig, v, driver);
        });
  }

  void CommitBlockingLvalue(const ir::SimDesign& design, StateBuffer& state, const ir::IrLvalue& lv,
                            const Logic4& rhs, std::vector<Logic4>& locals, uint64_t now,
                            ProcessId driver,
                            std::optional<std::string_view> rhs_str = std::nullopt) {
    std::visit(
        [&](const auto& target) {
          using T = std::decay_t<decltype(target)>;
          if constexpr (std::is_same_v<T, ir::SignalLval>) {
            if (rhs_str.has_value() && target.signal.Index() < design.signals.size() &&
                design.signals[target.signal.Index()].hvl_kind == ir::HvlKind::kString) {
              if (target.signal.Index() >= string_signals.size()) {
                string_signals.resize(design.signals.size());
              }
              string_signals[target.signal.Index()] = std::string(*rhs_str);
              return;
            }
            if (!target.slice.has_value()) {
              if (target.clocking_skew > 0) {
                ScheduleClockingSkewWrite(design, state, target.signal, rhs, target.clocking_skew,
                                          now, driver);
              } else {
                CommitSignalWrite(design, state, target.signal, rhs, driver);
              }
            } else {
              const auto cur = state.ReadDriven(target.signal);
              if (!cur.has_value())
                return;
              int64_t lsb = target.slice->const_lsb;
              if (target.slice->lsb_expr != nullptr) {
                const EvalVal iv = EvalExpr(design, state, *target.slice->lsb_expr, locals, now, 0);
                if (!iv.logic.IsKnown())
                  return;
                lsb = static_cast<int64_t>(
                    iv.logic.Resize(64, iv.logic.IsSigned()).ToU64().value_or(0));
              }
              const Logic4 updated = ApplySliceWrite(*cur, rhs, lsb, target.slice->width);
              CommitSignalWrite(design, state, target.signal, updated, driver);
            }
          } else if constexpr (std::is_same_v<T, ir::ArrayLval>) {
            const ir::SimArray& arr = design.arrays[target.array.Index()];
            const auto lin =
                EvalArrayLinearIndex(design, state, arr, target.indices, locals, now, 0);
            if (!lin.has_value()) {
              return;  // IEEE 1800 §7.4.6: OOB / X-index array writes are ignored!
            }
            if (!target.slice.has_value()) {
              const auto wr = state.WriteArrayElem(target.array, *lin, rhs);
              (void)wr;
            } else {
              const auto cur = state.ReadArrayElem(target.array, *lin);
              if (!cur.has_value())
                return;
              int64_t lsb = target.slice->const_lsb;
              if (target.slice->lsb_expr != nullptr) {
                const EvalVal iv = EvalExpr(design, state, *target.slice->lsb_expr, locals, now, 0);
                if (!iv.logic.IsKnown())
                  return;
                lsb = static_cast<int64_t>(
                    iv.logic.Resize(64, iv.logic.IsSigned()).ToU64().value_or(0));
              }
              const Logic4 updated = ApplySliceWrite(*cur, rhs, lsb, target.slice->width);
              const auto wr = state.WriteArrayElem(target.array, *lin, updated);
              (void)wr;
            }
          } else if constexpr (std::is_same_v<T, ir::LocalLval>) {
            if (rhs_str.has_value() && lv.hvl_kind == ir::HvlKind::kString) {
              const uint64_t sid = InternLocalString(*rhs_str);
              WriteLocalLval(target, Logic4::FromU64(64, sid, false), locals, design, state, now,
                             0);
            } else {
              WriteLocalLval(target, rhs, locals, design, state, now, 0);
            }
          } else if constexpr (std::is_same_v<T, ir::ConcatLval>) {
            const Logic4 sized = rhs.Resize(lv.width, false);
            uint32_t cursor = lv.width;
            for (const ir::IrLvalue& part : target.parts) {
              cursor -= part.width;
              const Logic4 slice = ExtractSlice(sized, cursor, part.width, part.is_signed);
              CommitBlockingLvalue(design, state, part, slice, locals, now, driver);
            }
          } else if constexpr (std::is_same_v<T, ir::HvlIndexLval>) {
            uint32_t h = 0u;
            if (target.handle_expr != nullptr) {
              const EvalVal hv = EvalExpr(design, state, *target.handle_expr, locals, now, 0);
              h = static_cast<uint32_t>(hv.logic.ToU64().value_or(0));
            } else if (target.handle_sig.IsValid()) {
              h = static_cast<uint32_t>(state.ReadEffective(target.handle_sig)
                                            .value_or(Logic4::Zero(64))
                                            .ToU64()
                                            .value_or(0));
            } else if (target.local_slot.has_value() && *target.local_slot < locals.size()) {
              h = static_cast<uint32_t>(locals[*target.local_slot].ToU64().value_or(0));
            }
            const EvalVal kv = EvalExpr(design, state, *target.key_expr, locals, now, 0);
            const HvlValue hv = rhs_str.has_value() ? HvlValue::FromString(std::string(*rhs_str))
                                                    : HvlValue::FromLogic(rhs);
            if (target.kind == ir::HvlKind::kQueue) {
              if (auto* q = hvl_heap.GetQueue(h); q != nullptr && !q->elems.empty()) {
                const uint64_t idx = kv.logic.ToU64().value_or(0);
                const size_t pos =
                    (idx == 0xFFFF'FFFFu) ? (q->elems.size() - 1u) : static_cast<size_t>(idx);
                if (pos < q->elems.size()) {
                  q->elems[pos] = hv;
                }
              }
            } else if (target.kind == ir::HvlKind::kDynArray) {
              if (auto* da = hvl_heap.GetDynArray(h); da != nullptr) {
                const auto pos = static_cast<size_t>(kv.logic.ToU64().value_or(0));
                if (pos < da->elems.size()) {
                  da->elems[pos] = hv;
                }
              }
            } else if (target.kind == ir::HvlKind::kAssocArray) {
              if (auto* aa = hvl_heap.GetAssocArray(h); aa != nullptr) {
                if (aa->key_is_string) {
                  aa->str_map.insert_or_assign(kv.str, hv);
                } else {
                  const auto key = static_cast<int64_t>(
                      kv.logic.Resize(64, kv.logic.IsSigned()).ToU64().value_or(0));
                  aa->int_map.insert_or_assign(key, hv);
                }
              }
            }
          } else if constexpr (std::is_same_v<T, ir::ObjFieldLval>) {
            const EvalVal base = EvalExpr(design, state, *target.obj_expr, locals, now, 0);
            const auto raw_h = static_cast<uint32_t>(base.logic.ToU64().value_or(0));
            const ir::HvlKind rkind = InferReceiverHvlKind(design, *target.obj_expr);
            if (std::holds_alternative<ir::ScopeHandleIrExpr>(target.obj_expr->node) ||
                rkind == ir::HvlKind::kVirtualInterface) {
              if (raw_h > 0u && (raw_h - 1u) < design.scopes.size()) {
                const ir::SimScope& sc = design.scopes[raw_h - 1u];
                for (SignalId sid : sc.signals) {
                  if (design.signals[sid.Index()].name == target.field_name) {
                    if (target.clocking_skew > 0) {
                      ScheduleClockingSkewWrite(design, state, sid, rhs, target.clocking_skew, now,
                                                driver);
                    } else {
                      CommitSignalWrite(design, state, sid, rhs, driver);
                    }
                    break;
                  }
                }
              }
            } else if (auto* obj = hvl_heap.GetObject(ObjectId(raw_h)); obj != nullptr) {
              const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
              if (const auto fit = cdef.field_index.find(target.field_name);
                  fit != cdef.field_index.end()) {
                obj->fields[fit->second] = rhs_str.has_value()
                                               ? HvlValue::FromString(std::string(*rhs_str))
                                               : HvlValue::FromLogic(rhs);
              }
            }
          }
        },
        lv.target);
  }

  void ScheduleNbaLvalue(const ir::SimDesign& design, const StateBuffer& state,
                         const ir::IrLvalue& lv, const Logic4& rhs,
                         const std::vector<Logic4>& locals, uint64_t now, ProcessId driver) {
    std::visit(
        [&](const auto& target) {
          using T = std::decay_t<decltype(target)>;
          if constexpr (std::is_same_v<T, ir::SignalLval>) {
            std::optional<int64_t> slice_lsb;
            uint32_t slice_w = 0;
            if (target.slice.has_value()) {
              int64_t lsb = target.slice->const_lsb;
              if (target.slice->lsb_expr != nullptr) {
                const EvalVal iv = EvalExpr(design, state, *target.slice->lsb_expr, locals, now, 0);
                if (!iv.logic.IsKnown())
                  return;
                lsb = static_cast<int64_t>(
                    iv.logic.Resize(64, iv.logic.IsSigned()).ToU64().value_or(0));
              }
              slice_lsb = lsb;
              slice_w = target.slice->width;
            }
            if (target.clocking_skew > 0 && mut_state_for_calls_ != nullptr) {
              ScheduleClockingSkewWrite(design, *mut_state_for_calls_, target.signal, rhs,
                                        target.clocking_skew, now, driver);
              return;
            }
            nba_signal_queue.push_back(NbaSignalWrite{
                .sig = target.signal,
                .slice_lsb = slice_lsb,
                .slice_width = slice_w,
                .value = rhs,
                .driver = driver,
            });
          } else if constexpr (std::is_same_v<T, ir::ObjFieldLval>) {
            const EvalVal base = EvalExpr(design, state, *target.obj_expr, locals, now, 0);
            const auto raw_h = static_cast<uint32_t>(base.logic.ToU64().value_or(0));
            const ir::HvlKind rkind = InferReceiverHvlKind(design, *target.obj_expr);
            if (std::holds_alternative<ir::ScopeHandleIrExpr>(target.obj_expr->node) ||
                rkind == ir::HvlKind::kVirtualInterface) {
              if (raw_h > 0u && (raw_h - 1u) < design.scopes.size()) {
                const ir::SimScope& sc = design.scopes[raw_h - 1u];
                for (SignalId sid : sc.signals) {
                  if (design.signals[sid.Index()].name == target.field_name) {
                    if (target.clocking_skew > 0 && mut_state_for_calls_ != nullptr) {
                      ScheduleClockingSkewWrite(design, *mut_state_for_calls_, sid, rhs,
                                                target.clocking_skew, now, driver);
                    } else {
                      nba_signal_queue.push_back(NbaSignalWrite{
                          .sig = sid,
                          .slice_lsb = std::nullopt,
                          .slice_width = 0,
                          .value = rhs,
                          .driver = driver,
                      });
                    }
                    break;
                  }
                }
              }
            }
          } else if constexpr (std::is_same_v<T, ir::ArrayLval>) {
            const ir::SimArray& arr = design.arrays[target.array.Index()];
            const auto lin =
                EvalArrayLinearIndex(design, state, arr, target.indices, locals, now, 0);
            if (!lin.has_value())
              return;
            std::optional<int64_t> slice_lsb;
            uint32_t slice_w = 0;
            if (target.slice.has_value()) {
              slice_lsb = target.slice->const_lsb;
              slice_w = target.slice->width;
            }
            nba_array_queue.push_back(NbaArrayWrite{
                .arr = target.array,
                .linear_idx = *lin,
                .slice_lsb = slice_lsb,
                .slice_width = slice_w,
                .value = rhs,
            });
          } else if constexpr (std::is_same_v<T, ir::ConcatLval>) {
            const Logic4 sized = rhs.Resize(lv.width, false);
            uint32_t cursor = lv.width;
            for (const ir::IrLvalue& part : target.parts) {
              cursor -= part.width;
              const Logic4 slice = ExtractSlice(sized, cursor, part.width, part.is_signed);
              ScheduleNbaLvalue(design, state, part, slice, locals, now, driver);
            }
          }
        },
        lv.target);
  }

  // ===========================================================================
  // Continuous Assign & Gate Evaluation (Scalar + Lock-Free Parallel)
  // ===========================================================================

  Logic4 EvalGateOutput(const ir::SimDesign& design, const StateBuffer& state,
                        const ir::GateEvalSpec& spec, uint64_t now) {
    const std::vector<Logic4> empty_locals;
    const EvalVal d = EvalExpr(design, state, *spec.data_expr, empty_locals, now, 0);
    const uint32_t w = spec.width;

    if (spec.kind == ir::SimGateKind::kBufif1 || spec.kind == ir::SimGateKind::kBufif0 ||
        spec.kind == ir::SimGateKind::kNotif1 || spec.kind == ir::SimGateKind::kNotif0) {
      const EvalVal c = EvalExpr(design, state, *spec.ctrl_expr, empty_locals, now, 0);
      const bool inv_d =
          (spec.kind == ir::SimGateKind::kNotif1 || spec.kind == ir::SimGateKind::kNotif0);
      const bool inv_e =
          (spec.kind == ir::SimGateKind::kBufif0 || spec.kind == ir::SimGateKind::kNotif0);
      const bool broadcast_ctrl = (c.logic.Width() == 1u && w > 1u);
      Logic4 out(w, false);
      for (uint32_t b = 0; b < w; ++b) {
        const Bit4 db = (b < d.logic.Width()) ? d.logic.Bit(b) : Bit4::kZero;
        const Bit4 eb = broadcast_ctrl ? c.logic.Bit(0)
                                       : ((b < c.logic.Width()) ? c.logic.Bit(b) : Bit4::kZero);
        out.SetBit(b, EvalTriBufBit(db, eb, inv_d, inv_e));
      }
      return out;
    }

    if (spec.kind == ir::SimGateKind::kBuf)
      return d.logic.Resize(w, false);
    if (spec.kind == ir::SimGateKind::kNot)
      return d.logic.Resize(w, false).BitNot();

    Logic4 acc = d.logic.Resize(w, false);
    for (const ir::IrExprPtr& ex : spec.extra_inputs) {
      const Logic4 ev = EvalExpr(design, state, *ex, empty_locals, now, 0).logic.Resize(w, false);
      switch (spec.kind) {
        case ir::SimGateKind::kAnd:
        case ir::SimGateKind::kNand:
          acc = acc.BitAnd(ev);
          break;
        case ir::SimGateKind::kOr:
        case ir::SimGateKind::kNor:
          acc = acc.BitOr(ev);
          break;
        case ir::SimGateKind::kXor:
        case ir::SimGateKind::kXnor:
          acc = acc.BitXor(ev);
          break;
        default:
          break;
      }
    }
    if (spec.kind == ir::SimGateKind::kNand || spec.kind == ir::SimGateKind::kNor ||
        spec.kind == ir::SimGateKind::kXnor) {
      acc = acc.BitNot();
    }
    return acc;
  }

  /// Pure read-only evaluation of a continuous assign or gate into `log`.
  void EvalCombinationalIntoLog(const ir::SimDesign& design, const StateBuffer& state,
                                const ir::SimProcess& proc, uint64_t now, SimWriteLog& log) {
    const std::vector<Logic4> empty_locals;
    if (proc.kind == ir::SimProcessKind::kGatePrimitive && proc.gate_spec.has_value()) {
      const ir::GateEvalSpec& spec = *proc.gate_spec;
      Logic4 val = EvalGateOutput(design, state, spec, now);
      if (spec.net_target.has_value()) {
        log.net_writes.push_back(SimWriteLog::NetDriverWrite{
            .proc = proc.id,
            .net = spec.net_target->net,
            .driver = spec.net_target->driver,
            .value = std::move(val),
        });
      } else if (spec.direct_target.has_value()) {
        if (const auto* sl = std::get_if<ir::SignalLval>(&spec.direct_target->target);
            sl != nullptr) {
          std::optional<int64_t> slice_lsb;
          uint32_t slice_w = 0;
          if (sl->slice.has_value() && sl->slice->lsb_expr == nullptr) {
            slice_lsb = sl->slice->const_lsb;
            slice_w = sl->slice->width;
          }
          log.direct_writes.push_back(SimWriteLog::DirectWrite{
              .proc = proc.id,
              .sig = sl->signal,
              .slice_lsb = slice_lsb,
              .slice_width = slice_w,
              .value = std::move(val),
          });
        }
      }
      return;
    }

    if (proc.kind == ir::SimProcessKind::kContinuousAssign) {
      if (proc.cont_net_target.has_value() && proc.cont_rhs != nullptr) {
        EvalVal rv = EvalExpr(design, state, *proc.cont_rhs, empty_locals, now, 0,
                              proc.cont_net_target->width);
        log.net_writes.push_back(SimWriteLog::NetDriverWrite{
            .proc = proc.id,
            .net = proc.cont_net_target->net,
            .driver = proc.cont_net_target->driver,
            .value = std::move(rv.logic),
        });
      } else if (proc.body != nullptr) {
        if (const auto* asgn = std::get_if<ir::AssignIrStmt>(&proc.body->node); asgn != nullptr) {
          EvalVal rv = EvalExpr(design, state, *asgn->rhs, empty_locals, now, 0, asgn->lhs.width);
          if (const auto* sl = std::get_if<ir::SignalLval>(&asgn->lhs.target); sl != nullptr) {
            std::optional<int64_t> slice_lsb;
            uint32_t slice_w = 0;
            if (sl->slice.has_value()) {
              int64_t lsb = sl->slice->const_lsb;
              if (sl->slice->lsb_expr != nullptr) {
                const EvalVal iv =
                    EvalExpr(design, state, *sl->slice->lsb_expr, empty_locals, now, 0);
                if (!iv.logic.IsKnown()) {
                  return;
                }
                lsb = static_cast<int64_t>(
                    iv.logic.Resize(64, iv.logic.IsSigned()).ToU64().value_or(0));
              }
              slice_lsb = lsb;
              slice_w = sl->slice->width;
            }
            log.direct_writes.push_back(SimWriteLog::DirectWrite{
                .proc = proc.id,
                .sig = sl->signal,
                .slice_lsb = slice_lsb,
                .slice_width = slice_w,
                .value = std::move(rv.logic),
            });
          }
        }
      }
    }
  }

  // ===========================================================================
  // Display Formatting & `$readmemh` / `$readmemb`
  // ===========================================================================

  std::string FormatDisplayArgs(const ir::SimDesign& design, const StateBuffer& state,
                                const std::vector<ir::IrExprPtr>& args,
                                const std::vector<Logic4>& locals, uint64_t now) {
    std::string out;
    size_t i = 0;
    while (i < args.size()) {
      const EvalVal v = EvalExpr(design, state, *args[i], locals, now, 0);
      ++i;
      if (!v.is_string) {
        out += FormatDecimal(v.logic, false);
        continue;
      }
      const std::string_view fmt_str = v.str;
      size_t p = 0;
      while (p < fmt_str.size()) {
        if (fmt_str[p] != '%') {
          out.push_back(fmt_str[p++]);
          continue;
        }
        ++p;
        if (p < fmt_str.size() && fmt_str[p] == '%') {
          out.push_back('%');
          ++p;
          continue;
        }
        bool zero_width = false;
        if (p < fmt_str.size() && fmt_str[p] == '0') {
          zero_width = true;
          ++p;
        }
        while (p < fmt_str.size() && std::isdigit(static_cast<unsigned char>(fmt_str[p])) != 0) {
          ++p;
        }
        if (p >= fmt_str.size()) {
          break;
        }
        const auto spec = static_cast<char>(std::tolower(static_cast<unsigned char>(fmt_str[p++])));
        if (i >= args.size()) {
          break;
        }
        const EvalVal arg = EvalExpr(design, state, *args[i++], locals, now, 0);
        switch (spec) {
          case 'd':
            out += FormatDecimal(arg.logic, zero_width);
            break;
          case 'h':
          case 'x':
            out += FormatHex(arg.logic, zero_width);
            break;
          case 'b':
            out += FormatBinary(arg.logic, zero_width);
            break;
          case 't':
            out += fmt::format("{}", arg.logic.ToU64().value_or(now));
            break;
          case 's':
            out += arg.is_string ? arg.str : FormatHex(arg.logic, true);
            break;
          case 'c':
            out.push_back(static_cast<char>(arg.logic.ToU64().value_or(0) & 0xFFu));
            break;
          default:
            out += FormatDecimal(arg.logic, zero_width);
            break;
        }
      }
    }
    return out;
  }

  std::string FormatDisplay(const ir::SimDesign& design, const StateBuffer& state,
                            const ir::DisplayIrStmt& ds, const std::vector<Logic4>& locals,
                            uint64_t now) {
    std::string out = FormatDisplayArgs(design, state, ds.args, locals, now);
    if (ds.kind != ir::DisplayKind::kWrite) {
      out.push_back('\n');
    }
    return out;
  }

  Status ExecReadMem(const ir::SimDesign& design, StateBuffer& state, const ir::ReadMemIrStmt& rm,
                     const std::vector<Logic4>& locals, uint64_t now,
                     const std::filesystem::path& work_dir) {
    const EvalVal fn = EvalExpr(design, state, *rm.filename_expr, locals, now, 0);
    std::filesystem::path fpath(fn.str);
    if (fpath.is_relative()) {
      fpath = work_dir / fpath;
    }
    std::ifstream in(fpath, std::ios::binary);
    if (!in.is_open()) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo, fmt::format("failed to open $readmem file '{}'", fpath.string())));
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string content = ss.str();

    // Tokenize memory file stripping `//` and `/* ... */` comments.
    std::vector<std::string> tokens;
    size_t pos = 0;
    while (pos < content.size()) {
      if (std::isspace(static_cast<unsigned char>(content[pos])) != 0) {
        ++pos;
        continue;
      }
      if (content[pos] == '/' && pos + 1 < content.size() && content[pos + 1] == '/') {
        while (pos < content.size() && content[pos] != '\n')
          ++pos;
        continue;
      }
      if (content[pos] == '/' && pos + 1 < content.size() && content[pos + 1] == '*') {
        pos += 2;
        while (pos + 1 < content.size() && (content[pos] != '*' || content[pos + 1] != '/'))
          ++pos;
        pos = (pos + 1 < content.size()) ? (pos + 2) : content.size();
        continue;
      }
      const size_t start = pos;
      while (pos < content.size() && std::isspace(static_cast<unsigned char>(content[pos])) == 0) {
        ++pos;
      }
      tokens.push_back(content.substr(start, pos - start));
    }

    const ir::SimArray& arr = design.arrays[rm.array.Index()];
    if (arr.dims.size() > 1u) {
      // Row-major load across flattened multi-dimensional unpacked array.
      uint32_t lin = 0;
      for (const std::string& tok : tokens) {
        if (tok.empty())
          continue;
        if (tok[0] == '@') {
          lin = static_cast<uint32_t>(std::strtoull(tok.c_str() + 1, nullptr, 16));
          continue;
        }
        if (lin < arr.total_elems) {
          const std::string lit =
              fmt::format("{}'{}{}", arr.elem_width, rm.is_hex ? 'h' : 'b', tok);
          if (auto lv = Logic4::ParseSvLiteral(lit); lv.has_value()) {
            const auto wr = state.WriteArrayElem(rm.array, lin, *lv);
            (void)wr;
          }
          ++lin;
        }
      }
      return OkStatus();
    }

    // 1D unpacked array (IEEE 1800-2023 §21.4): default address sweep goes from
    // min(left, right) to max(left, right) incrementing by +1; only explicit
    // `start_addr > finish_addr` steps downward (-1).
    const ir::ArrayDimInfo& dim = arr.dims[0];
    int64_t start_addr = std::min(dim.left, dim.right);
    int64_t finish_addr = std::max(dim.left, dim.right);
    if (rm.start_expr != nullptr) {
      const EvalVal sv = EvalExpr(design, state, *rm.start_expr, locals, now, 0);
      start_addr =
          static_cast<int64_t>(sv.logic.Resize(64, sv.logic.IsSigned()).ToU64().value_or(0));
    }
    if (rm.finish_expr != nullptr) {
      const EvalVal fv = EvalExpr(design, state, *rm.finish_expr, locals, now, 0);
      finish_addr =
          static_cast<int64_t>(fv.logic.Resize(64, fv.logic.IsSigned()).ToU64().value_or(0));
    }
    const int64_t step = (start_addr <= finish_addr) ? 1 : -1;
    int64_t cur_addr = start_addr;

    for (const std::string& tok : tokens) {
      if (tok.empty())
        continue;
      if (tok[0] == '@') {
        cur_addr = static_cast<int64_t>(std::strtoull(tok.c_str() + 1, nullptr, 16));
        continue;
      }
      if ((step > 0 && cur_addr > finish_addr) || (step < 0 && cur_addr < finish_addr)) {
        break;
      }
      if (const auto norm = arr.NormalizeIndex(0, cur_addr); norm.has_value()) {
        const std::string lit = fmt::format("{}'{}{}", arr.elem_width, rm.is_hex ? 'h' : 'b', tok);
        if (auto lv = Logic4::ParseSvLiteral(lit); lv.has_value()) {
          const auto wr = state.WriteArrayElem(rm.array, *norm, *lv);
          (void)wr;
        }
      }
      cur_addr += step;
    }
    return OkStatus();
  }

  // ===========================================================================
  // Procedural Continuation Stepper
  // ===========================================================================

  void DisableDescendants(ProcessId parent_id) {
    for (size_t i = 0; i < procs.size(); ++i) {
      if (procs[i].parent_proc == parent_id && !procs[i].finished) {
        const ProcessId cid(static_cast<uint32_t>(i));
        procs[i].finished = true;
        procs[i].frames.clear();
        procs[i].waiting_event = false;
        procs[i].waiting_delay = false;
        procs[i].waiting_fork = false;
        hvl_heap.CancelWaiter(cid);
        DisableDescendants(cid);
      }
    }
  }

  void NotifyForkChildFinished(ProcessId child_id) {
    const ProcessId parent_id = procs[child_id.Index()].parent_proc;
    if (!parent_id.IsValid() || parent_id.Index() >= procs.size()) {
      return;
    }
    ProcRuntime& parent = procs[parent_id.Index()];
    if (!parent.waiting_fork || parent.finished) {
      return;
    }
    const uint32_t group = parent.waiting_fork_group;
    if (parent.wait_any_mode) {
      if (group == 0u || procs[child_id.Index()].fork_group_id == group) {
        parent.waiting_fork = false;
        EnqueueActive(parent_id);
      }
      return;
    }
    bool any_running = false;
    for (const ProcRuntime& c : procs) {
      if (c.parent_proc == parent_id && !c.finished && (group == 0u || c.fork_group_id == group)) {
        any_running = true;
        break;
      }
    }
    if (!any_running) {
      parent.waiting_fork = false;
      EnqueueActive(parent_id);
    }
  }

  void TriggerEventHandle(uint32_t handle, uint64_t now) {
    if (auto* ev = hvl_heap.GetEvent(handle); ev != nullptr) {
      ev->last_triggered_time = now;
      std::vector<ProcessId> waiters = std::move(ev->waiters);
      ev->waiters.clear();
      for (ProcessId w : waiters) {
        if (w.Index() < procs.size() && !procs[w.Index()].finished) {
          procs[w.Index()].waiting_event = false;
          EnqueueActive(w);
        }
      }
    }
  }

  void NotifyProcessFinished(ProcessId pid) {
    if (pid.Index() < procs.size()) {
      std::vector<ProcessId> waiters = std::move(procs[pid.Index()].await_waiters);
      procs[pid.Index()].await_waiters.clear();
      for (ProcessId w : waiters) {
        if (w.Index() < procs.size() && !procs[w.Index()].finished && !procs[w.Index()].killed) {
          EnqueueActive(w);
        }
      }
    }
    NotifyForkChildFinished(pid);
  }

  void KillProcess(ProcessId target) {
    if (target.Index() >= procs.size()) {
      return;
    }
    ProcRuntime& pr = procs[target.Index()];
    if (pr.finished) {
      return;
    }
    pr.killed = true;
    pr.finished = true;
    pr.suspended = false;
    pr.waiting_event = false;
    pr.waiting_delay = false;
    pr.waiting_fork = false;
    pr.frames.clear();
    NotifyProcessFinished(target);
  }

  const std::vector<ir::LocalSlotMeta>* ActiveLocalMetasForProc(const ir::SimDesign& design,
                                                                ProcessId pid) const {
    const auto& frames = procs[pid.Index()].frames;
    for (const auto& frame : std::views::reverse(frames)) {
      if (frame.kind == ExecFrame::Kind::kTaskCall &&
          frame.subprogram_id < design.subprograms.size()) {
        return &design.subprograms[frame.subprogram_id].locals;
      }
    }
    ProcessId cur = pid;
    for (uint32_t guard = 0; guard < 32u && cur.IsValid(); ++guard) {
      if (cur.Index() < design.processes.size()) {
        return &design.processes[cur.Index()].locals;
      }
      cur = procs[cur.Index()].parent_proc;
    }
    return nullptr;
  }

  Status RunProceduralProcess(const ir::SimDesign& design, StateBuffer& state, ProcessId pid,
                              uint64_t now, const std::filesystem::path& work_dir) {
    if (procs[pid.Index()].suspended || procs[pid.Index()].killed || procs[pid.Index()].finished) {
      return OkStatus();
    }
    current_proc_ = pid;
    mut_state_for_calls_ = &state;

    while (!procs[pid.Index()].frames.empty() && !procs[pid.Index()].finished &&
           !procs[pid.Index()].suspended && !procs[pid.Index()].killed && !stop_requested) {
      // Re-fetch on every iteration because `ForkIrStmt` may append to `procs`!
      caller_locals_for_calls_ = &procs[pid.Index()].locals;
      current_this_ = procs[pid.Index()].current_this;
      current_local_metas_ = ActiveLocalMetasForProc(design, pid);
      ExecFrame& top = procs[pid.Index()].frames.back();

      if (top.kind == ExecFrame::Kind::kCycleDelay) {
        if (top.remaining <= 0) {
          procs[pid.Index()].frames.pop_back();
          continue;
        }
        --top.remaining;
        if (top.cycle_clk.IsValid() && top.cycle_clk.Index() < dynamic_waiters.size()) {
          procs[pid.Index()].waiting_event = true;
          dynamic_waiters[top.cycle_clk.Index()].push_back(
              DynamicWaiter{.proc = pid, .edge = top.cycle_edge});
          break;
        }
        procs[pid.Index()].frames.pop_back();
        continue;
      }

      if (top.kind == ExecFrame::Kind::kAlwaysLoop) {
        const ir::IrStmt* body = top.stmt;
        procs[pid.Index()].frames.push_back(
            ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = body});
        continue;
      }

      if (top.kind == ExecFrame::Kind::kBlock) {
        const auto& blk = std::get<ir::BlockIrStmt>(top.stmt->node);
        if (top.index >= blk.stmts.size()) {
          procs[pid.Index()].frames.pop_back();
          continue;
        }
        const ir::IrStmt* next = blk.stmts[top.index++].get();
        procs[pid.Index()].frames.push_back(
            ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = next});
        continue;
      }

      if (top.kind == ExecFrame::Kind::kTaskCall) {
        const ir::SimSubprogram& sub = design.subprograms[top.subprogram_id];
        if (top.index >= sub.body.size()) {
          FinishTaskCallFrame(design, state, procs[pid.Index()], now, pid);
          continue;
        }
        const ir::IrStmt* next = sub.body[top.index++].get();
        procs[pid.Index()].frames.push_back(
            ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = next});
        continue;
      }

      if (top.kind == ExecFrame::Kind::kRepeat) {
        if (top.remaining <= 0) {
          procs[pid.Index()].frames.pop_back();
          continue;
        }
        --top.remaining;
        const auto& rep = std::get<ir::RepeatIrStmt>(top.stmt->node);
        procs[pid.Index()].frames.push_back(
            ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = rep.body.get()});
        continue;
      }

      if (top.kind == ExecFrame::Kind::kForever) {
        const auto& fv = std::get<ir::ForeverIrStmt>(top.stmt->node);
        procs[pid.Index()].frames.push_back(
            ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = fv.body.get()});
        continue;
      }

      if (top.kind == ExecFrame::Kind::kWhile) {
        const auto& wh = std::get<ir::WhileIrStmt>(top.stmt->node);
        if (top.index == 0 && wh.is_do_while) {
          top.index = 1;
          procs[pid.Index()].frames.push_back(
              ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = wh.body.get()});
          continue;
        }
        const EvalVal c = EvalExpr(design, state, *wh.cond, procs[pid.Index()].locals, now, 0);
        if (!c.logic.IsTrue()) {
          procs[pid.Index()].frames.pop_back();
          continue;
        }
        top.index = 1;
        procs[pid.Index()].frames.push_back(
            ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = wh.body.get()});
        continue;
      }

      if (top.kind == ExecFrame::Kind::kFor) {
        const auto& fs = std::get<ir::ForIrStmt>(top.stmt->node);
        // Phases: 0 = run init, 1 = check cond & run body, 2 = run step then goto 1.
        if (top.index == 0) {
          top.index = 1;
          for (size_t k = fs.init.size(); k-- > 0;) {
            procs[pid.Index()].frames.push_back(
                ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = fs.init[k].get()});
          }
          continue;
        }
        if (top.index == 2) {
          top.index = 1;
          for (size_t k = fs.step.size(); k-- > 0;) {
            procs[pid.Index()].frames.push_back(
                ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = fs.step[k].get()});
          }
          continue;
        }
        if (fs.cond != nullptr) {
          const EvalVal c = EvalExpr(design, state, *fs.cond, procs[pid.Index()].locals, now, 0);
          if (!c.logic.IsTrue()) {
            procs[pid.Index()].frames.pop_back();
            continue;
          }
        }
        top.index = 2;
        procs[pid.Index()].frames.push_back(
            ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = fs.body.get()});
        continue;
      }

      // Kind::kStmt — pop statement frame and execute it!
      const ir::IrStmt* cur_stmt = top.stmt;
      procs[pid.Index()].frames.pop_back();
      if (cur_stmt == nullptr) {
        continue;
      }

      bool suspended = false;
      Status st = OkStatus();
      std::visit(
          [&](const auto& node) {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, ir::NopStmt>) {
              // nothing
            } else if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
              procs[pid.Index()].frames.push_back(
                  ExecFrame{.kind = ExecFrame::Kind::kBlock, .stmt = cur_stmt, .index = 0});
            } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
              const EvalVal rhs = EvalExpr(design, state, *node.rhs, procs[pid.Index()].locals, now,
                                           0, node.lhs.width);
              if (node.non_blocking) {
                ScheduleNbaLvalue(design, state, node.lhs, rhs.logic, procs[pid.Index()].locals,
                                  now, pid);
              } else {
                CommitBlockingLvalue(
                    design, state, node.lhs, rhs.logic, procs[pid.Index()].locals, now, pid,
                    rhs.is_string ? std::optional<std::string_view>(rhs.str) : std::nullopt);
              }
            } else if constexpr (std::is_same_v<T, ir::ForceReleaseIrStmt>) {
              if (node.is_force && node.rhs != nullptr) {
                const EvalVal v =
                    EvalExpr(design, state, *node.rhs, procs[pid.Index()].locals, now, 0);
                const auto prev = state.ReadEffective(node.signal);
                const auto changed = state.Force(node.signal, v.logic);
                const auto cur = state.ReadEffective(node.signal);
                if (changed.has_value() && *changed && prev.has_value() && cur.has_value()) {
                  OnSignalChanged(node.signal, *prev, *cur, pid);
                }
              } else {
                const auto prev = state.ReadEffective(node.signal);
                const auto changed = state.Release(node.signal);
                const auto cur = state.ReadEffective(node.signal);
                if (changed.has_value() && *changed && prev.has_value() && cur.has_value()) {
                  OnSignalChanged(node.signal, *prev, *cur, pid);
                }
              }
            } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
              const EvalVal c =
                  EvalExpr(design, state, *node.cond, procs[pid.Index()].locals, now, 0);
              const bool taken = c.logic.IsTrue();
              if (owner_kernel_ != nullptr && owner_kernel_->hook_ != nullptr) {
                owner_kernel_->hook_->OnBranchDecision(BranchDecision{
                    .time = now,
                    .delta = current_delta,
                    .process = pid,
                    .loc = cur_stmt->loc,
                    .kind = "if",
                    .condition = node.cond_text,
                    .evaluated = c.logic.FormatCompactSv(),
                    .taken = taken,
                    .arm_index = taken ? 0 : (node.else_branch != nullptr ? 1 : -1),
                });
              }
              if (taken) {
                procs[pid.Index()].frames.push_back(
                    ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = node.then_branch.get()});
              } else if (node.else_branch != nullptr) {
                procs[pid.Index()].frames.push_back(
                    ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = node.else_branch.get()});
              }
            } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
              const EvalVal sel =
                  EvalExpr(design, state, *node.selector, procs[pid.Index()].locals, now, 0);
              const ir::CaseIrItem* def_item = nullptr;
              bool matched = false;
              int32_t matched_arm = -1;
              int32_t arm_idx = 0;
              for (const ir::CaseIrItem& item : node.items) {
                if (item.is_default) {
                  def_item = &item;
                  continue;
                }
                for (const ir::IrExprPtr& pat : item.patterns) {
                  const EvalVal pv =
                      EvalExpr(design, state, *pat, procs[pid.Index()].locals, now, 0);
                  const bool eq = (node.kind == ir::IrCaseKind::kCase)
                                      ? EvalCaseEq(sel.logic, pv.logic, false).IsTrue()
                                      : EvalWildEq(sel.logic, pv.logic, false).IsTrue();
                  if (eq) {
                    procs[pid.Index()].frames.push_back(
                        ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = item.body.get()});
                    matched = true;
                    matched_arm = arm_idx;
                    break;
                  }
                }
                if (matched)
                  break;
                ++arm_idx;
              }
              if (!matched && def_item != nullptr) {
                procs[pid.Index()].frames.push_back(
                    ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = def_item->body.get()});
              }
              if (owner_kernel_ != nullptr && owner_kernel_->hook_ != nullptr) {
                const char* ckind = "case";
                if (node.kind == ir::IrCaseKind::kCasex) {
                  ckind = "casex";
                } else if (node.kind == ir::IrCaseKind::kCasez) {
                  ckind = "casez";
                }
                owner_kernel_->hook_->OnBranchDecision(BranchDecision{
                    .time = now,
                    .delta = current_delta,
                    .process = pid,
                    .loc = cur_stmt->loc,
                    .kind = ckind,
                    .condition = node.selector_text,
                    .evaluated = sel.logic.FormatCompactSv(),
                    .taken = matched || (def_item != nullptr),
                    .arm_index = matched_arm,
                });
              }
            } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
              procs[pid.Index()].frames.push_back(
                  ExecFrame{.kind = ExecFrame::Kind::kFor, .stmt = cur_stmt, .index = 0});
            } else if constexpr (std::is_same_v<T, ir::WhileIrStmt>) {
              procs[pid.Index()].frames.push_back(
                  ExecFrame{.kind = ExecFrame::Kind::kWhile, .stmt = cur_stmt, .index = 0});
            } else if constexpr (std::is_same_v<T, ir::RepeatIrStmt>) {
              const EvalVal cnt =
                  EvalExpr(design, state, *node.count, procs[pid.Index()].locals, now, 0);
              const auto n = static_cast<int64_t>(
                  cnt.logic.Resize(64, cnt.logic.IsSigned()).ToU64().value_or(0));
              if (n > 0) {
                procs[pid.Index()].frames.push_back(
                    ExecFrame{.kind = ExecFrame::Kind::kRepeat, .stmt = cur_stmt, .remaining = n});
              }
            } else if constexpr (std::is_same_v<T, ir::ForeverIrStmt>) {
              procs[pid.Index()].frames.push_back(
                  ExecFrame{.kind = ExecFrame::Kind::kForever, .stmt = cur_stmt});
            } else if constexpr (std::is_same_v<T, ir::DelayIrStmt>) {
              const EvalVal dv =
                  EvalExpr(design, state, *node.delay, procs[pid.Index()].locals, now, 0);
              const uint64_t ticks = dv.logic.ToU64().value_or(0);
              if (node.body != nullptr) {
                procs[pid.Index()].frames.push_back(
                    ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = node.body.get()});
              }
              if (ticks == 0u) {
                inactive_queue.push_back(pid);
              } else {
                procs[pid.Index()].waiting_delay = true;
                time_wheel[now + ticks].wake_procs.push_back(pid);
              }
              suspended = true;
            } else if constexpr (std::is_same_v<T, ir::EventWaitIrStmt>) {
              if (node.body != nullptr) {
                procs[pid.Index()].frames.push_back(
                    ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = node.body.get()});
              }
              procs[pid.Index()].waiting_event = true;
              for (const ir::Sensitivity& ev : node.events) {
                dynamic_waiters[ev.signal.Index()].push_back(
                    DynamicWaiter{.proc = pid, .edge = ev.edge});
              }
              suspended = true;
            } else if constexpr (std::is_same_v<T, ir::WaitCondIrStmt>) {
              const EvalVal c =
                  EvalExpr(design, state, *node.cond, procs[pid.Index()].locals, now, 0);
              if (c.logic.IsTrue()) {
                if (node.body != nullptr) {
                  procs[pid.Index()].frames.push_back(
                      ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = node.body.get()});
                }
              } else {
                procs[pid.Index()].frames.push_back(
                    ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = cur_stmt});
                suspended = true;
              }
            } else if constexpr (std::is_same_v<T, ir::TaskCallIrStmt>) {
              if (node.subprogram_id < design.subprograms.size()) {
                const ir::SimSubprogram& sub = design.subprograms[node.subprogram_id];
                if (sub.is_dpi_import) {
                  (void)EvalDpiCall(design, state, sub, node.args, node.arg_lvals,
                                    procs[pid.Index()].locals, now, 0);
                  if (runtime_error.has_value()) {
                    st = std::unexpected(*runtime_error);
                  }
                } else {
                  std::vector<Logic4> callee_locals;
                  callee_locals.reserve(sub.locals.size());
                  for (const ir::LocalSlotMeta& m : sub.locals) {
                    callee_locals.push_back(m.init_val);
                  }
                  for (size_t i = 0; i < sub.args.size() && i < node.args.size(); ++i) {
                    if (sub.args[i].dir != ir::ArgDir::kOutput) {
                      const EvalVal av =
                          EvalExpr(design, state, *node.args[i], procs[pid.Index()].locals, now, 0,
                                   sub.args[i].width);
                      callee_locals[sub.args[i].local_slot] =
                          av.logic.Resize(sub.args[i].width, sub.args[i].is_signed);
                    }
                  }
                  ExecFrame tf;
                  tf.kind = ExecFrame::Kind::kTaskCall;
                  tf.subprogram_id = node.subprogram_id;
                  tf.index = 0;
                  tf.out_lvals = &node.arg_lvals;
                  tf.saved_locals = std::move(procs[pid.Index()].locals);
                  tf.saved_this = procs[pid.Index()].current_this;
                  procs[pid.Index()].locals = std::move(callee_locals);
                  procs[pid.Index()].frames.push_back(std::move(tf));
                }
              }
            } else if constexpr (std::is_same_v<T, ir::ReturnIrStmt>) {
              while (!procs[pid.Index()].frames.empty() &&
                     procs[pid.Index()].frames.back().kind != ExecFrame::Kind::kTaskCall) {
                procs[pid.Index()].frames.pop_back();
              }
              if (!procs[pid.Index()].frames.empty() &&
                  procs[pid.Index()].frames.back().kind == ExecFrame::Kind::kTaskCall) {
                const ir::SimSubprogram& sub =
                    design.subprograms[procs[pid.Index()].frames.back().subprogram_id];
                if (node.value != nullptr && !sub.returns_void &&
                    sub.return_slot < procs[pid.Index()].locals.size()) {
                  const EvalVal rv = EvalExpr(design, state, *node.value, procs[pid.Index()].locals,
                                              now, 0, sub.return_width);
                  procs[pid.Index()].locals[sub.return_slot] =
                      rv.logic.Resize(sub.return_width, sub.return_signed);
                }
                FinishTaskCallFrame(design, state, procs[pid.Index()], now, pid);
              }
            } else if constexpr (std::is_same_v<T, ir::BreakIrStmt>) {
              while (!procs[pid.Index()].frames.empty()) {
                const auto k = procs[pid.Index()].frames.back().kind;
                procs[pid.Index()].frames.pop_back();
                if (k == ExecFrame::Kind::kFor || k == ExecFrame::Kind::kWhile ||
                    k == ExecFrame::Kind::kRepeat || k == ExecFrame::Kind::kForever) {
                  break;
                }
              }
            } else if constexpr (std::is_same_v<T, ir::ContinueIrStmt>) {
              while (!procs[pid.Index()].frames.empty()) {
                const auto k = procs[pid.Index()].frames.back().kind;
                if (k == ExecFrame::Kind::kFor || k == ExecFrame::Kind::kWhile ||
                    k == ExecFrame::Kind::kRepeat || k == ExecFrame::Kind::kForever) {
                  break;
                }
                procs[pid.Index()].frames.pop_back();
              }
            } else if constexpr (std::is_same_v<T, ir::DisplayIrStmt>) {
              if (node.kind == ir::DisplayKind::kStrobe) {
                strobe_queue.push_back(
                    StrobeEntry{.stmt = &node, .locals_snapshot = procs[pid.Index()].locals});
              } else {
                stdout_buf += FormatDisplay(design, state, node, procs[pid.Index()].locals, now);
                if (node.kind == ir::DisplayKind::kFatal) {
                  stop_requested = true;
                }
              }
            } else if constexpr (std::is_same_v<T, ir::ReadMemIrStmt>) {
              st = ExecReadMem(design, state, node, procs[pid.Index()].locals, now, work_dir);
            } else if constexpr (std::is_same_v<T, ir::FinishIrStmt>) {
              stop_requested = true;
            } else if constexpr (std::is_same_v<T, ir::AssertIrStmt>) {
              const EvalVal c =
                  EvalExpr(design, state, *node.cond, procs[pid.Index()].locals, now, 0);
              const bool ok = c.logic.IsTrue();
              const char* kstr = "assert";
              if (node.kind == ir::AssertKind::kAssume) {
                kstr = "assume";
              } else if (node.kind == ir::AssertKind::kCover) {
                kstr = "cover";
              }
              AssertionOutcome outcome = AssertionOutcome::kPass;
              if (node.kind == ir::AssertKind::kCover) {
                outcome = ok ? AssertionOutcome::kCover : AssertionOutcome::kVacuous;
                if (ok) {
                  ++assertions_covered;
                }
              } else if (ok) {
                outcome = AssertionOutcome::kPass;
                ++assertions_passed;
              } else {
                outcome = AssertionOutcome::kFail;
                ++assertions_failed;
              }
              RecordAssertionEvent(AssertionEvent{
                  .time = now,
                  .cycle = 0,
                  .label = node.label.empty() ? fmt::format("imm_assert_L{}", cur_stmt->loc.line)
                                              : node.label,
                  .kind = kstr,
                  .outcome = outcome,
                  .is_concurrent = false,
                  .loc = cur_stmt->loc,
                  .message = ok ? fmt::format("({}) passed", node.cond_text)
                                : fmt::format("({}) failed (evaluated {})", node.cond_text,
                                              c.logic.FormatCompactSv()),
              });
              if (ok) {
                if (node.pass_stmt != nullptr) {
                  procs[pid.Index()].frames.push_back(
                      ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = node.pass_stmt.get()});
                }
              } else if (node.fail_stmt != nullptr) {
                procs[pid.Index()].frames.push_back(
                    ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = node.fail_stmt.get()});
              }
            } else if constexpr (std::is_same_v<T, ir::ForkIrStmt>) {
              // IEEE 1800-2023 §9.3.2: fork..join / join_any / join_none
              if (!node.branches.empty()) {
                const uint32_t gid = next_fork_group_id++;
                const std::vector<Logic4> parent_locals = procs[pid.Index()].locals;
                const ObjectId parent_this = procs[pid.Index()].current_this;
                for (const ir::IrStmtPtr& br : node.branches) {
                  const ProcessId child_pid(static_cast<uint32_t>(procs.size()));
                  ProcRuntime child;
                  child.locals = parent_locals;
                  child.parent_proc = pid;
                  child.fork_group_id = gid;
                  child.current_this = parent_this;
                  child.frames.push_back(
                      ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = br.get()});
                  procs.push_back(std::move(child));
                  EnqueueActive(child_pid);
                }
                if (node.join_kind == ir::IrForkJoinKind::kJoin ||
                    node.join_kind == ir::IrForkJoinKind::kJoinAny) {
                  procs[pid.Index()].waiting_fork = true;
                  procs[pid.Index()].waiting_fork_group = gid;
                  procs[pid.Index()].wait_any_mode =
                      (node.join_kind == ir::IrForkJoinKind::kJoinAny);
                  suspended = true;
                }
              }
            } else if constexpr (std::is_same_v<T, ir::WaitForkIrStmt>) {
              // IEEE 1800-2023 §9.6.1: suspend until all active children finish.
              bool any_running = false;
              for (const ProcRuntime& c : procs) {
                if (c.parent_proc == pid && !c.finished) {
                  any_running = true;
                  break;
                }
              }
              if (any_running) {
                procs[pid.Index()].waiting_fork = true;
                procs[pid.Index()].waiting_fork_group = 0u;
                procs[pid.Index()].wait_any_mode = false;
                suspended = true;
              }
            } else if constexpr (std::is_same_v<T, ir::DisableForkIrStmt>) {
              // IEEE 1800-2023 §9.6.3: terminate all child processes spawned by this process.
              DisableDescendants(pid);
            } else if constexpr (std::is_same_v<T, ir::DisableBlockIrStmt>) {
              // IEEE 1800-2023 §9.6.2: unwind execution stack out of named `begin : lbl` block.
              auto& fstack = procs[pid.Index()].frames;
              bool found = false;
              for (const auto& frame : std::views::reverse(fstack)) {
                if (frame.kind == ExecFrame::Kind::kBlock && frame.stmt != nullptr) {
                  if (const auto* blk = std::get_if<ir::BlockIrStmt>(&frame.stmt->node);
                      blk != nullptr && blk->label == node.target_block) {
                    found = true;
                    break;
                  }
                }
              }
              if (found) {
                while (!fstack.empty()) {
                  ExecFrame popped = std::move(fstack.back());
                  fstack.pop_back();
                  if (popped.kind == ExecFrame::Kind::kBlock && popped.stmt != nullptr) {
                    if (const auto* blk = std::get_if<ir::BlockIrStmt>(&popped.stmt->node);
                        blk != nullptr && blk->label == node.target_block) {
                      break;
                    }
                  }
                }
              }
            } else if constexpr (std::is_same_v<T, ir::CastIrStmt>) {
              // IEEE 1800-2023 §6.24.2: task form of `$cast` raises runtime error on mismatch.
              const EvalVal src_v =
                  EvalExpr(design, state, *node.src, procs[pid.Index()].locals, now, 0);
              const bool ok = PerformCheckedCast(
                  design, state, node.dest, src_v.logic,
                  src_v.is_string ? std::optional<std::string_view>(src_v.str) : std::nullopt,
                  procs[pid.Index()].locals, now, pid);
              if (!ok) {
                runtime_error = Error::Make(ErrorCode::kRuntime,
                                            "$cast failed: incompatible runtime type or enum value",
                                            cur_stmt->loc);
                stop_requested = true;
                st = std::unexpected(*runtime_error);
              }
            } else if constexpr (std::is_same_v<T, ir::FileIoIrStmt>) {
              const auto fd = (node.fd_expr != nullptr)
                                  ? static_cast<int32_t>(EvalExpr(design, state, *node.fd_expr,
                                                                  procs[pid.Index()].locals, now, 0)
                                                             .logic.Resize(32, true)
                                                             .ToU64()
                                                             .value_or(0))
                                  : 0;
              if (node.kind == ir::FileIoIrStmt::Kind::kFclose) {
                if (const auto fit = open_files.find(fd); fit != open_files.end()) {
                  fit->second->stream.close();
                  open_files.erase(fit);
                }
              } else if (node.kind == ir::FileIoIrStmt::Kind::kFwrite ||
                         node.kind == ir::FileIoIrStmt::Kind::kFdisplay) {
                if (const auto fit = open_files.find(fd);
                    fit != open_files.end() && fit->second->stream.is_open()) {
                  std::string formatted =
                      FormatDisplayArgs(design, state, node.args, procs[pid.Index()].locals, now);
                  fit->second->stream << formatted;
                  if (node.kind == ir::FileIoIrStmt::Kind::kFdisplay) {
                    fit->second->stream << '\n';
                  }
                  fit->second->stream.flush();
                }
              } else if (node.kind == ir::FileIoIrStmt::Kind::kFgets) {
                if (const auto fit = open_files.find(fd);
                    fit != open_files.end() && fit->second->stream.is_open() &&
                    !node.arg_lvals.empty() && node.arg_lvals[0].has_value()) {
                  std::string line;
                  if (std::getline(fit->second->stream, line)) {
                    if (!fit->second->stream.eof()) {
                      line.push_back('\n');
                    }
                    CommitBlockingLvalue(design, state, *node.arg_lvals[0], Logic4::Zero(64),
                                         procs[pid.Index()].locals, now, pid,
                                         std::string_view(line));
                  }
                }
              } else if (node.kind == ir::FileIoIrStmt::Kind::kFscanf && !node.args.empty()) {
                const EvalVal fmt_v =
                    EvalExpr(design, state, *node.args[0], procs[pid.Index()].locals, now, 0);
                (void)ExecFscanfImpl(design, fd, fmt_v.str, node.arg_lvals, 1u,
                                     procs[pid.Index()].locals, now);
              }
            } else if constexpr (std::is_same_v<T, ir::TriggerEventIrStmt>) {
              // IEEE 1800-2023 §15.5.1: `-> ev` (immediate) vs `->> ev` (NBA region).
              const uint32_t h = node.event_sig.IsValid()
                                     ? static_cast<uint32_t>(state.ReadEffective(node.event_sig)
                                                                 .value_or(Logic4::Zero(64))
                                                                 .ToU64()
                                                                 .value_or(0))
                                     : 0u;
              if (node.non_blocking) {
                nba_event_triggers.push_back(h);
              } else {
                TriggerEventHandle(h, now);
              }
            } else if constexpr (std::is_same_v<T, ir::WaitEventHandleIrStmt>) {
              const uint32_t h = node.event_sig.IsValid()
                                     ? static_cast<uint32_t>(state.ReadEffective(node.event_sig)
                                                                 .value_or(Logic4::Zero(64))
                                                                 .ToU64()
                                                                 .value_or(0))
                                     : 0u;
              if (node.body != nullptr) {
                procs[pid.Index()].frames.push_back(
                    ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = node.body.get()});
              }
              if (auto* ev = hvl_heap.GetEvent(h); ev != nullptr) {
                ev->waiters.push_back(pid);
                procs[pid.Index()].waiting_event = true;
                suspended = true;
              }
            } else if constexpr (std::is_same_v<T, ir::CycleDelayIrStmt>) {
              const EvalVal cv =
                  EvalExpr(design, state, *node.cycles, procs[pid.Index()].locals, now, 0);
              const auto n = static_cast<int64_t>(cv.logic.ToU64().value_or(0));
              if (node.body != nullptr) {
                procs[pid.Index()].frames.push_back(
                    ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = node.body.get()});
              }
              SignalId clk_sig = node.clock_sig;
              ir::IrEdge clk_edge = node.clock_edge;
              if (!clk_sig.IsValid() && !design.clockings.empty()) {
                clk_sig = design.clockings[0].clock_sig;
                clk_edge = design.clockings[0].clock_edge;
              }
              if (n > 0 && clk_sig.IsValid()) {
                procs[pid.Index()].frames.push_back(ExecFrame{
                    .kind = ExecFrame::Kind::kCycleDelay,
                    .remaining = n,
                    .cycle_clk = clk_sig,
                    .cycle_edge = clk_edge,
                });
              }
            } else if constexpr (std::is_same_v<T, ir::HvlMethodCallIrStmt>) {
              const EvalVal recv =
                  EvalExpr(design, state, *node.receiver, procs[pid.Index()].locals, now, 0);
              const ir::HvlKind rkind = InferReceiverHvlKind(design, *node.receiver);
              const auto h = static_cast<uint32_t>(recv.logic.ToU64().value_or(0));

              if (rkind == ir::HvlKind::kCovergroup) {
                const auto* cg_slot = hvl_heap.GetCovergroup(h);
                if (cg_slot != nullptr && owner_kernel_ != nullptr &&
                    owner_kernel_->coverage_ != nullptr) {
                  if (node.method == "sample") {
                    SampleCovergroupInstance(design, state, h, node.args, procs[pid.Index()].locals,
                                             now, 0);
                  } else if (node.method == "start") {
                    owner_kernel_->coverage_->Start(cg_slot->collector_handle);
                  } else if (node.method == "stop") {
                    owner_kernel_->coverage_->Stop(cg_slot->collector_handle);
                  }
                }
              } else if (rkind == ir::HvlKind::kProcess) {
                if (h > 0u && (h - 1u) < procs.size()) {
                  const ProcessId target_pid(h - 1u);
                  if (node.method == "kill") {
                    KillProcess(target_pid);
                    if (target_pid == pid) {
                      suspended = true;
                    }
                  } else if (node.method == "suspend") {
                    if (!procs[target_pid.Index()].finished && !procs[target_pid.Index()].killed) {
                      procs[target_pid.Index()].suspended = true;
                      if (target_pid == pid) {
                        suspended = true;
                      }
                    }
                  } else if (node.method == "resume") {
                    if (procs[target_pid.Index()].suspended &&
                        !procs[target_pid.Index()].finished && !procs[target_pid.Index()].killed) {
                      procs[target_pid.Index()].suspended = false;
                      EnqueueActive(target_pid);
                    }
                  } else if (node.method == "await") {
                    if (!procs[target_pid.Index()].finished && target_pid != pid) {
                      procs[target_pid.Index()].await_waiters.push_back(pid);
                      suspended = true;
                    }
                  }
                }
              } else if (rkind == ir::HvlKind::kSemaphore) {
                auto* sem = hvl_heap.GetSemaphore(h);
                if (sem != nullptr) {
                  int64_t n = 1;
                  if (!node.args.empty()) {
                    const EvalVal nv =
                        EvalExpr(design, state, *node.args[0], procs[pid.Index()].locals, now, 0);
                    n = static_cast<int64_t>(
                        nv.logic.Resize(64, nv.logic.IsSigned()).ToU64().value_or(1));
                  }
                  if (node.method == "get") {
                    if (sem->keys >= n && sem->waiters.empty()) {
                      sem->keys -= n;
                    } else {
                      sem->waiters.push_back(SemaphoreSlot::Waiter{.proc = pid, .requested = n});
                      procs[pid.Index()].frames.push_back(
                          ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = cur_stmt});
                      suspended = true;
                    }
                  } else if (node.method == "put") {
                    sem->keys += n;
                    while (!sem->waiters.empty() && sem->keys >= sem->waiters.front().requested) {
                      const ProcessId w = sem->waiters.front().proc;
                      sem->waiters.pop_front();
                      EnqueueActive(w);
                    }
                  }
                }
              } else if (rkind == ir::HvlKind::kMailbox) {
                auto* mb = hvl_heap.GetMailbox(h);
                if (mb != nullptr) {
                  if (node.method == "put" && !node.args.empty()) {
                    if (mb->bound == 0u || mb->queue.size() < mb->bound) {
                      const EvalVal item =
                          EvalExpr(design, state, *node.args[0], procs[pid.Index()].locals, now, 0);
                      mb->queue.push_back(item.is_string ? HvlValue::FromString(item.str)
                                                         : HvlValue::FromLogic(item.logic));
                      if (!mb->get_waiters.empty()) {
                        const ProcessId w = mb->get_waiters.front();
                        mb->get_waiters.pop_front();
                        EnqueueActive(w);
                      }
                    } else {
                      mb->put_waiters.push_back(pid);
                      procs[pid.Index()].frames.push_back(
                          ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = cur_stmt});
                      suspended = true;
                    }
                  } else if ((node.method == "get" || node.method == "peek") &&
                             !node.arg_lvals.empty()) {
                    if (!mb->queue.empty()) {
                      const HvlValue val = mb->queue.front();
                      if (node.method == "get") {
                        mb->queue.pop_front();
                        if (!mb->put_waiters.empty()) {
                          const ProcessId w = mb->put_waiters.front();
                          mb->put_waiters.pop_front();
                          EnqueueActive(w);
                        }
                      }
                      if (node.arg_lvals[0].has_value()) {
                        CommitBlockingLvalue(design, state, *node.arg_lvals[0], val.bits,
                                             procs[pid.Index()].locals, now, pid,
                                             val.is_string
                                                 ? std::optional<std::string_view>(val.str)
                                                 : std::nullopt);
                      }
                    } else {
                      mb->get_waiters.push_back(pid);
                      procs[pid.Index()].frames.push_back(
                          ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = cur_stmt});
                      suspended = true;
                    }
                  }
                }
              } else if (rkind == ir::HvlKind::kQueue) {
                auto* q = hvl_heap.GetQueue(h);
                if (q != nullptr) {
                  if (node.method == "push_back" && !node.args.empty()) {
                    const EvalVal v =
                        EvalExpr(design, state, *node.args[0], procs[pid.Index()].locals, now, 0);
                    q->elems.push_back(v.is_string ? HvlValue::FromString(v.str)
                                                   : HvlValue::FromLogic(v.logic));
                  } else if (node.method == "push_front" && !node.args.empty()) {
                    const EvalVal v =
                        EvalExpr(design, state, *node.args[0], procs[pid.Index()].locals, now, 0);
                    q->elems.push_front(v.is_string ? HvlValue::FromString(v.str)
                                                    : HvlValue::FromLogic(v.logic));
                  } else if (node.method == "pop_back" && !q->elems.empty()) {
                    q->elems.pop_back();
                  } else if (node.method == "pop_front" && !q->elems.empty()) {
                    q->elems.pop_front();
                  } else if (node.method == "insert" && node.args.size() >= 2) {
                    const auto idx = static_cast<size_t>(
                        EvalExpr(design, state, *node.args[0], procs[pid.Index()].locals, now, 0)
                            .logic.ToU64()
                            .value_or(0));
                    const EvalVal v =
                        EvalExpr(design, state, *node.args[1], procs[pid.Index()].locals, now, 0);
                    const size_t pos = std::min(idx, q->elems.size());
                    q->elems.insert(
                        q->elems.begin() + static_cast<std::ptrdiff_t>(pos),
                        v.is_string ? HvlValue::FromString(v.str) : HvlValue::FromLogic(v.logic));
                  } else if (node.method == "delete") {
                    if (node.args.empty()) {
                      q->elems.clear();
                    } else {
                      const auto idx = static_cast<size_t>(
                          EvalExpr(design, state, *node.args[0], procs[pid.Index()].locals, now, 0)
                              .logic.ToU64()
                              .value_or(0));
                      if (idx < q->elems.size()) {
                        q->elems.erase(q->elems.begin() + static_cast<std::ptrdiff_t>(idx));
                      }
                    }
                  }
                }
              } else if (rkind == ir::HvlKind::kDynArray) {
                if (node.method == "delete") {
                  if (auto* da = hvl_heap.GetDynArray(h); da != nullptr) {
                    da->elems.clear();
                  }
                }
              } else if (rkind == ir::HvlKind::kAssocArray) {
                if (node.method == "delete") {
                  if (auto* aa = hvl_heap.GetAssocArray(h); aa != nullptr) {
                    if (node.args.empty()) {
                      aa->int_map.clear();
                      aa->str_map.clear();
                    } else {
                      const EvalVal kv =
                          EvalExpr(design, state, *node.args[0], procs[pid.Index()].locals, now, 0);
                      if (aa->key_is_string) {
                        aa->str_map.erase(kv.str);
                      } else {
                        const auto key = static_cast<int64_t>(
                            kv.logic.Resize(64, kv.logic.IsSigned()).ToU64().value_or(0));
                        aa->int_map.erase(key);
                      }
                    }
                  }
                }
              } else if (const auto* obj = hvl_heap.GetObject(ObjectId(h)); obj != nullptr) {
                // OOP class virtual task / void-method call!
                const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
                if (const auto mit = cdef.vtable.find(node.method); mit != cdef.vtable.end()) {
                  const ir::SimSubprogram& sub = design.subprograms[mit->second];
                  std::vector<Logic4> callee_locals;
                  callee_locals.reserve(sub.locals.size());
                  for (const ir::LocalSlotMeta& m : sub.locals) {
                    callee_locals.push_back(m.init_val);
                  }
                  for (size_t i = 0; i < sub.args.size() && i < node.args.size(); ++i) {
                    if (sub.args[i].dir != ir::ArgDir::kOutput) {
                      const EvalVal av =
                          EvalExpr(design, state, *node.args[i], procs[pid.Index()].locals, now, 0,
                                   sub.args[i].width);
                      callee_locals[sub.args[i].local_slot] =
                          av.logic.Resize(sub.args[i].width, sub.args[i].is_signed);
                    }
                  }
                  ExecFrame tf;
                  tf.kind = ExecFrame::Kind::kTaskCall;
                  tf.subprogram_id = mit->second;
                  tf.index = 0;
                  tf.out_lvals = &node.arg_lvals;
                  tf.saved_locals = std::move(procs[pid.Index()].locals);
                  tf.saved_this = procs[pid.Index()].current_this;
                  procs[pid.Index()].locals = std::move(callee_locals);
                  procs[pid.Index()].current_this = ObjectId(h);
                  procs[pid.Index()].frames.push_back(std::move(tf));
                }
              }
            } else if constexpr (std::is_same_v<T, ir::RandomizeIrStmt>) {
              (void)EvalRandomizeExpr(design, state, node.expr, procs[pid.Index()].locals, now, 0);
            } else if constexpr (std::is_same_v<T, ir::CrvModeIrStmt>) {
              ExecCrvModeStmt(design, state, node, procs[pid.Index()].locals, now, 0);
            } else if constexpr (std::is_same_v<T, ir::CovDbIrStmt>) {
              ExecCovDbStmt(design, state, node, procs[pid.Index()].locals, now, 0);
            }
          },
          cur_stmt->node);

      if (!st.has_value()) {
        mut_state_for_calls_ = nullptr;
        caller_locals_for_calls_ = nullptr;
        return st;
      }
      if (suspended) {
        break;
      }
    }

    if (procs[pid.Index()].frames.empty() && !procs[pid.Index()].finished) {
      const bool is_always_comb =
          pid.Index() < design.processes.size() &&
          design.processes[pid.Index()].kind == ir::SimProcessKind::kAlwaysComb;
      if (!is_always_comb) {
        procs[pid.Index()].finished = true;
        NotifyProcessFinished(pid);
      }
    }
    mut_state_for_calls_ = nullptr;
    caller_locals_for_calls_ = nullptr;
    current_local_metas_ = nullptr;
    return OkStatus();
  }

  void RecordAssertionEvent(AssertionEvent ev) {
    if (owner_kernel_ != nullptr && owner_kernel_->hook_ != nullptr) {
      owner_kernel_->hook_->OnAssertionEvent(ev);
    }
    assertion_events.push_back(std::move(ev));
  }

  void ExecSvaActionStmt(const ir::SimDesign& design, StateBuffer& state, const ir::IrStmt* stmt,
                         uint64_t now) {
    if (stmt == nullptr) {
      return;
    }
    const std::vector<Logic4> empty_locs;
    if (const auto* disp = std::get_if<ir::DisplayIrStmt>(&stmt->node); disp != nullptr) {
      stdout_buf += FormatDisplay(design, state, *disp, empty_locs, now);
      if (disp->kind == ir::DisplayKind::kFatal) {
        stop_requested = true;
      }
    } else if (const auto* blk = std::get_if<ir::BlockIrStmt>(&stmt->node); blk != nullptr) {
      for (const ir::IrStmtPtr& s : blk->stmts) {
        ExecSvaActionStmt(design, state, s.get(), now);
      }
    } else if (const auto* asgn = std::get_if<ir::AssignIrStmt>(&stmt->node); asgn != nullptr) {
      std::vector<Logic4> locs;
      const EvalVal rv = EvalExpr(design, state, *asgn->rhs, locs, now, 0, asgn->lhs.width);
      CommitBlockingLvalue(design, state, asgn->lhs, rv.logic, locs, now, ProcessId::Invalid());
    }
  }

  void EvaluatePendingSvaTicks(const ir::SimDesign& design, StateBuffer& state, uint64_t now) {
    if (pending_sva_ticks.empty()) {
      return;
    }
    std::vector<uint32_t> ticks = std::move(pending_sva_ticks);
    pending_sva_ticks.clear();
    const std::vector<Logic4> empty_locs;

    for (uint32_t aid : ticks) {
      if (aid >= design.assertions.size() || aid >= sva_monitors.size()) {
        continue;
      }
      const ir::SimConcurrentAssert& a = design.assertions[aid];
      SvaMonitorState& mon = sva_monitors[aid];
      ++mon.cycle;

      active_sva_history_ = &mon.history;
      const char* kstr = "assert";
      if (a.kind == ir::AssertKind::kAssume) {
        kstr = "assume";
      } else if (a.kind == ir::AssertKind::kCover) {
        kstr = "cover";
      }

      // Check `disable iff` using preponed sampled values (IEEE 1800 §16.12.1).
      bool disabled = false;
      if (a.disable_iff != nullptr) {
        const EvalVal dv = EvalExpr(design, preponed_state, *a.disable_iff, empty_locs, now, 0);
        disabled = dv.logic.IsTrue();
      }
      if (disabled) {
        if (!mon.attempts.empty()) {
          mon.attempts.clear();
          RecordAssertionEvent(AssertionEvent{
              .time = now,
              .cycle = mon.cycle,
              .label = a.label,
              .kind = kstr,
              .outcome = AssertionOutcome::kDisabled,
              .is_concurrent = true,
              .loc = a.loc,
              .message = "disabled via disable iff",
          });
        }
        mon.history.push_back(preponed_state);
        if (mon.history.size() > 64u) {
          mon.history.pop_front();
        }
        active_sva_history_ = nullptr;
        continue;
      }

      // Spawn a fresh attempt at this clock tick.
      SvaAttempt fresh;
      fresh.start_cycle = mon.cycle;
      fresh.start_time = now;
      if (a.implication == ir::SvaImplication::kNone) {
        if (!a.consequent.empty()) {
          fresh.ante_ever_matched = true;
          fresh.frontier.push_back(SvaNfaState{
              .in_consequent = true,
              .step_idx = 0,
              .wait_min = a.consequent[0].min_delay,
              .wait_max = a.consequent[0].max_delay,
          });
        }
      } else if (!a.antecedent.empty()) {
        fresh.frontier.push_back(SvaNfaState{
            .in_consequent = false,
            .step_idx = 0,
            .wait_min = a.antecedent[0].min_delay,
            .wait_max = a.antecedent[0].max_delay,
        });
      }
      if (!fresh.frontier.empty()) {
        mon.attempts.push_back(std::move(fresh));
      }

      // Advance every live attempt across this clock tick (NFA frontier expansion).
      std::vector<SvaAttempt> surviving;
      for (SvaAttempt& att : mon.attempts) {
        bool attempt_passed = false;
        std::vector<SvaNfaState> next_frontier;
        std::vector<SvaNfaState> work = std::move(att.frontier);

        for (size_t wi = 0; wi < work.size(); ++wi) {
          const SvaNfaState st = work[wi];
          const auto& seq = st.in_consequent ? a.consequent : a.antecedent;
          if (st.step_idx >= seq.size()) {
            continue;
          }

          // If this state can STILL wait to evaluate at a future cycle, preserve a decremented
          // copy.
          if (st.wait_max > 0u) {
            next_frontier.push_back(SvaNfaState{
                .in_consequent = st.in_consequent,
                .step_idx = st.step_idx,
                .wait_min = (st.wait_min > 0u) ? (st.wait_min - 1u) : 0u,
                .wait_max = st.wait_max - 1u,
            });
          }

          // If `wait_min == 0`, evaluate `seq[st.step_idx]` at this cycle!
          if (st.wait_min == 0u) {
            const EvalVal ev =
                EvalExpr(design, preponed_state, *seq[st.step_idx].expr, empty_locs, now, 0);
            if (ev.logic.IsTrue()) {
              const uint32_t next_idx = st.step_idx + 1u;
              if (next_idx < seq.size()) {
                const uint32_t dmin = seq[next_idx].min_delay;
                const uint32_t dmax = seq[next_idx].max_delay;
                if (dmin == 0u) {
                  // Zero-delay `##0` evaluates in the SAME cycle.
                  work.push_back(SvaNfaState{
                      .in_consequent = st.in_consequent,
                      .step_idx = next_idx,
                      .wait_min = 0,
                      .wait_max = 0,
                  });
                  if (dmax > 0u) {
                    next_frontier.push_back(SvaNfaState{
                        .in_consequent = st.in_consequent,
                        .step_idx = next_idx,
                        .wait_min = 0,
                        .wait_max = dmax - 1u,
                    });
                  }
                } else {
                  next_frontier.push_back(SvaNfaState{
                      .in_consequent = st.in_consequent,
                      .step_idx = next_idx,
                      .wait_min = dmin - 1u,
                      .wait_max = dmax - 1u,
                  });
                }
              } else if (!st.in_consequent) {
                // Antecedent matched! Transition into consequent (`|->` same cycle, `|=>` next).
                att.ante_ever_matched = true;
                if (a.consequent.empty()) {
                  attempt_passed = true;
                } else if (a.implication == ir::SvaImplication::kOverlap) {
                  work.push_back(SvaNfaState{
                      .in_consequent = true,
                      .step_idx = 0,
                      .wait_min = a.consequent[0].min_delay,
                      .wait_max = a.consequent[0].max_delay,
                  });
                } else {
                  next_frontier.push_back(SvaNfaState{
                      .in_consequent = true,
                      .step_idx = 0,
                      .wait_min = a.consequent[0].min_delay,
                      .wait_max = a.consequent[0].max_delay,
                  });
                }
              } else {
                // Consequent sequence completed!
                attempt_passed = true;
              }
            }
          }
        }

        if (attempt_passed) {
          if (a.kind == ir::AssertKind::kCover) {
            ++assertions_covered;
            RecordAssertionEvent(AssertionEvent{
                .time = now,
                .cycle = mon.cycle,
                .label = a.label,
                .kind = kstr,
                .outcome = AssertionOutcome::kCover,
                .is_concurrent = true,
                .loc = a.loc,
                .message = fmt::format("covered (started cycle {})", att.start_cycle),
            });
          } else {
            ++assertions_passed;
            RecordAssertionEvent(AssertionEvent{
                .time = now,
                .cycle = mon.cycle,
                .label = a.label,
                .kind = kstr,
                .outcome = AssertionOutcome::kPass,
                .is_concurrent = true,
                .loc = a.loc,
                .message = fmt::format("passed (started cycle {})", att.start_cycle),
            });
          }
          ExecSvaActionStmt(design, state, a.pass_stmt.get(), now);
        } else if (!next_frontier.empty()) {
          att.frontier = std::move(next_frontier);
          surviving.push_back(std::move(att));
        } else if (!att.ante_ever_matched && a.implication != ir::SvaImplication::kNone) {
          if (a.kind != ir::AssertKind::kCover) {
            ++assertions_vacuous;
            RecordAssertionEvent(AssertionEvent{
                .time = now,
                .cycle = mon.cycle,
                .label = a.label,
                .kind = kstr,
                .outcome = AssertionOutcome::kVacuous,
                .is_concurrent = true,
                .loc = a.loc,
                .message = "vacuous pass (antecedent false)",
            });
          }
        } else if (a.kind != ir::AssertKind::kCover) {
          ++assertions_failed;
          RecordAssertionEvent(AssertionEvent{
              .time = now,
              .cycle = mon.cycle,
              .label = a.label,
              .kind = kstr,
              .outcome = AssertionOutcome::kFail,
              .is_concurrent = true,
              .loc = a.loc,
              .message = fmt::format("assertion '{}' failed at t={} cycle={} (started cycle {})",
                                     a.label, now, mon.cycle, att.start_cycle),
          });
          ExecSvaActionStmt(design, state, a.fail_stmt.get(), now);
        }
      }
      mon.attempts = std::move(surviving);

      mon.history.push_back(preponed_state);
      if (mon.history.size() > 64u) {
        mon.history.pop_front();
      }
      active_sva_history_ = nullptr;
    }
  }

  void FinishTaskCallFrame(const ir::SimDesign& design, StateBuffer& state, ProcRuntime& pr,
                           uint64_t now, ProcessId pid) {
    ExecFrame tf = std::move(pr.frames.back());
    pr.frames.pop_back();
    const ir::SimSubprogram& sub = design.subprograms[tf.subprogram_id];
    std::vector<Logic4> callee_locals = std::move(pr.locals);
    pr.locals = std::move(tf.saved_locals);
    pr.current_this = tf.saved_this;
    current_this_ = tf.saved_this;
    if (tf.out_lvals != nullptr) {
      for (size_t i = 0; i < sub.args.size() && i < tf.out_lvals->size(); ++i) {
        const std::optional<ir::IrLvalue>& lv = (*tf.out_lvals)[i];
        if (sub.args[i].dir != ir::ArgDir::kInput && lv.has_value()) {
          CommitBlockingLvalue(design, state, *lv, callee_locals[sub.args[i].local_slot], pr.locals,
                               now, pid);
        }
      }
    }
  }
};

// =============================================================================
// 3. Kernel Public API & IEEE 1800-2023 §4.4 Event Loop
// =============================================================================

Kernel::Kernel(const ir::SimDesign& design, RunOptions options)
    : design_(design), options_(std::move(options)), impl_(std::make_unique<Impl>()) {
  impl_->owner_kernel_ = this;

  // 1. Populate `StateBuffer` with all signals & unpacked arrays, and pre-allocate HVL handles.
  impl_->string_signals.resize(design_.signals.size());
  for (const ir::SimSignal& s : design_.signals) {
    Logic4 init = s.init_val;
    if (s.hvl_kind == ir::HvlKind::kEvent) {
      init = Logic4::FromU64(64, impl_->hvl_heap.AllocEvent(), false);
    } else if (s.hvl_kind == ir::HvlKind::kQueue) {
      init = Logic4::FromU64(
          64, impl_->hvl_heap.AllocQueue(s.hvl_elem_width, s.hvl_elem_signed, s.hvl_elem_is_string),
          false);
    } else if (s.hvl_kind == ir::HvlKind::kDynArray) {
      init = Logic4::FromU64(
          64,
          impl_->hvl_heap.AllocDynArray(s.hvl_elem_width, s.hvl_elem_signed, s.hvl_elem_is_string),
          false);
    } else if (s.hvl_kind == ir::HvlKind::kAssocArray) {
      init = Logic4::FromU64(
          64,
          impl_->hvl_heap.AllocAssocArray(s.hvl_elem_width, s.hvl_elem_signed, s.hvl_key_is_string),
          false);
    }
    (void)state_.AddSignal(s.width, s.is_signed, s.four_state, init);
  }
  for (const ir::SimArray& a : design_.arrays) {
    (void)state_.AddArray(a.elem_width, a.total_elems, a.elem_signed, a.elem_four_state,
                          a.elem_init);
  }

  // 2. Initialize multi-driver net slots to AllZ.
  impl_->net_drivers.resize(design_.nets.size());
  for (size_t i = 0; i < design_.nets.size(); ++i) {
    const ir::SimNet& net = design_.nets[i];
    impl_->net_drivers[i].reserve(net.drivers.size());
    for (const ir::NetDriverSlot& ds : net.drivers) {
      impl_->net_drivers[i].push_back(Logic4::AllZ(ds.width, false));
    }
  }

  // 3. Build static fanout, concurrent SVA clock map, clocking skew tracking & partition plan.
  impl_->active_work_dir = options_.work_dir;
  for (const ir::SimClockingBlock& cb : design_.clockings) {
    if (cb.input_skew > 0) {
      impl_->track_clocking_history = true;
      break;
    }
    for (const auto& [sn, sk] : cb.input_skews) {
      (void)sn;
      if (sk > 0) {
        impl_->track_clocking_history = true;
        break;
      }
    }
  }
  impl_->static_fanout.resize(design_.signals.size());
  impl_->dynamic_waiters.resize(design_.signals.size());
  impl_->procs.resize(design_.processes.size());
  impl_->sva_monitors.resize(design_.assertions.size());
  impl_->sva_by_clock.resize(design_.signals.size());
  for (uint32_t i = 0; i < design_.assertions.size(); ++i) {
    const SignalId clk = design_.assertions[i].clock_sig;
    if (clk.IsValid() && clk.Index() < impl_->sva_by_clock.size()) {
      impl_->sva_by_clock[clk.Index()].push_back(i);
    }
  }

  const uint32_t parts = (options_.backend == BackendKind::kCpuParallel)
                             ? std::max<uint32_t>(1, options_.threads)
                             : 1u;
  impl_->plan = ir::BuildPartitionPlan(design_, parts);
  impl_->parallel_logs.resize(parts);

#ifdef SVL_HAS_TASKFLOW
  if (options_.backend == BackendKind::kCpuParallel && parts > 1u) {
    impl_->executor = std::make_unique<tf::Executor>(parts);
  }
#endif

  for (size_t i = 0; i < design_.processes.size(); ++i) {
    const ir::SimProcess& proc = design_.processes[i];
    Impl::ProcRuntime& pr = impl_->procs[i];
    for (const ir::LocalSlotMeta& lm : proc.locals) {
      pr.locals.push_back(lm.init_val);
    }

    if (proc.kind == ir::SimProcessKind::kContinuousAssign ||
        proc.kind == ir::SimProcessKind::kGatePrimitive ||
        proc.kind == ir::SimProcessKind::kAlwaysComb) {
      for (const ir::Sensitivity& s : proc.sensitivity) {
        impl_->static_fanout[s.signal.Index()].push_back(proc.id);
      }
      impl_->EnqueueActive(proc.id);
    } else if (proc.kind == ir::SimProcessKind::kInitial) {
      pr.frames.push_back(
          Impl::ExecFrame{.kind = Impl::ExecFrame::Kind::kStmt, .stmt = proc.body.get()});
      impl_->EnqueueActive(proc.id);
    } else if (proc.kind == ir::SimProcessKind::kAlways ||
               proc.kind == ir::SimProcessKind::kAlwaysFf ||
               proc.kind == ir::SimProcessKind::kAlwaysLatch) {
      pr.frames.push_back(
          Impl::ExecFrame{.kind = Impl::ExecFrame::Kind::kAlwaysLoop, .stmt = proc.body.get()});
      impl_->EnqueueActive(proc.id);
    }
  }
}

Kernel::~Kernel() = default;

Result<RunResult> Kernel::Run() {
  const auto wall_start = std::chrono::steady_clock::now();

  if (solver_ != nullptr) {
    for (const ir::ConstraintClassIR& cc : design_.constraint_classes) {
      SVL_RETURN_IF_ERROR(solver_->RegisterClass(cc));
    }
  }
  if (coverage_ != nullptr) {
    for (const ir::SimCovergroup& scg : design_.covergroups) {
      SVL_RETURN_IF_ERROR(coverage_->RegisterCovergroup(scg.spec));
    }
  }

  auto drain_lp_events = [&]() {
    if (lp_ == nullptr) {
      return;
    }
    auto pevs = lp_->DrainPendingEvents();
    for (auto& ev : pevs) {
      if (hook_ != nullptr) {
        hook_->OnPowerDomainEvent(ev);
      }
      impl_->power_events.push_back(std::move(ev));
    }
    auto psts = lp_->DrainPendingPstTransitions();
    for (auto& tr : psts) {
      if (hook_ != nullptr) {
        hook_->OnPstTransitionEvent(tr);
      }
      impl_->pst_transitions.push_back(std::move(tr));
    }
  };

  auto notify_lp_changes = [&](const std::vector<SignalId>& changed) {
    for (SignalId sig : changed) {
      if (!sig.IsValid() || sig.Index() >= design_.signals.size()) {
        continue;
      }
      const auto cur = state_.ReadEffective(sig);
      if (!cur.has_value()) {
        continue;
      }
      const Logic4 prev =
          (sig.Index() < impl_->lp_prev_state.size()) ? impl_->lp_prev_state[sig.Index()] : *cur;
      impl_->OnSignalChanged(sig, prev, *cur, ProcessId::Invalid());
    }
  };

  if (lp_ != nullptr) {
    impl_->lp_prev_state.clear();
    impl_->lp_prev_state.reserve(design_.signals.size());
    for (size_t i = 0; i < design_.signals.size(); ++i) {
      impl_->lp_prev_state.push_back(
          state_.ReadEffective(SignalId(static_cast<uint32_t>(i))).value_or(Logic4::AllX(1)));
    }
    SVL_RETURN_IF_ERROR(lp_->OnElaborate(design_, state_));
    drain_lp_events();
    for (size_t i = 0; i < design_.signals.size(); ++i) {
      const SignalId sid(static_cast<uint32_t>(i));
      if (const auto cur = state_.ReadEffective(sid); cur.has_value()) {
        if (!EvalCaseEq(impl_->lp_prev_state[i], *cur, false).IsTrue()) {
          const Logic4 prev = impl_->lp_prev_state[i];
          impl_->OnSignalChanged(sid, prev, *cur, ProcessId::Invalid());
        }
      }
    }
  }

  if (options_.vcd_path.has_value()) {
    SVL_RETURN_IF_ERROR(impl_->vcd.Open(*options_.vcd_path, design_));
    std::vector<Logic4> init_vals;
    init_vals.reserve(design_.signals.size());
    for (size_t i = 0; i < design_.signals.size(); ++i) {
      init_vals.push_back(
          state_.ReadEffective(SignalId(static_cast<uint32_t>(i))).value_or(Logic4::AllX(1)));
    }
    impl_->vcd.WriteInitial(0, init_vals);
  }

  bool hit_time_limit = false;
  impl_->RecordClockingHistory(0, state_);

  while (!impl_->stop_requested) {
    impl_->current_delta = 0;
    // IEEE 1800-2023 §4.4.2.1: capture Preponed-region state at entry of each time slot
    // so clocking-block `#1step` input reads see the exact pre-edge values!
    impl_->preponed_state = state_;

    // -------------------------------------------------------------------------
    // Delta-cycle convergence loop at current timestamp `now_`
    // -------------------------------------------------------------------------
    while (!impl_->stop_requested) {
      // 1. ACTIVE REGION
      if (!impl_->active_queue.empty()) {
        ++impl_->delta_count;
        ++impl_->current_delta;
        if (impl_->current_delta > options_.max_deltas_per_time) {
          return std::unexpected(Error::Make(
              ErrorCode::kRuntime,
              fmt::format("delta-cycle limit ({}) exceeded at time {} (combinational loop?)",
                          options_.max_deltas_per_time, now_)));
        }

        // Drain current Active wave.
        std::vector<ProcessId> parallel_wave;
        std::vector<ProcessId> serial_wave;
        while (!impl_->active_queue.empty()) {
          const ProcessId pid = impl_->active_queue.front();
          impl_->active_queue.pop_front();
          impl_->procs[pid.Index()].queued_active = false;
          const bool is_par = pid.Index() < impl_->plan.parallel_eligible.size() &&
                              impl_->plan.parallel_eligible[pid.Index()];
          if (is_par) {
            parallel_wave.push_back(pid);
          } else {
            serial_wave.push_back(pid);
          }
        }

        // Evaluate pure combinational continuous assigns & gates (parallel or scalar).
        if (!parallel_wave.empty()) {
#ifdef SVL_HAS_TASKFLOW
          if (options_.backend == BackendKind::kCpuParallel && impl_->executor != nullptr &&
              parallel_wave.size() >= 2u) {
            const uint32_t nparts = impl_->plan.num_partitions;
            std::vector<std::vector<ProcessId>> per_part(nparts);
            for (ProcessId pid : parallel_wave) {
              per_part[impl_->plan.process_partition[pid.Index()]].push_back(pid);
            }
            for (SimWriteLog& log : impl_->parallel_logs) {
              log.Clear();
            }

            tf::Taskflow flow;
            for (uint32_t p = 0; p < nparts; ++p) {
              if (per_part[p].empty()) {
                continue;
              }
              flow.emplace([this, p, &per_part]() {
#ifdef __APPLE__
                pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
#endif
                SimWriteLog& log = impl_->parallel_logs[p];
                for (ProcessId pid : per_part[p]) {
                  impl_->EvalCombinationalIntoLog(design_, state_, design_.processes[pid.Index()],
                                                  now_, log);
                }
              });
            }
            impl_->executor->run(flow).wait();

            // Deterministic merge in strict ascending ProcessId order!
            std::vector<SimWriteLog::DirectWrite> merged_direct;
            std::vector<SimWriteLog::NetDriverWrite> merged_net;
            for (SimWriteLog& log : impl_->parallel_logs) {
              for (auto& w : log.direct_writes)
                merged_direct.push_back(std::move(w));
              for (auto& w : log.net_writes)
                merged_net.push_back(std::move(w));
            }
            std::ranges::sort(merged_direct,
                              [](const auto& a, const auto& b) { return a.proc.raw < b.proc.raw; });
            std::ranges::sort(merged_net,
                              [](const auto& a, const auto& b) { return a.proc.raw < b.proc.raw; });
            for (const auto& w : merged_direct) {
              if (!w.slice_lsb.has_value()) {
                impl_->CommitSignalWrite(design_, state_, w.sig, w.value, w.proc);
              } else {
                const auto cur = state_.ReadDriven(w.sig);
                if (cur.has_value()) {
                  const Logic4 updated =
                      ApplySliceWrite(*cur, w.value, *w.slice_lsb, w.slice_width);
                  impl_->CommitSignalWrite(design_, state_, w.sig, updated, w.proc);
                }
              }
            }
            for (const auto& w : merged_net) {
              impl_->CommitNetDriverWrite(design_, state_, w.net, w.driver, w.value, w.proc);
            }
          } else
#endif
          {
            SimWriteLog& log = impl_->parallel_logs[0];
            log.Clear();
            for (ProcessId pid : parallel_wave) {
              const ir::SimProcess& proc = design_.processes[pid.Index()];
              impl_->EvalCombinationalIntoLog(design_, state_, proc, now_, log);
            }
            for (const auto& w : log.direct_writes) {
              if (!w.slice_lsb.has_value()) {
                impl_->CommitSignalWrite(design_, state_, w.sig, w.value, w.proc);
              } else {
                const auto cur = state_.ReadDriven(w.sig);
                if (cur.has_value()) {
                  const Logic4 updated =
                      ApplySliceWrite(*cur, w.value, *w.slice_lsb, w.slice_width);
                  impl_->CommitSignalWrite(design_, state_, w.sig, updated, w.proc);
                }
              }
            }
            for (const auto& w : log.net_writes) {
              impl_->CommitNetDriverWrite(design_, state_, w.net, w.driver, w.value, w.proc);
            }
          }
        }

        // Execute procedural processes in deterministic order.
        for (ProcessId pid : serial_wave) {
          if (pid.Index() < design_.processes.size()) {
            const ir::SimProcess& proc = design_.processes[pid.Index()];
            if (proc.kind == ir::SimProcessKind::kAlwaysComb) {
              Impl::ProcRuntime& pr = impl_->procs[pid.Index()];
              pr.frames.clear();
              pr.finished = false;
              pr.frames.push_back(
                  Impl::ExecFrame{.kind = Impl::ExecFrame::Kind::kStmt, .stmt = proc.body.get()});
            }
          }
          SVL_RETURN_IF_ERROR(
              impl_->RunProceduralProcess(design_, state_, pid, now_, options_.work_dir));
          if (impl_->stop_requested) {
            break;
          }
        }
        continue;
      }

      // 2. INACTIVE REGION (`#0` resumptions)
      if (!impl_->inactive_queue.empty()) {
        while (!impl_->inactive_queue.empty()) {
          impl_->EnqueueActive(impl_->inactive_queue.front());
          impl_->inactive_queue.pop_front();
        }
        continue;
      }

      // 3. NBA REGION (non-blocking `<=` updates & `->>` non-blocking event triggers)
      if (!impl_->nba_signal_queue.empty() || !impl_->nba_array_queue.empty() ||
          !impl_->nba_event_triggers.empty()) {
        std::vector<Impl::NbaSignalWrite> sig_writes = std::move(impl_->nba_signal_queue);
        std::vector<Impl::NbaArrayWrite> arr_writes = std::move(impl_->nba_array_queue);
        std::vector<uint32_t> ev_triggers = std::move(impl_->nba_event_triggers);
        impl_->nba_signal_queue.clear();
        impl_->nba_array_queue.clear();
        impl_->nba_event_triggers.clear();

        for (const auto& w : sig_writes) {
          if (!w.slice_lsb.has_value()) {
            impl_->CommitSignalWrite(design_, state_, w.sig, w.value, w.driver);
          } else {
            const auto cur = state_.ReadDriven(w.sig);
            if (cur.has_value()) {
              const Logic4 updated = ApplySliceWrite(*cur, w.value, *w.slice_lsb, w.slice_width);
              impl_->CommitSignalWrite(design_, state_, w.sig, updated, w.driver);
            }
          }
        }
        for (const auto& w : arr_writes) {
          if (!w.slice_lsb.has_value()) {
            const auto wr = state_.WriteArrayElem(w.arr, w.linear_idx, w.value);
            (void)wr;
          } else {
            const auto cur = state_.ReadArrayElem(w.arr, w.linear_idx);
            if (cur.has_value()) {
              const Logic4 updated = ApplySliceWrite(*cur, w.value, *w.slice_lsb, w.slice_width);
              const auto wr = state_.WriteArrayElem(w.arr, w.linear_idx, updated);
              (void)wr;
            }
          }
        }
        for (uint32_t eh : ev_triggers) {
          impl_->TriggerEventHandle(eh, now_);
        }
        continue;
      }

      // 3a. OBSERVED REGION (IEEE 1800-2023 §4.4.2.5 — Concurrent SVA & event covergroups)
      if (!impl_->pending_sva_ticks.empty()) {
        impl_->EvaluatePendingSvaTicks(design_, state_, now_);
        if (!impl_->active_queue.empty() || !impl_->inactive_queue.empty() ||
            !impl_->nba_signal_queue.empty()) {
          continue;
        }
      }
      if (!impl_->pending_cov_samples.empty()) {
        std::vector<uint32_t> cov_handles = std::move(impl_->pending_cov_samples);
        impl_->pending_cov_samples.clear();
        const std::vector<ir::IrExprPtr> empty_args;
        const std::vector<Logic4> empty_locals;
        for (uint32_t ch : cov_handles) {
          impl_->SampleCovergroupInstance(design_, state_, ch, empty_args, empty_locals, now_, 0);
          if (impl_->stop_requested) {
            break;
          }
        }
      }

      // 3b. READ-WRITE SYNCH REGION (IEEE 1800 §38.4.2 / VPI `cbReadWriteSynch`)
      if (!impl_->rw_synch_callbacks.empty()) {
        std::vector<ExternalCallback> cbs = std::move(impl_->rw_synch_callbacks);
        impl_->rw_synch_callbacks.clear();
        for (auto& cb : cbs) {
          if (cb) {
            cb();
          }
          if (impl_->stop_requested) {
            break;
          }
        }
        if (!impl_->active_queue.empty() || !impl_->inactive_queue.empty() ||
            !impl_->nba_signal_queue.empty() || !impl_->nba_array_queue.empty() ||
            !impl_->nba_event_triggers.empty() || !impl_->rw_synch_callbacks.empty()) {
          continue;
        }
      }

      // 3c. IEEE 1801 UPF POWER NETWORK EVALUATION (post-delta convergence)
      if (lp_ != nullptr) {
        std::vector<SignalId> lp_changed;
        SVL_RETURN_IF_ERROR(lp_->OnPostDelta(now_, impl_->current_delta, state_, lp_changed));
        drain_lp_events();
        if (!lp_changed.empty()) {
          notify_lp_changes(lp_changed);
          if (!impl_->active_queue.empty() || !impl_->inactive_queue.empty() ||
              !impl_->nba_signal_queue.empty() || !impl_->nba_array_queue.empty() ||
              !impl_->nba_event_triggers.empty()) {
            continue;
          }
        }
      }

      // All Active, Inactive, NBA, and ReadWriteSynch regions empty -> converge to Postponed!
      break;
    }

    if (impl_->runtime_error.has_value()) {
      return std::unexpected(*impl_->runtime_error);
    }

    if (lp_ != nullptr && !impl_->stop_requested) {
      std::vector<SignalId> lp_changed;
      SVL_RETURN_IF_ERROR(lp_->OnPreTimestep(now_, state_, lp_changed));
      drain_lp_events();
      if (!lp_changed.empty()) {
        notify_lp_changes(lp_changed);
      }
    }

    // 4. POSTPONED / READ-ONLY SYNCH REGION (`$strobe` + VPI `cbReadOnlySynch` + PhaseHook)
    if (!impl_->strobe_queue.empty()) {
      std::vector<Impl::StrobeEntry> strobes = std::move(impl_->strobe_queue);
      impl_->strobe_queue.clear();
      for (const auto& entry : strobes) {
        impl_->stdout_buf +=
            impl_->FormatDisplay(design_, state_, *entry.stmt, entry.locals_snapshot, now_);
      }
    }
    while (!impl_->ro_synch_callbacks.empty() && !impl_->stop_requested) {
      std::vector<ExternalCallback> cbs = std::move(impl_->ro_synch_callbacks);
      impl_->ro_synch_callbacks.clear();
      for (auto& cb : cbs) {
        if (cb) {
          cb();
        }
        if (impl_->stop_requested) {
          break;
        }
      }
    }
    impl_->RecordClockingHistory(now_, state_);
    if (!impl_->stop_requested && hook_ != nullptr) {
      hook_->OnPostponed(now_, state_);
    }

    if (impl_->stop_requested) {
      break;
    }

    // 5. ADVANCE TIME WHEEL
    if (impl_->time_wheel.empty()) {
      break;
    }
    const uint64_t next_time = impl_->time_wheel.begin()->first;
    if (options_.max_time.has_value() && next_time > *options_.max_time) {
      hit_time_limit = true;
      now_ = *options_.max_time;
      break;
    }
    now_ = next_time;
    Impl::TimeSlot slot = std::move(impl_->time_wheel.begin()->second);
    impl_->time_wheel.erase(impl_->time_wheel.begin());
    for (ProcessId pid : slot.wake_procs) {
      impl_->procs[pid.Index()].waiting_delay = false;
      impl_->EnqueueActive(pid);
    }
    if (!impl_->next_sim_time_callbacks.empty()) {
      std::vector<ExternalCallback> cbs = std::move(impl_->next_sim_time_callbacks);
      impl_->next_sim_time_callbacks.clear();
      for (auto& cb : cbs) {
        if (cb) {
          cb();
        }
        if (impl_->stop_requested) {
          break;
        }
      }
    }
    for (auto& cb : slot.ext_callbacks) {
      if (cb) {
        cb();
      }
      if (impl_->stop_requested) {
        break;
      }
    }
  }

  // Execute `final` blocks before returning.
  for (const ir::SimProcess& proc : design_.processes) {
    if (proc.kind == ir::SimProcessKind::kFinal && proc.body != nullptr) {
      impl_->stop_requested = false;
      Impl::ProcRuntime& pr = impl_->procs[proc.id.Index()];
      pr.finished = false;
      pr.frames.push_back(
          Impl::ExecFrame{.kind = Impl::ExecFrame::Kind::kStmt, .stmt = proc.body.get()});
      SVL_RETURN_IF_ERROR(
          impl_->RunProceduralProcess(design_, state_, proc.id, now_, options_.work_dir));
    }
  }

  impl_->vcd.Flush();

  if (lp_ != nullptr) {
    SVL_RETURN_IF_ERROR(lp_->OnPostStop(state_));
    drain_lp_events();
  }

  if (hit_time_limit && options_.strict_time_limit) {
    return std::unexpected(
        Error::Make(ErrorCode::kTimeLimit,
                    fmt::format("simulation reached --max-time {}", *options_.max_time)));
  }

  const auto wall_end = std::chrono::steady_clock::now();
  const auto wall_us = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(wall_end - wall_start).count());

  return RunResult{
      .end_time = now_,
      .delta_count = impl_->delta_count,
      .wall_us = wall_us,
      .finished_by_system_task = impl_->stop_requested,
      .hit_time_limit = hit_time_limit,
      .stdout_text = std::move(impl_->stdout_buf),
      .assertions_passed = impl_->assertions_passed,
      .assertions_failed = impl_->assertions_failed,
      .assertions_vacuous = impl_->assertions_vacuous,
      .assertions_covered = impl_->assertions_covered,
      .assertion_events = std::move(impl_->assertion_events),
      .illegal_bin_hits = std::move(impl_->illegal_bin_hits),
      .power_events = std::move(impl_->power_events),
      .pst_transitions = std::move(impl_->pst_transitions),
  };
}

const HvlHeap& Kernel::Heap() const noexcept {
  return impl_->hvl_heap;
}

KernelSnapshot Kernel::CaptureSnapshot() const {
  return KernelSnapshot{
      .time = now_,
      .state = state_,
      .hvl_heap = impl_->hvl_heap,
      .string_signals = impl_->string_signals,
      .net_drivers = impl_->net_drivers,
      .solver_snapshot = solver_ != nullptr ? solver_->CaptureSnapshot() : nullptr,
      .coverage_snapshot = coverage_ != nullptr ? coverage_->CaptureSnapshot() : nullptr,
  };
}

void Kernel::RestoreSnapshot(const KernelSnapshot& snap) {
  now_ = snap.time;
  state_ = snap.state;
  impl_->hvl_heap = snap.hvl_heap;
  impl_->string_signals = snap.string_signals;
  impl_->net_drivers = snap.net_drivers;
  impl_->preponed_state = snap.state;
  if (solver_ != nullptr && snap.solver_snapshot != nullptr) {
    solver_->RestoreSnapshot(snap.solver_snapshot);
  }
  if (coverage_ != nullptr && snap.coverage_snapshot != nullptr) {
    coverage_->RestoreSnapshot(snap.coverage_snapshot);
  }
}

Result<Logic4> Kernel::InvokeSubprogram(uint32_t subprogram_id, std::vector<Logic4> args) {
  if (subprogram_id >= design_.subprograms.size()) {
    return std::unexpected(
        Error::Make(ErrorCode::kRuntime,
                    fmt::format("invalid subprogram ID {} in InvokeSubprogram", subprogram_id)));
  }
  ir::FuncCallIrExpr call;
  call.subprogram_id = subprogram_id;
  for (Logic4& v : args) {
    call.args.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::ConstExpr{.value = std::move(v)},
        .loc = SourceLoc::Unknown(),
    }));
  }
  StateBuffer* prev_mut = impl_->mut_state_for_calls_;
  impl_->mut_state_for_calls_ = &state_;
  const std::vector<Logic4> empty_locals;
  const Impl::EvalVal res =
      impl_->EvalPureOrMutatingFunc(design_, state_, call, empty_locals, now_, 0);
  impl_->mut_state_for_calls_ = prev_mut;
  if (impl_->runtime_error.has_value()) {
    Error err = std::move(*impl_->runtime_error);
    impl_->runtime_error.reset();
    return std::unexpected(std::move(err));
  }
  return res.logic;
}

void Kernel::ScheduleAfterDelay(uint64_t delay, ExternalCallback cb) {
  if (!cb) {
    return;
  }
  if (delay == 0u) {
    impl_->rw_synch_callbacks.push_back(std::move(cb));
  } else {
    impl_->time_wheel[now_ + delay].ext_callbacks.push_back(std::move(cb));
  }
}

void Kernel::ScheduleReadWriteSynch(ExternalCallback cb) {
  if (cb) {
    impl_->rw_synch_callbacks.push_back(std::move(cb));
  }
}

void Kernel::ScheduleReadOnlySynch(ExternalCallback cb) {
  if (cb) {
    impl_->ro_synch_callbacks.push_back(std::move(cb));
  }
}

void Kernel::ScheduleNextSimTime(ExternalCallback cb) {
  if (cb) {
    impl_->next_sim_time_callbacks.push_back(std::move(cb));
  }
}

void Kernel::RequestFinish() {
  impl_->stop_requested = true;
}

Status Kernel::ExternalDeposit(SignalId sig, const Logic4& val) {
  if (!sig.IsValid() || sig.Index() >= design_.signals.size()) {
    return std::unexpected(Error::Make(ErrorCode::kSignalNotFound, "invalid SignalId"));
  }
  impl_->CommitSignalWrite(design_, state_, sig, val, ProcessId::Invalid());
  return OkStatus();
}

Status Kernel::ExternalForce(SignalId sig, const Logic4& val) {
  if (!sig.IsValid() || sig.Index() >= design_.signals.size()) {
    return std::unexpected(Error::Make(ErrorCode::kSignalNotFound, "invalid SignalId"));
  }
  const auto prev = state_.ReadEffective(sig);
  const ir::SimSignal& meta = design_.signals[sig.Index()];
  Logic4 sized = val.Resize(meta.width, meta.is_signed);
  if (!meta.four_state) {
    sized = sized.ToTwoState();
  }
  SVL_ASSIGN_OR_RETURN(const bool changed, state_.Force(sig, sized));
  if (changed && prev.has_value()) {
    if (const auto cur = state_.ReadEffective(sig); cur.has_value()) {
      impl_->OnSignalChanged(sig, *prev, *cur, ProcessId::Invalid());
    }
  }
  return OkStatus();
}

Status Kernel::ExternalRelease(SignalId sig) {
  if (!sig.IsValid() || sig.Index() >= design_.signals.size()) {
    return std::unexpected(Error::Make(ErrorCode::kSignalNotFound, "invalid SignalId"));
  }
  const auto prev = state_.ReadEffective(sig);
  SVL_ASSIGN_OR_RETURN(const bool changed, state_.Release(sig));
  if (changed && prev.has_value()) {
    if (const auto cur = state_.ReadEffective(sig); cur.has_value()) {
      impl_->OnSignalChanged(sig, *prev, *cur, ProcessId::Invalid());
    }
  }
  return OkStatus();
}

}  // namespace svl::sim
