// =============================================================================
// svpp_sim/src/ir_native_codegen_internal.hpp — Internal Shared-Template
// Native C++20 Codegen Types, Runtime Extensions & Declarations
// =============================================================================

/// @file ir_native_codegen_internal.hpp
/// @brief Internal declarations shared between `ir_native_codegen.cpp` and
///        `ir_native_codegen_template.cpp`.

#pragma once

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "svpp/base/logic4.hpp"
#include "svpp/ir/design.hpp"

namespace svpp::sim::native_detail {

[[nodiscard]] inline uint64_t Mask64(uint32_t w) noexcept {
  return (w >= 64u) ? ~uint64_t{0} : ((w == 0u) ? 0ULL : ((uint64_t{1} << w) - 1ULL));
}

// Converts svpp Logic4 internal (val, xz) to IEEE 1800 (aval, bval) where:
//   0 -> (0,0), 1 -> (1,0), Z -> (0,1), X -> (1,1).
// svpp Logic4 stores (val=0,xz=0)->0, (val=1,xz=0)->1, (val=0,xz=1)->X, (val=1,xz=1)->Z.
// Hence aval = val ^ xz, bval = xz.
[[nodiscard]] inline std::pair<uint64_t, uint64_t> Logic4ToAvalBval(const Logic4& v) noexcept {
  uint64_t val = 0;
  uint64_t xz = 0;
  const auto vw = v.ValWords();
  const auto xw = v.XzWords();
  if (!vw.empty()) {
    val |= static_cast<uint64_t>(vw[0]);
    xz |= static_cast<uint64_t>(xw[0]);
  }
  if (vw.size() > 1u) {
    val |= static_cast<uint64_t>(vw[1]) << 32u;
    xz |= static_cast<uint64_t>(xw[1]) << 32u;
  }
  const uint64_t m = Mask64(v.Width());
  return {(val ^ xz) & m, xz & m};
}

// Common StateView and integer helpers appended to emitted standalone C++20 models.
inline constexpr std::string_view kNativeRuntimeStateView = R"cpp(
  namespace {
  struct StateView {
    uint64_t* a;
    uint64_t* b;
    uint64_t* nba_a;
    uint64_t* nba_b;
    uint8_t* nba_dirty;
    const uint8_t* sig_width;
    const uint8_t* sig_flags;
  };
  inline int64_t v_sat_add_i64(int64_t x, int64_t y) noexcept {
    constexpr int64_t kMaxI64 = 9223372036854775807LL;
    constexpr int64_t kMinI64 = -9223372036854775807LL - 1LL;
    if (y > 0 && x > kMaxI64 - y)
      return kMaxI64;
    if (y < 0 && x < kMinI64 - y)
      return kMinI64;
    return x + y;
  }
  }  // namespace
)cpp";

// Extended 4-state standalone helpers (slice write, concat extract, replicate, casez/casex,
// div/mod, implies/iff, 2-state cast).
inline constexpr std::string_view kNativeRuntimeExt4State = R"cpp(
  namespace {
  inline V4 v_to_2s(V4 v) noexcept {
    return v_mk(v.a & ~v.b, 0ULL, v.w, v.sg);
  }
  inline V4 v_cast_ex(V4 v, uint32_t tw, int tsg, bool to_2s) noexcept {
    V4 r = v_cast(v, tw, tsg);
    return to_2s ? v_to_2s(r) : r;
  }
  inline V4 v_replicate(V4 v, uint32_t count) noexcept {
    if (count == 0u || v.w == 0u)
      return V4{0ULL, 0ULL, 0u, false};
    if (v.w >= 64u)
      return v_mk(v.a, v.b, 64u, false);
    V4 acc{0ULL, 0ULL, 0u, false};
    for (uint32_t i = 0u; i < count && acc.w < 64u; ++i) {
      acc = v_concat(acc, v);
    }
    return acc;
  }
  inline V4 v_casez_eq(V4 l, V4 r, uint32_t) noexcept {
    align_pair(l, r, 0u);
    const uint64_t m = mask64(l.w);
    const uint64_t zmask = ((~l.a & l.b) | (~r.a & r.b)) & m;
    const uint64_t care = (~zmask) & m;
    const bool eq = (((l.a ^ r.a) & care) == 0ULL) && (((l.b ^ r.b) & care) == 0ULL);
    return V4{eq ? 1ULL : 0ULL, 0ULL, 1u, false};
  }
  inline V4 v_casex_eq(V4 l, V4 r, uint32_t) noexcept {
    align_pair(l, r, 0u);
    const uint64_t m = mask64(l.w);
    const uint64_t care = (~(l.b | r.b)) & m;
    const bool eq = (((l.a ^ r.a) & care) == 0ULL);
    return V4{eq ? 1ULL : 0ULL, 0ULL, 1u, false};
  }
  inline V4 v_div(V4 l, V4 r, uint32_t cw) noexcept {
    align_pair(l, r, cw);
    if ((l.b | r.b) != 0ULL || (r.a & mask64(l.w)) == 0ULL)
      return v_allx(l.w, l.sg);
    if (l.sg) {
      const int64_t a = sext64(l.a, l.w);
      const int64_t b = sext64(r.a, l.w);
      if (a == (-9223372036854775807LL - 1LL) && b == -1LL)
        return v_mk(static_cast<uint64_t>(a), 0ULL, l.w, true);
      return v_mk(static_cast<uint64_t>(a / b), 0ULL, l.w, true);
    }
    return v_mk(l.a / r.a, 0ULL, l.w, false);
  }
  inline V4 v_mod(V4 l, V4 r, uint32_t cw) noexcept {
    align_pair(l, r, cw);
    if ((l.b | r.b) != 0ULL || (r.a & mask64(l.w)) == 0ULL)
      return v_allx(l.w, l.sg);
    if (l.sg) {
      const int64_t a = sext64(l.a, l.w);
      const int64_t b = sext64(r.a, l.w);
      if (a == (-9223372036854775807LL - 1LL) && b == -1LL)
        return v_mk(0ULL, 0ULL, l.w, true);
      return v_mk(static_cast<uint64_t>(a % b), 0ULL, l.w, true);
    }
    return v_mk(l.a % r.a, 0ULL, l.w, false);
  }
  inline V4 v_implies(V4 l, V4 r, uint32_t) noexcept {
    return v_lor(v_lnot(l), r, 0u);
  }
  inline V4 v_iff(V4 l, V4 r, uint32_t) noexcept {
    return v_land(v_implies(l, r, 0u), v_implies(r, l, 0u), 0u);
  }
  inline V4 v_extract_concat(V4 v, uint32_t lsb, uint32_t w, bool sg) noexcept {
    const uint64_t a = (lsb < 64u) ? (v.a >> lsb) : 0ULL;
    const uint64_t b = (lsb < 64u) ? (v.b >> lsb) : 0ULL;
    return v_mk(a, b, w, sg);
  }
  inline int64_t v_to_i64(V4 v, bool& ok) noexcept {
    const uint64_t m = mask64(v.w);
    if ((v.b & m) != 0ULL) {
      ok = false;
      return 0;
    }
    ok = true;
    return v.sg ? sext64(v.a, v.w) : static_cast<int64_t>(v.a & m);
  }
  inline V4 v_slice_write(V4 cur, V4 rhs, int64_t lsb, uint32_t sw, int64_t clip_lo,
                          int64_t clip_hi, bool four_state) noexcept {
    const int64_t cw_max = static_cast<int64_t>(cur.w);
    const int64_t eff_lo = clip_lo > 0 ? clip_lo : 0;
    const int64_t eff_hi = (clip_hi < 0 || clip_hi > cw_max) ? cw_max : clip_hi;
    const int64_t hi_end = v_sat_add_i64(lsb, static_cast<int64_t>(sw));
    const int64_t lo = lsb > eff_lo ? lsb : eff_lo;
    const int64_t hi = hi_end < eff_hi ? hi_end : eff_hi;
    if (lo < hi) {
      const uint32_t w = static_cast<uint32_t>(hi - lo);
      const uint32_t src_off = static_cast<uint32_t>(lo - lsb);
      const uint32_t dst_off = static_cast<uint32_t>(lo);
      const uint64_t rm = mask64(rhs.w);
      const uint64_t ra = rhs.a & rm;
      const uint64_t rb = rhs.b & rm;
      const uint64_t wm = mask64(w);
      if (dst_off < 64u) {
        const uint64_t dm = wm << dst_off;
        const uint64_t sa = (src_off < 64u) ? ((ra >> src_off) & wm) : 0ULL;
        const uint64_t sb = (src_off < 64u) ? ((rb >> src_off) & wm) : 0ULL;
        cur.a = (cur.a & ~dm) | (sa << dst_off);
        cur.b = (cur.b & ~dm) | (sb << dst_off);
      }
    }
    if (!four_state) {
      cur.a &= ~cur.b;
      cur.b = 0ULL;
    }
    return v_mk(cur.a, cur.b, cur.w, cur.sg);
  }
  inline V4 v_resolve_tri0(V4 v) noexcept {
    const uint64_t m = mask64(v.w);
    const uint64_t z = (~v.a & v.b) & m;
    return v_mk(v.a, v.b & ~z, v.w, v.sg);
  }
  inline V4 v_resolve_tri1(V4 v) noexcept {
    const uint64_t m = mask64(v.w);
    const uint64_t z = (~v.a & v.b) & m;
    return v_mk(v.a | z, v.b & ~z, v.w, v.sg);
  }
  }  // namespace
)cpp";

// Extended 2-state standalone helpers mirroring kNativeRuntimeExt4State.
inline constexpr std::string_view kNativeRuntimeExt2State = R"cpp(
  namespace {
  inline V2 v_cast_ex(V2 v, uint32_t tw, int tsg, bool) noexcept {
    return v_cast(v, tw, tsg);
  }
  inline V2 v_replicate(V2 v, uint32_t count) noexcept {
    if (count == 0u || v.w == 0u)
      return V2{0ULL, 0u, false};
    if (v.w >= 64u)
      return v_mk(v.a, 64u, false);
    V2 acc{0ULL, 0u, false};
    for (uint32_t i = 0u; i < count && acc.w < 64u; ++i) {
      acc = v_concat(acc, v);
    }
    return acc;
  }
  inline V2 v_casez_eq(V2 l, V2 r, uint32_t) noexcept {
    return v_eq(l, r, 0u);
  }
  inline V2 v_casex_eq(V2 l, V2 r, uint32_t) noexcept {
    return v_eq(l, r, 0u);
  }
  inline V2 v_casez_c(V2 l, uint64_t ra, uint64_t rb, uint32_t rw, bool rsg, bool rfill) noexcept {
    const uint32_t w = (l.w > rw) ? l.w : rw;
    const bool sg = l.sg && rsg && !rfill;
    const uint64_t m = mask64(w);
    const uint64_t la = resize_bits(l.a, l.w, w, l.sg && sg);
    const uint64_t a2 = rfill ? ((ra & 1ULL) ? m : 0ULL) : resize_bits(ra, rw, w, rsg && sg);
    const uint64_t b2 = rfill ? ((rb & 1ULL) ? m : 0ULL) : resize_bits(rb, rw, w, rsg && sg);
    const uint64_t care = (~((~a2) & b2)) & m;
    const bool eq = (((la ^ a2) & care) == 0ULL) && ((b2 & care) == 0ULL);
    return V2{eq ? 1ULL : 0ULL, 1u, false};
  }
  inline V2 v_casex_c(V2 l, uint64_t ra, uint64_t rb, uint32_t rw, bool rsg, bool rfill) noexcept {
    const uint32_t w = (l.w > rw) ? l.w : rw;
    const bool sg = l.sg && rsg && !rfill;
    const uint64_t m = mask64(w);
    const uint64_t la = resize_bits(l.a, l.w, w, l.sg && sg);
    const uint64_t a2 = rfill ? ((ra & 1ULL) ? m : 0ULL) : resize_bits(ra, rw, w, rsg && sg);
    const uint64_t b2 = rfill ? ((rb & 1ULL) ? m : 0ULL) : resize_bits(rb, rw, w, rsg && sg);
    const uint64_t care = (~b2) & m;
    const bool eq = (((la ^ a2) & care) == 0ULL);
    return V2{eq ? 1ULL : 0ULL, 1u, false};
  }
  inline V2 v_ceq_c(V2 l, uint64_t ra, uint64_t rb, uint32_t rw, bool rsg, bool rfill) noexcept {
    const uint32_t w = (l.w > rw) ? l.w : rw;
    const bool sg = l.sg && rsg && !rfill;
    const uint64_t m = mask64(w);
    const uint64_t la = resize_bits(l.a, l.w, w, l.sg && sg);
    const uint64_t a2 = rfill ? ((ra & 1ULL) ? m : 0ULL) : resize_bits(ra, rw, w, rsg && sg);
    const uint64_t b2 = rfill ? ((rb & 1ULL) ? m : 0ULL) : resize_bits(rb, rw, w, rsg && sg);
    return V2{(((b2 & m) == 0ULL) && (((la ^ a2) & m) == 0ULL)) ? 1ULL : 0ULL, 1u, false};
  }
  inline V2 v_div(V2 l, V2 r, uint32_t cw) noexcept {
    align_pair(l, r, cw);
    if ((r.a & mask64(l.w)) == 0ULL)
      return v_mk(0ULL, l.w, l.sg);
    if (l.sg) {
      const int64_t a = sext64(l.a, l.w);
      const int64_t b = sext64(r.a, l.w);
      if (a == (-9223372036854775807LL - 1LL) && b == -1LL)
        return v_mk(static_cast<uint64_t>(a), l.w, true);
      return v_mk(static_cast<uint64_t>(a / b), l.w, true);
    }
    return v_mk(l.a / r.a, l.w, false);
  }
  inline V2 v_mod(V2 l, V2 r, uint32_t cw) noexcept {
    align_pair(l, r, cw);
    if ((r.a & mask64(l.w)) == 0ULL)
      return v_mk(0ULL, l.w, l.sg);
    if (l.sg) {
      const int64_t a = sext64(l.a, l.w);
      const int64_t b = sext64(r.a, l.w);
      if (a == (-9223372036854775807LL - 1LL) && b == -1LL)
        return v_mk(0ULL, l.w, true);
      return v_mk(static_cast<uint64_t>(a % b), l.w, true);
    }
    return v_mk(l.a % r.a, l.w, false);
  }
  inline V2 v_implies(V2 l, V2 r, uint32_t) noexcept {
    return v_lor(v_lnot(l), r, 0u);
  }
  inline V2 v_iff(V2 l, V2 r, uint32_t) noexcept {
    return v_land(v_implies(l, r, 0u), v_implies(r, l, 0u), 0u);
  }
  inline V2 v_extract_concat(V2 v, uint32_t lsb, uint32_t w, bool sg) noexcept {
    const uint64_t a = (lsb < 64u) ? (v.a >> lsb) : 0ULL;
    return v_mk(a, w, sg);
  }
  inline int64_t v_to_i64(V2 v, bool& ok) noexcept {
    ok = true;
    const uint64_t m = mask64(v.w);
    return v.sg ? sext64(v.a, v.w) : static_cast<int64_t>(v.a & m);
  }
  inline V2 v_slice_write(V2 cur, V2 rhs, int64_t lsb, uint32_t sw, int64_t clip_lo,
                          int64_t clip_hi, bool) noexcept {
    const int64_t cw_max = static_cast<int64_t>(cur.w);
    const int64_t eff_lo = clip_lo > 0 ? clip_lo : 0;
    const int64_t eff_hi = (clip_hi < 0 || clip_hi > cw_max) ? cw_max : clip_hi;
    const int64_t hi_end = v_sat_add_i64(lsb, static_cast<int64_t>(sw));
    const int64_t lo = lsb > eff_lo ? lsb : eff_lo;
    const int64_t hi = hi_end < eff_hi ? hi_end : eff_hi;
    if (lo < hi) {
      const uint32_t w = static_cast<uint32_t>(hi - lo);
      const uint32_t src_off = static_cast<uint32_t>(lo - lsb);
      const uint32_t dst_off = static_cast<uint32_t>(lo);
      const uint64_t ra = rhs.a & mask64(rhs.w);
      const uint64_t wm = mask64(w);
      if (dst_off < 64u) {
        const uint64_t dm = wm << dst_off;
        const uint64_t sa = (src_off < 64u) ? ((ra >> src_off) & wm) : 0ULL;
        cur.a = (cur.a & ~dm) | (sa << dst_off);
      }
    }
    return v_mk(cur.a, cur.w, cur.sg);
  }
  }  // namespace
)cpp";

struct Const4Val {
  uint64_t a = 0u;
  uint64_t b = 0u;
  uint32_t w = 1u;
  bool sg = false;
  bool is_unsized_fill = false;
};

[[nodiscard]] inline std::optional<Const4Val> TryEvalConst4State(const ir::IrExpr& expr,
                                                                 uint32_t ctx_w = 0u) noexcept {
  if (const auto* ce = std::get_if<ir::ConstExpr>(&expr.node); ce != nullptr) {
    if (ce->is_real) {
      return std::nullopt;
    }
    const uint32_t w = ce->is_unsized_fill ? std::max<uint32_t>(1u, ctx_w) : ce->value.Width();
    if (w > 64u) {
      return std::nullopt;
    }
    const uint64_t m = Mask64(w);
    if (ce->is_unsized_fill) {
      uint64_t av = 0u;
      uint64_t bv = 0u;
      if (ce->fill_bit == Bit4::kOne) {
        av = m;
      } else if (ce->fill_bit == Bit4::kZ) {
        bv = m;
      } else if (ce->fill_bit == Bit4::kX) {
        av = m;
        bv = m;
      }
      return Const4Val{av, bv, w, false, true};
    }
    const auto [av, bv] = Logic4ToAvalBval(ce->value);
    return Const4Val{av, bv, w, ce->value.IsSigned(), false};
  }
  if (const auto* cat = std::get_if<ir::ConcatIrExpr>(&expr.node); cat != nullptr) {
    uint64_t a = 0u;
    uint64_t b = 0u;
    uint32_t w = 0u;
    for (const auto& p : cat->parts) {
      if (p == nullptr) {
        return std::nullopt;
      }
      const auto pv = TryEvalConst4State(*p, 0u);
      if (!pv.has_value() || pv->is_unsized_fill || w + pv->w > 64u) {
        return std::nullopt;
      }
      a = (pv->w < 64u ? (a << pv->w) : 0ULL) | (pv->a & Mask64(pv->w));
      b = (pv->w < 64u ? (b << pv->w) : 0ULL) | (pv->b & Mask64(pv->w));
      w += pv->w;
    }
    return Const4Val{a & Mask64(w), b & Mask64(w), w, false, false};
  }
  if (const auto* rep = std::get_if<ir::ReplicateIrExpr>(&expr.node);
      rep != nullptr && rep->dyn_count == nullptr) {
    uint64_t a = 0u;
    uint64_t b = 0u;
    uint32_t w = 0u;
    for (const auto& p : rep->parts) {
      if (p == nullptr) {
        return std::nullopt;
      }
      const auto pv = TryEvalConst4State(*p, 0u);
      if (!pv.has_value() || pv->is_unsized_fill || w + pv->w > 64u) {
        return std::nullopt;
      }
      a = (pv->w < 64u ? (a << pv->w) : 0ULL) | (pv->a & Mask64(pv->w));
      b = (pv->w < 64u ? (b << pv->w) : 0ULL) | (pv->b & Mask64(pv->w));
      w += pv->w;
    }
    if (rep->count == 0u || w == 0u) {
      return Const4Val{0u, 0u, 0u, false, false};
    }
    if (static_cast<uint64_t>(w) * rep->count > 64u) {
      return std::nullopt;
    }
    uint64_t ra = 0u;
    uint64_t rb = 0u;
    for (uint32_t i = 0u; i < rep->count; ++i) {
      ra = (w < 64u ? (ra << w) : 0ULL) | a;
      rb = (w < 64u ? (rb << w) : 0ULL) | b;
    }
    const uint32_t rw = w * rep->count;
    return Const4Val{ra & Mask64(rw), rb & Mask64(rw), rw, false, false};
  }
  return std::nullopt;
}

[[nodiscard]] inline bool IsNativeSignalSupported(const ir::SimDesign& design,
                                                  SignalId sid) noexcept {
  if (!sid.IsValid() || sid.Index() >= design.signals.size()) {
    return false;
  }
  const ir::SimSignal& s = design.signals[sid.Index()];
  return s.hvl_kind == ir::HvlKind::kNone && !s.is_real && !s.is_user_nettype && s.width > 0u &&
         s.width <= 64u;
}

[[nodiscard]] inline bool IsSupportedUnaryOp(ir::IrUnaryOp op) noexcept {
  return op != ir::IrUnaryOp::kPostInc && op != ir::IrUnaryOp::kPreInc &&
         op != ir::IrUnaryOp::kPostDec && op != ir::IrUnaryOp::kPreDec;
}

inline void EmitLocalsInit(const std::vector<ir::LocalSlotMeta>& locals, bool two_state,
                           const char* pad, std::ostringstream& os) {
  for (size_t li = 0u; li < locals.size(); ++li) {
    const ir::LocalSlotMeta& lm = locals[li];
    const auto [av, bv] = Logic4ToAvalBval(lm.init_val);
    if (two_state) {
      os << pad << "V2 loc_" << li << "{" << (av & ~bv) << "ULL, " << lm.width << "u, "
         << (lm.is_signed ? "true" : "false") << "};\n";
    } else {
      os << pad << "V4 loc_" << li << "{" << av << "ULL, " << bv << "ULL, " << lm.width << "u, "
         << (lm.is_signed ? "true" : "false") << "};\n";
    }
  }
}

inline void CollectInlineLvalWrites(const ir::IrLvalue& lv, std::span<const SignalId> sig_map,
                                    std::unordered_set<uint32_t>& out_sigs) {
  if (const auto* sl = std::get_if<ir::SignalLval>(&lv.target); sl != nullptr) {
    const SignalId rs = ir::ResolveTemplateSignal(sl->signal, sig_map);
    if (rs.IsValid()) {
      out_sigs.insert(static_cast<uint32_t>(rs.Index()));
    }
  } else if (const auto* cl = std::get_if<ir::ConcatLval>(&lv.target); cl != nullptr) {
    for (const ir::IrLvalue& part : cl->parts) {
      CollectInlineLvalWrites(part, sig_map, out_sigs);
    }
  }
}

inline void CollectInlineStmtWrites(const ir::IrStmt* stmt, std::span<const SignalId> sig_map,
                                    std::unordered_set<uint32_t>& out_sigs) {
  if (stmt == nullptr) {
    return;
  }
  std::visit(
      [&](const auto& n) {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          for (const auto& s : n.stmts) {
            CollectInlineStmtWrites(s.get(), sig_map, out_sigs);
          }
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          CollectInlineStmtWrites(n.then_branch.get(), sig_map, out_sigs);
          CollectInlineStmtWrites(n.else_branch.get(), sig_map, out_sigs);
        } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          for (const auto& it : n.items) {
            CollectInlineStmtWrites(it.body.get(), sig_map, out_sigs);
          }
        } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
          for (const auto& s : n.init) {
            CollectInlineStmtWrites(s.get(), sig_map, out_sigs);
          }
          for (const auto& s : n.step) {
            CollectInlineStmtWrites(s.get(), sig_map, out_sigs);
          }
          CollectInlineStmtWrites(n.body.get(), sig_map, out_sigs);
        } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
          CollectInlineLvalWrites(n.lhs, sig_map, out_sigs);
        }
      },
      stmt->node);
}

inline void EmitByteArray(std::string_view name, const std::vector<uint8_t>& vals,
                          std::ostringstream& os) {
  const size_t n = std::max<size_t>(1u, vals.size());
  os << "static constexpr uint8_t " << name << "[" << n << "] = {";
  for (size_t i = 0u; i < vals.size(); ++i) {
    if (i > 0u) {
      os << ",";
    }
    if ((i % 32u) == 0u) {
      os << "\n  ";
    }
    os << static_cast<uint32_t>(vals[i]);
  }
  if (vals.empty()) {
    os << "1";
  }
  os << "\n};\n";
}

inline void WriteEscapedCString(std::string_view s, std::ostringstream& os) {
  os << '"';
  for (const char c : s) {
    if (c == '\\' || c == '"') {
      os << '\\';
    }
    os << c;
  }
  os << '"';
}

inline void EmitCompactSignalNames(const ir::SimDesign& design,
                                   std::vector<std::string>& exported_names,
                                   std::ostringstream& os) {
  exported_names.reserve(design.signals.size());
  if (design.signals.empty()) {
    os << "static const char* lookup_sig_name(uint32_t) noexcept { return \"\"; }\n\n";
    return;
  }

  std::vector<std::string> scopes;
  std::unordered_map<std::string, uint32_t> scope_map;
  std::vector<std::string> leaves;
  std::unordered_map<std::string, uint32_t> leaf_map;
  std::vector<std::pair<uint32_t, uint32_t>> scope_runs;
  std::vector<uint32_t> sig_leaves;
  sig_leaves.reserve(design.signals.size());
  size_t pool_bytes = 0u;

  for (const ir::SimSignal& s : design.signals) {
    exported_names.push_back(s.full_path);
    pool_bytes += s.full_path.size() + 1u;
    const size_t dot = s.full_path.rfind('.');
    const bool has_scope = (dot != std::string::npos && dot > 0u);
    const std::string sc = has_scope ? s.full_path.substr(0u, dot) : std::string{};
    const std::string lf = has_scope ? s.full_path.substr(dot + 1u) : s.full_path;
    auto [sit, sinserted] = scope_map.emplace(sc, static_cast<uint32_t>(scopes.size()));
    if (sinserted) {
      scopes.push_back(sc);
    }
    auto [lit, linserted] = leaf_map.emplace(lf, static_cast<uint32_t>(leaves.size()));
    if (linserted) {
      leaves.push_back(lf);
    }
    sig_leaves.push_back(lit->second);
    if (!scope_runs.empty() && scope_runs.back().second == sit->second) {
      ++scope_runs.back().first;
    } else {
      scope_runs.emplace_back(1u, sit->second);
    }
  }

  os << "static const char* const kScopeNames[" << scopes.size() << "] = {\n";
  for (size_t i = 0u; i < scopes.size(); ++i) {
    if ((i % 4u) == 0u) {
      os << "  ";
    }
    WriteEscapedCString(scopes[i], os);
    os << ",";
    if ((i % 4u) == 3u || i + 1u == scopes.size()) {
      os << "\n";
    }
  }
  os << "};\nstatic const char* const kLeafNames[" << leaves.size() << "] = {\n";
  for (size_t i = 0u; i < leaves.size(); ++i) {
    if ((i % 8u) == 0u) {
      os << "  ";
    }
    WriteEscapedCString(leaves[i], os);
    os << ",";
    if ((i % 8u) == 7u || i + 1u == leaves.size()) {
      os << "\n";
    }
  }
  os << "};\nstatic constexpr uint32_t kSigScopeRuns[" << scope_runs.size() << "][2] = {\n";
  for (size_t i = 0u; i < scope_runs.size(); ++i) {
    if ((i % 12u) == 0u) {
      os << "  ";
    }
    os << "{" << scope_runs[i].first << "," << scope_runs[i].second << "},";
    if ((i % 12u) == 11u || i + 1u == scope_runs.size()) {
      os << "\n";
    }
  }
  const char* leaf_ty = (leaves.size() <= 65535u) ? "uint16_t" : "uint32_t";
  os << "};\nstatic constexpr " << leaf_ty << " kSigLeaf[" << sig_leaves.size() << "] = {";
  for (size_t i = 0u; i < sig_leaves.size(); ++i) {
    if (i > 0u) {
      os << ",";
    }
    if ((i % 32u) == 0u) {
      os << "\n  ";
    }
    os << sig_leaves[i];
  }
  os << "\n};\n"
     << "static const char* lookup_sig_name(uint32_t idx) noexcept {\n"
     << "  static const char* const* kNames = []() noexcept -> const char* const* {\n"
     << "    static char pool[" << std::max<size_t>(1u, pool_bytes) << "];\n"
     << "    static const char* ptrs[" << design.signals.size() << "];\n"
     << "    char* p = pool; uint32_t i = 0u;\n"
     << "    for (const auto& r : kSigScopeRuns) {\n"
     << "      const char* sc = kScopeNames[r[1]]; const size_t sl = std::strlen(sc);\n"
     << "      for (uint32_t k = 0u; k < r[0]; ++k, ++i) {\n"
     << "        ptrs[i] = p;\n"
     << "        if (sl > 0u) { std::memcpy(p, sc, sl); p += sl; *p++ = '.'; }\n"
     << "        const char* lf = kLeafNames[kSigLeaf[i]]; const size_t ll = std::strlen(lf);\n"
     << "        std::memcpy(p, lf, ll + 1u); p += ll + 1u;\n"
     << "      }\n"
     << "    }\n"
     << "    return ptrs;\n"
     << "  }();\n"
     << "  return (idx < kSigCount) ? kNames[idx] : \"\";\n"
     << "}\n\n";
}

inline void EmitCompactInitSignals(const ir::SimDesign& design, bool emit_2s,
                                   std::string_view pfx, std::ostringstream& os) {
  struct InitGroup {
    uint64_t a = 0u;
    uint64_t b = 0u;
    std::vector<std::pair<uint32_t, uint32_t>> runs;
  };
  std::vector<InitGroup> groups;
  std::map<std::pair<uint64_t, uint64_t>, size_t> key_to_group;

  for (size_t i = 0u; i < design.signals.size(); ++i) {
    const auto [av_raw, bv_raw] = Logic4ToAvalBval(design.signals[i].init_val);
    const uint64_t av = emit_2s ? (av_raw & ~bv_raw) : av_raw;
    const uint64_t bv = emit_2s ? 0ULL : bv_raw;
    if (av == 0ULL && bv == 0ULL) {
      continue;
    }
    const auto key = std::make_pair(av, bv);
    auto [it, inserted] = key_to_group.emplace(key, groups.size());
    if (inserted) {
      groups.push_back(InitGroup{.a = av, .b = bv, .runs = {}});
    }
    auto& runs = groups[it->second].runs;
    const uint32_t idx = static_cast<uint32_t>(i);
    if (!runs.empty() && runs.back().first + runs.back().second == idx) {
      ++runs.back().second;
    } else {
      runs.emplace_back(idx, 1u);
    }
  }

  for (size_t gi = 0u; gi < groups.size(); ++gi) {
    const auto& runs = groups[gi].runs;
    if (runs.size() < 2u) {
      continue;
    }
    os << "static constexpr uint32_t kInitRng_" << gi << "[" << runs.size() << "][2] = {\n";
    for (size_t j = 0u; j < runs.size(); ++j) {
      if ((j % 12u) == 0u) {
        os << "  ";
      }
      os << "{" << runs[j].first << "," << runs[j].second << "},";
      if ((j % 12u) == 11u || j + 1u == runs.size()) {
        os << "\n";
      }
    }
    os << "};\n";
  }

  os << "static void init_signals(" << pfx << "_state* m) noexcept {\n"
     << "  std::memset(m->a, 0, sizeof(m->a));\n"
     << "  std::memset(m->b, 0, sizeof(m->b));\n"
     << "  std::memset(m->dirty, 0, sizeof(m->dirty));\n";
  for (size_t gi = 0u; gi < groups.size(); ++gi) {
    const InitGroup& g = groups[gi];
    if (g.runs.size() >= 2u) {
      os << "  for (const auto& r : kInitRng_" << gi
         << ") { for (uint32_t i = r[0]; i < r[0] + r[1]; ++i) { m->a[i] = " << g.a << "ULL;";
      if (g.b != 0ULL) {
        os << " m->b[i] = " << g.b << "ULL;";
      }
      os << " } }\n";
    } else if (g.runs.size() == 1u) {
      const auto [start, cnt] = g.runs[0];
      if (cnt >= 3u) {
        os << "  for (uint32_t i = " << start << "u; i < " << (start + cnt)
           << "u; ++i) { m->a[i] = " << g.a << "ULL;";
        if (g.b != 0ULL) {
          os << " m->b[i] = " << g.b << "ULL;";
        }
        os << " }\n";
      } else {
        for (uint32_t k = 0u; k < cnt; ++k) {
          os << "  m->a[" << (start + k) << "u] = " << g.a << "ULL;";
          if (g.b != 0ULL) {
            os << " m->b[" << (start + k) << "u] = " << g.b << "ULL;";
          }
          os << "\n";
        }
      }
    }
  }
  os << "}\n\n";
}

struct WireCopyGroup {
  uint32_t begin = 0u;
  uint32_t end = 0u;
  uint32_t width_flags = 0u;  // bits [7:0] = width, bit 8 = force 2-state
};

enum class NativeTmplPhase : uint8_t {
  kComb = 0,
  kFf = 1,
};

struct SlotTypeSpec {
  bool uniform = true;
  uint32_t width = 1u;
  bool is_signed = false;
  bool four_state = true;
};

struct SharedTemplatePlan {
  uint32_t template_index = 0u;
  NativeTmplPhase phase = NativeTmplPhase::kComb;
  bool is_cont_net = false;
  bool can_batch = true;
  bool has_blocking_sig_write = false;
  std::vector<uint32_t> used_template_slots;
  std::unordered_map<uint32_t, uint32_t> slot_to_local;
  std::vector<SlotTypeSpec> slot_specs;
  std::vector<uint32_t> write_template_slots;
  std::vector<uint32_t> write_concrete_signals;
  std::vector<uint32_t> instance_procs;
  std::vector<std::vector<uint32_t>> instance_sig_indices;
  std::unordered_map<uint32_t, uint32_t> proc_to_inst;
};

struct NativeTemplateAnalysis {
  std::vector<SharedTemplatePlan> templates;
  std::unordered_map<uint32_t, size_t> tmpl_idx_to_plan;
  std::unordered_map<uint32_t, size_t> proc_to_plan;
  std::vector<std::pair<uint32_t, uint32_t>> wire_copy_pairs;
  std::vector<WireCopyGroup> wire_copy_groups;
  std::unordered_set<uint32_t> wire_copy_procs;
  bool need_sig_meta_tables = false;
};

struct NativeTypeInfo {
  uint32_t width = 1u;
  bool is_signed = false;
  bool width_known = true;
};

struct CodegenCtx {
  const ir::SimDesign& design;
  bool two_state = false;
  bool in_ff = false;
  bool template_mode = false;
  const std::vector<ir::LocalSlotMeta>* locals = nullptr;
  std::span<const SignalId> sig_map{};
  const SharedTemplatePlan* tmpl_plan = nullptr;
  mutable uint32_t next_tmp = 0u;

  [[nodiscard]] NativeTypeInfo InferExprType(const ir::IrExpr& expr) const noexcept {
    return std::visit(
        [&](const auto& n) -> NativeTypeInfo {
          using T = std::decay_t<decltype(n)>;
          if constexpr (std::is_same_v<T, ir::ConstExpr>) {
            return {.width = n.is_unsized_fill ? 1u : n.value.Width(),
                    .is_signed = n.is_unsized_fill ? false : n.value.IsSigned(),
                    .width_known = true};
          } else if constexpr (std::is_same_v<T, ir::SignalReadExpr>) {
            if (template_mode && tmpl_plan != nullptr && ir::IsTemplateSignalSlot(n.signal)) {
              const auto it = tmpl_plan->slot_to_local.find(ir::TemplateSignalSlotIndex(n.signal));
              if (it == tmpl_plan->slot_to_local.end()) {
                return {.width = 1u, .is_signed = false, .width_known = true};
              }
              const SlotTypeSpec& sp = tmpl_plan->slot_specs[it->second];
              return {.width = sp.width, .is_signed = sp.is_signed, .width_known = sp.uniform};
            }
            const SignalId rs = ir::ResolveTemplateSignal(n.signal, sig_map);
            if (!rs.IsValid() || rs.Index() >= design.signals.size()) {
              return {.width = 1u, .is_signed = false, .width_known = true};
            }
            const ir::SimSignal& s = design.signals[rs.Index()];
            return {.width = s.width, .is_signed = s.is_signed, .width_known = true};
          } else if constexpr (std::is_same_v<T, ir::LocalReadExpr>) {
            if (locals != nullptr && n.slot < locals->size()) {
              const ir::LocalSlotMeta& lm = (*locals)[n.slot];
              return {.width = lm.width, .is_signed = lm.is_signed, .width_known = true};
            }
            return {.width = n.width, .is_signed = n.is_signed, .width_known = true};
          } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
            return {.width = n.width, .is_signed = n.result_signed, .width_known = true};
          } else if constexpr (std::is_same_v<T, ir::ConcatIrExpr>) {
            uint32_t sum = 0u;
            bool known = true;
            for (const auto& p : n.parts) {
              const NativeTypeInfo pi = InferExprType(*p);
              sum += pi.width;
              known = known && pi.width_known;
            }
            return {.width = std::max<uint32_t>(1u, sum), .is_signed = false, .width_known = known};
          } else if constexpr (std::is_same_v<T, ir::ReplicateIrExpr>) {
            uint32_t unit_w = 0u;
            bool known = true;
            for (const auto& p : n.parts) {
              const NativeTypeInfo pi = InferExprType(*p);
              unit_w += pi.width;
              known = known && pi.width_known;
            }
            return {.width = std::max<uint32_t>(1u, unit_w * n.count),
                    .is_signed = false,
                    .width_known = known};
          } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
            return (n.op == ir::IrUnaryOp::kPlus || n.op == ir::IrUnaryOp::kMinus ||
                    n.op == ir::IrUnaryOp::kBitNot)
                       ? InferExprType(*n.operand)
                       : NativeTypeInfo{.width = 1u, .is_signed = false, .width_known = true};
          } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
            switch (n.op) {
              case ir::IrBinaryOp::kLogAnd:
              case ir::IrBinaryOp::kLogOr:
              case ir::IrBinaryOp::kImplies:
              case ir::IrBinaryOp::kIff:
              case ir::IrBinaryOp::kEq:
              case ir::IrBinaryOp::kNeq:
              case ir::IrBinaryOp::kCaseEq:
              case ir::IrBinaryOp::kCaseNeq:
              case ir::IrBinaryOp::kWildEq:
              case ir::IrBinaryOp::kWildNeq:
              case ir::IrBinaryOp::kLt:
              case ir::IrBinaryOp::kLe:
              case ir::IrBinaryOp::kGt:
              case ir::IrBinaryOp::kGe:
                return {.width = 1u, .is_signed = false, .width_known = true};
              case ir::IrBinaryOp::kShl:
              case ir::IrBinaryOp::kShr:
              case ir::IrBinaryOp::kAShl:
              case ir::IrBinaryOp::kAShr:
                return InferExprType(*n.lhs);
              default: {
                const NativeTypeInfo li = InferExprType(*n.lhs);
                const NativeTypeInfo ri = InferExprType(*n.rhs);
                return {.width = std::max(li.width, ri.width),
                        .is_signed = li.is_signed && ri.is_signed,
                        .width_known = li.width_known && ri.width_known};
              }
            }
          } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
            const NativeTypeInfo ti = InferExprType(*n.then_expr);
            const NativeTypeInfo ei = InferExprType(*n.else_expr);
            return {.width = std::max(ti.width, ei.width),
                    .is_signed = ti.is_signed && ei.is_signed,
                    .width_known = ti.width_known && ei.width_known};
          } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
            const NativeTypeInfo inner = InferExprType(*n.operand);
            return {.width = (n.target_width > 0u) ? n.target_width : inner.width,
                    .is_signed = n.target_signed.value_or(inner.is_signed),
                    .width_known = (n.target_width > 0u) || inner.width_known};
          } else {
            return {.width = expr.cached_width > 0u ? expr.cached_width : 32u,
                    .is_signed = expr.cached_signed,
                    .width_known = true};
          }
        },
        expr.node);
  }

  [[nodiscard]] std::string EmitExpr(const ir::IrExpr& expr, uint32_t ctx_w = 0u,
                                     std::optional<bool> ctx_sg = std::nullopt) const;
  void EmitSignalWrite(SignalId raw_sig, const ir::BitSliceTarget* slice,
                       const std::string& rhs_expr, bool non_blocking, std::ostringstream& os,
                       uint32_t indent) const;
  void EmitLvalWrite(const ir::IrLvalue& lv, const std::string& rhs_expr, bool non_blocking,
                     std::ostringstream& os, uint32_t indent) const;
  void EmitStmt(const ir::IrStmt* stmt, std::ostringstream& os, uint32_t indent) const;
};

[[nodiscard]] inline bool IsSingleDriverNativeNet(const ir::SimDesign& design,
                                                  NetId net_id) noexcept {
  if (!net_id.IsValid() || net_id.Index() >= design.nets.size()) {
    return false;
  }
  const ir::SimNet& net = design.nets[net_id.Index()];
  // `NetKind::kWire` covers both `wire` and `tri` in `sv::NetKind`.
  // Reject `tri0`/`tri1`/`supply0`/`supply1`/`wand`/`wor`/`triand`/`trior`/`trireg`.
  return net.kind == NetKind::kWire && !net.is_real && !net.resolution_fn.has_value() &&
         net.drivers.size() == 1u && IsNativeSignalSupported(design, net.signal);
}

[[nodiscard]] inline bool IsSingleDriverPullOrSupplyNet(const ir::SimDesign& design,
                                                        NetId net_id) noexcept {
  if (!net_id.IsValid() || net_id.Index() >= design.nets.size()) {
    return false;
  }
  const ir::SimNet& net = design.nets[net_id.Index()];
  const bool is_ps = (net.kind == NetKind::kTri0 || net.kind == NetKind::kTri1 ||
                      net.kind == NetKind::kSupply0 || net.kind == NetKind::kSupply1);
  return is_ps && !net.is_real && !net.resolution_fn.has_value() && net.drivers.size() == 1u &&
         IsNativeSignalSupported(design, net.signal);
}

struct WireCopyCandidate {
  uint32_t dst_sig = 0u;
  uint32_t src_sig = 0u;
  uint32_t width = 0u;
  bool force_2s = false;
};

[[nodiscard]] inline std::optional<WireCopyCandidate> TryExtractWireCopy(
    const ir::SimDesign& design, const ir::SimProcess& proc) {
  if (proc.kind != ir::SimProcessKind::kContinuousAssign || proc.is_reactive || proc.is_var_init ||
      proc.gate_spec.has_value()) {
    return std::nullopt;
  }
  const std::span<const SignalId> sig_map = design.ProcessSigTable(proc);
  if (proc.cont_net_target.has_value()) {
    if (!IsSingleDriverNativeNet(design, proc.cont_net_target->net)) {
      return std::nullopt;
    }
    const SignalId dst_id = design.nets[proc.cont_net_target->net.Index()].signal;
    const ir::SimSignal& dst = design.signals[dst_id.Index()];
    if (proc.cont_net_target->slice_lsb != 0u || proc.cont_net_target->width != dst.width) {
      return std::nullopt;
    }
    const ir::IrExpr* rhs = design.ProcessContRhs(proc);
    if (rhs == nullptr) {
      return std::nullopt;
    }
    const auto* sr = std::get_if<ir::SignalReadExpr>(&rhs->node);
    if (sr == nullptr) {
      return std::nullopt;
    }
    const SignalId src_id = ir::ResolveTemplateSignal(sr->signal, sig_map);
    if (!IsNativeSignalSupported(design, src_id) ||
        design.signals[src_id.Index()].width != dst.width) {
      return std::nullopt;
    }
    return WireCopyCandidate{.dst_sig = static_cast<uint32_t>(dst_id.Index()),
                             .src_sig = static_cast<uint32_t>(src_id.Index()),
                             .width = dst.width,
                             .force_2s = !dst.four_state};
  }

  const ir::IrStmt* body = design.ProcessBody(proc);
  if (body != nullptr) {
    if (const auto* blk = std::get_if<ir::BlockIrStmt>(&body->node);
        blk != nullptr && blk->stmts.size() == 1u) {
      body = blk->stmts[0].get();
    }
  }
  if (body == nullptr) {
    return std::nullopt;
  }
  const auto* as = std::get_if<ir::AssignIrStmt>(&body->node);
  if (as == nullptr || as->non_blocking || as->is_deposit || as->HasIntraTiming() ||
      as->rhs == nullptr) {
    return std::nullopt;
  }
  const auto* sl = std::get_if<ir::SignalLval>(&as->lhs.target);
  const auto* sr = std::get_if<ir::SignalReadExpr>(&as->rhs->node);
  if (sl == nullptr || sl->slice.has_value() || sl->clocking != nullptr || sr == nullptr) {
    return std::nullopt;
  }
  const SignalId dst_id = ir::ResolveTemplateSignal(sl->signal, sig_map);
  const SignalId src_id = ir::ResolveTemplateSignal(sr->signal, sig_map);
  if (!IsNativeSignalSupported(design, dst_id) || !IsNativeSignalSupported(design, src_id)) {
    return std::nullopt;
  }
  const ir::SimSignal& dst = design.signals[dst_id.Index()];
  if ((dst.backing_net.IsValid() && !IsSingleDriverNativeNet(design, dst.backing_net)) ||
      design.signals[src_id.Index()].width != dst.width || as->lhs.width != dst.width) {
    return std::nullopt;
  }
  return WireCopyCandidate{.dst_sig = static_cast<uint32_t>(dst_id.Index()),
                           .src_sig = static_cast<uint32_t>(src_id.Index()),
                           .width = dst.width,
                           .force_2s = !dst.four_state};
}

[[nodiscard]] NativeTemplateAnalysis AnalyzeProcessTemplates(const ir::SimDesign& design);

void EmitTemplateFunctionDef(const ir::SimDesign& design, const SharedTemplatePlan& plan,
                             bool two_state, std::string_view fn_qual_and_name,
                             std::ostringstream& os);

void EmitInlineProcessBody(const ir::SimDesign& design, const ir::SimProcess& proc,
                           NativeTmplPhase phase, bool emit_2s, std::ostringstream& os);

void EmitSharedTemplateDecls(const ir::SimDesign& design, const NativeTemplateAnalysis& analysis,
                             bool two_state, std::ostringstream& os,
                             bool emit_template_bodies = true);

void EmitPhaseDispatch(const ir::SimDesign& design, const NativeTemplateAnalysis& analysis,
                       NativeTmplPhase phase, bool emit_2s, std::ostringstream& os,
                       std::string_view tmpl_fn_prefix = "eval_tmpl_",
                       const std::unordered_set<uint32_t>* external_inline_procs = nullptr);

}  // namespace svpp::sim::native_detail
