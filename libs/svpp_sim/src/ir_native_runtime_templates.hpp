// =============================================================================
// svpp_sim/src/ir_native_runtime_templates.hpp — Embedded C++20 4-State/2-State
// Standalone Runtime Templates for Native Fused RTL Export
// =============================================================================

/// @file ir_native_runtime_templates.hpp
/// @brief Embedded C++20 4-state/2-state runtime templates emitted by `ir_native_codegen.cpp`.

#pragma once

#include <string_view>

namespace svpp::sim::native_detail {

inline constexpr std::string_view kNativeRuntimeCommon = R"cpp(
#include <bit>
#include <cstdint>
#include <cstring>

  namespace {
  inline uint64_t mask64(uint32_t w) noexcept {
    return (w >= 64u) ? ~uint64_t{0} : ((w == 0u) ? 0ULL : ((uint64_t{1} << w) - 1ULL));
  }
  inline int64_t sext64(uint64_t v, uint32_t w) noexcept {
    const uint64_t m = mask64(w);
    v &= m;
    if (w == 0u || w >= 64u)
      return static_cast<int64_t>(v);
    const uint64_t sb = uint64_t{1} << (w - 1u);
    return static_cast<int64_t>((v & sb) ? (v | ~m) : v);
  }
  inline uint64_t resize_bits(uint64_t v, uint32_t sw, uint32_t dw, bool sx) noexcept {
    const uint64_t ms = v & mask64(sw);
    if (dw <= sw)
      return ms & mask64(dw);
    if (sx && sw > 0u && sw < 64u && ((ms >> (sw - 1u)) & 1ULL) != 0ULL) {
      return (ms | ~mask64(sw)) & mask64(dw);
    }
    return ms & mask64(dw);
  }
  }  // namespace
)cpp";

inline constexpr std::string_view kNativeRuntime4State = R"cpp(
  namespace {
  struct V4 {
    uint64_t a = 0;  // IEEE 1800 aval: 0=(0,0), 1=(1,0), Z=(0,1), X=(1,1)
    uint64_t b = 0;  // IEEE 1800 bval
    uint32_t w = 1;
    bool sg = false;
  };
  inline V4 v_mk(uint64_t a, uint64_t b, uint32_t w, bool sg) noexcept {
    const uint64_t m = mask64(w);
    return V4{a & m, b & m, w, sg};
  }
  inline V4 v_allx(uint32_t w, bool sg = false) noexcept {
    const uint64_t m = mask64(w);
    return V4{m, m, w, sg};
  }
  inline V4 v_resize(V4 v, uint32_t dw, bool dsg) noexcept {
    const bool sx = v.sg && dsg;
    return v_mk(resize_bits(v.a, v.w, dw, sx), resize_bits(v.b, v.w, dw, sx), dw, dsg);
  }
  inline V4 v_assign(V4 v, uint32_t dw, bool dsg, bool four_state) noexcept {
    V4 r = v_resize(v, dw, v.sg);
    r.sg = dsg;
    if (!four_state) {
      r.a &= ~r.b;
      r.b = 0ULL;
    }
    return v_mk(r.a, r.b, dw, dsg);
  }
  inline bool v_is_true(V4 v) noexcept {
    return (v.a & ~v.b & mask64(v.w)) != 0ULL;
  }
  inline V4 v_plus(V4 v) noexcept {
    return v;
  }
  inline V4 v_not(V4 v) noexcept {
    const uint64_t m = mask64(v.w);
    return v_mk((~v.a | v.b) & m, v.b & m, v.w, v.sg);
  }
  inline V4 v_neg(V4 v) noexcept {
    if (v.b != 0ULL)
      return v_allx(v.w, v.sg);
    return v_mk((0ULL - v.a), 0ULL, v.w, v.sg);
  }
  inline V4 v_lnot(V4 v) noexcept {
    const uint64_t m = mask64(v.w);
    if ((v.a & ~v.b & m) != 0ULL)
      return V4{0ULL, 0ULL, 1u, false};
    if ((v.b & m) != 0ULL)
      return V4{1ULL, 1ULL, 1u, false};
    return V4{1ULL, 0ULL, 1u, false};
  }
  inline V4 v_red_and(V4 v) noexcept {
    const uint64_t m = mask64(v.w);
    if (((~v.a) & (~v.b) & m) != 0ULL)
      return V4{0ULL, 0ULL, 1u, false};
    if ((v.b & m) != 0ULL)
      return V4{1ULL, 1ULL, 1u, false};
    return V4{1ULL, 0ULL, 1u, false};
  }
  inline V4 v_red_nand(V4 v) noexcept {
    return v_lnot(v_red_and(v));
  }
  inline V4 v_red_or(V4 v) noexcept {
    return v_lnot(v_lnot(v));
  }
  inline V4 v_red_nor(V4 v) noexcept {
    return v_lnot(v);
  }
  inline V4 v_red_xor(V4 v) noexcept {
    if ((v.b & mask64(v.w)) != 0ULL)
      return V4{1ULL, 1ULL, 1u, false};
    return V4{static_cast<uint64_t>(std::popcount(v.a & mask64(v.w)) & 1), 0ULL, 1u, false};
  }
  inline V4 v_red_xnor(V4 v) noexcept {
    return v_lnot(v_red_xor(v));
  }
  inline void align_pair(V4& l, V4& r, uint32_t cw) noexcept {
    const uint32_t w = (cw > l.w && cw > r.w) ? cw : (l.w > r.w ? l.w : r.w);
    const bool sg = l.sg && r.sg;
    l = v_resize(l, w, sg);
    r = v_resize(r, w, sg);
  }
  inline V4 v_and(V4 l, V4 r, uint32_t cw) noexcept {
    align_pair(l, r, cw);
    const uint64_t z0 = ((~l.a & ~l.b) | (~r.a & ~r.b)) & mask64(l.w);
    const uint64_t b = (l.b | r.b) & ~z0;
    const uint64_t a = ((l.a & r.a) | b) & ~z0;
    return v_mk(a, b, l.w, l.sg);
  }
  inline V4 v_or(V4 l, V4 r, uint32_t cw) noexcept {
    align_pair(l, r, cw);
    const uint64_t o1 = ((l.a & ~l.b) | (r.a & ~r.b)) & mask64(l.w);
    const uint64_t b = (l.b | r.b) & ~o1;
    const uint64_t a = o1 | b;
    return v_mk(a, b, l.w, l.sg);
  }
  inline V4 v_xor(V4 l, V4 r, uint32_t cw) noexcept {
    align_pair(l, r, cw);
    const uint64_t b = (l.b | r.b) & mask64(l.w);
    const uint64_t a = ((l.a ^ r.a) | b) & mask64(l.w);
    return v_mk(a, b, l.w, l.sg);
  }
  inline V4 v_xnor(V4 l, V4 r, uint32_t cw) noexcept {
    return v_not(v_xor(l, r, cw));
  }
  inline V4 v_add(V4 l, V4 r, uint32_t cw) noexcept {
    align_pair(l, r, cw);
    if ((l.b | r.b) != 0ULL)
      return v_allx(l.w, l.sg);
    return v_mk(l.a + r.a, 0ULL, l.w, l.sg);
  }
  inline V4 v_sub(V4 l, V4 r, uint32_t cw) noexcept {
    align_pair(l, r, cw);
    if ((l.b | r.b) != 0ULL)
      return v_allx(l.w, l.sg);
    return v_mk(l.a - r.a, 0ULL, l.w, l.sg);
  }
  inline V4 v_mul(V4 l, V4 r, uint32_t cw) noexcept {
    align_pair(l, r, cw);
    if ((l.b | r.b) != 0ULL)
      return v_allx(l.w, l.sg);
    return v_mk(l.a * r.a, 0ULL, l.w, l.sg);
  }
  inline V4 v_shl(V4 l, V4 r, uint32_t cw) noexcept {
    const uint32_t w = (cw > l.w) ? cw : l.w;
    l = v_resize(l, w, l.sg);
    if (r.b != 0ULL)
      return v_allx(w, l.sg);
    if (r.a >= w)
      return v_mk(0ULL, 0ULL, w, l.sg);
    return v_mk(l.a << r.a, l.b << r.a, w, l.sg);
  }
  inline V4 v_shr(V4 l, V4 r, uint32_t cw) noexcept {
    const uint32_t w = (cw > l.w) ? cw : l.w;
    l = v_resize(l, w, l.sg);
    if (r.b != 0ULL)
      return v_allx(w, l.sg);
    if (r.a >= w)
      return v_mk(0ULL, 0ULL, w, l.sg);
    return v_mk(l.a >> r.a, l.b >> r.a, w, l.sg);
  }
  inline V4 v_ashr(V4 l, V4 r, uint32_t cw) noexcept {
    const uint32_t w = (cw > l.w) ? cw : l.w;
    l = v_resize(l, w, l.sg);
    if (r.b != 0ULL)
      return v_allx(w, l.sg);
    if (!l.sg)
      return v_shr(l, r, cw);
    const uint64_t m = mask64(w);
    const uint64_t sa = (l.a >> (w - 1u)) & 1ULL;
    const uint64_t sb = (l.b >> (w - 1u)) & 1ULL;
    if (r.a >= w)
      return v_mk(sa ? m : 0ULL, sb ? m : 0ULL, w, true);
    const uint64_t fill_mask = m & ~(m >> r.a);
    return v_mk((l.a >> r.a) | (sa ? fill_mask : 0ULL), (l.b >> r.a) | (sb ? fill_mask : 0ULL), w,
                true);
  }
  inline V4 v_land(V4 l, V4 r, uint32_t) noexcept {
    return v_and(v_red_or(l), v_red_or(r), 1u);
  }
  inline V4 v_lor(V4 l, V4 r, uint32_t) noexcept {
    return v_or(v_red_or(l), v_red_or(r), 1u);
  }
  inline V4 v_eq(V4 l, V4 r, uint32_t) noexcept {
    align_pair(l, r, 0u);
    if ((l.b | r.b) != 0ULL)
      return V4{1ULL, 1ULL, 1u, false};
    return V4{(l.a == r.a) ? 1ULL : 0ULL, 0ULL, 1u, false};
  }
  inline V4 v_neq(V4 l, V4 r, uint32_t) noexcept {
    return v_lnot(v_eq(l, r, 0u));
  }
  inline V4 v_ceq(V4 l, V4 r, uint32_t) noexcept {
    align_pair(l, r, 0u);
    return V4{(l.a == r.a && l.b == r.b) ? 1ULL : 0ULL, 0ULL, 1u, false};
  }
  inline V4 v_cneq(V4 l, V4 r, uint32_t) noexcept {
    return v_lnot(v_ceq(l, r, 0u));
  }
  inline V4 v_weq(V4 l, V4 r, uint32_t) noexcept {
    align_pair(l, r, 0u);
    const uint64_t care = (~r.b) & mask64(l.w);
    if (((l.a ^ r.a) & (~l.b) & care) != 0ULL)
      return V4{0ULL, 0ULL, 1u, false};
    if ((l.b & care) != 0ULL)
      return V4{1ULL, 1ULL, 1u, false};
    return V4{1ULL, 0ULL, 1u, false};
  }
  inline V4 v_wneq(V4 l, V4 r, uint32_t) noexcept {
    return v_lnot(v_weq(l, r, 0u));
  }
  inline V4 v_lt(V4 l, V4 r, uint32_t) noexcept {
    align_pair(l, r, 0u);
    if ((l.b | r.b) != 0ULL)
      return V4{1ULL, 1ULL, 1u, false};
    const bool ok = l.sg ? (sext64(l.a, l.w) < sext64(r.a, r.w)) : (l.a < r.a);
    return V4{ok ? 1ULL : 0ULL, 0ULL, 1u, false};
  }
  inline V4 v_le(V4 l, V4 r, uint32_t) noexcept {
    align_pair(l, r, 0u);
    if ((l.b | r.b) != 0ULL)
      return V4{1ULL, 1ULL, 1u, false};
    const bool ok = l.sg ? (sext64(l.a, l.w) <= sext64(r.a, r.w)) : (l.a <= r.a);
    return V4{ok ? 1ULL : 0ULL, 0ULL, 1u, false};
  }
  inline V4 v_gt(V4 l, V4 r, uint32_t) noexcept {
    return v_lt(r, l, 0u);
  }
  inline V4 v_ge(V4 l, V4 r, uint32_t) noexcept {
    return v_le(r, l, 0u);
  }
  inline V4 v_ternary(V4 c, V4 t, V4 e, uint32_t cw) noexcept {
    align_pair(t, e, cw);
    if (v_is_true(c))
      return t;
    if ((c.b & mask64(c.w)) == 0ULL)
      return e;
    const uint64_t diff = (t.a ^ e.a) | t.b | e.b;
    return v_mk((t.a & ~diff) | diff, diff, t.w, t.sg);
  }
  inline V4 v_slice(V4 base, V4 lsb, uint32_t w, int32_t base_lsb, bool desc, bool raw0,
                    int32_t idx_off, bool four_state) noexcept {
    if (lsb.b != 0ULL)
      return four_state ? v_allx(w, false) : v_mk(0ULL, 0ULL, w, false);
    const int64_t raw_ix = lsb.sg ? sext64(lsb.a, lsb.w) : static_cast<int64_t>(lsb.a);
    const int64_t ix = static_cast<int64_t>(static_cast<uint64_t>(raw_ix) +
                                            static_cast<uint64_t>(static_cast<int64_t>(idx_off)));
    const int64_t phys = raw0 ? ix : (desc ? (ix - base_lsb) : (base_lsb - ix));
    V4 out = four_state ? v_allx(w, false) : v_mk(0ULL, 0ULL, w, false);
    const int64_t hi_end = phys + static_cast<int64_t>(w);
    const int64_t lo = phys > 0 ? phys : 0;
    const int64_t hi = hi_end < static_cast<int64_t>(base.w) ? hi_end : static_cast<int64_t>(base.w);
    if (lo < hi) {
      const uint32_t cw = static_cast<uint32_t>(hi - lo);
      const uint32_t dst_off = static_cast<uint32_t>(lo - phys);
      const uint32_t src_off = static_cast<uint32_t>(lo);
      const uint64_t wm = mask64(cw);
      const uint64_t dm = wm << dst_off;
      out.a = (out.a & ~dm) | (((base.a >> src_off) & wm) << dst_off);
      out.b = (out.b & ~dm) | (((base.b >> src_off) & wm) << dst_off);
    }
    return out;
  }
  inline V4 v_concat(V4 hi, V4 lo) noexcept {
    if (hi.w == 0u)
      return v_mk(lo.a, lo.b, lo.w, false);
    const uint32_t nw = hi.w + lo.w;
    return v_mk((hi.a << lo.w) | lo.a, (hi.b << lo.w) | lo.b, nw > 64u ? 64u : nw, false);
  }
  inline V4 v_cast(V4 v, uint32_t tw, int tsg) noexcept {
    const uint32_t dw = (tw > 0u) ? tw : v.w;
    const bool dsg = (tsg < 0) ? v.sg : (tsg != 0);
    return v_resize(v, dw, dsg);
  }
  }  // namespace
)cpp";

inline constexpr std::string_view kNativeRuntime2State = R"cpp(
  namespace {
  struct V2 {
    uint64_t a = 0;
    uint32_t w = 1;
    bool sg = false;
  };
  inline V2 v_mk(uint64_t a, uint32_t w, bool sg) noexcept {
    return V2{a & mask64(w), w, sg};
  }
  inline V2 v_resize(V2 v, uint32_t dw, bool dsg) noexcept {
    return v_mk(resize_bits(v.a, v.w, dw, v.sg && dsg), dw, dsg);
  }
  inline V2 v_assign(V2 v, uint32_t dw, bool dsg, bool) noexcept {
    V2 r = v_resize(v, dw, v.sg);
    r.sg = dsg;
    return v_mk(r.a, dw, dsg);
  }
  inline bool v_is_true(V2 v) noexcept {
    return (v.a & mask64(v.w)) != 0ULL;
  }
  inline V2 v_plus(V2 v) noexcept {
    return v;
  }
  inline V2 v_not(V2 v) noexcept {
    return v_mk(~v.a, v.w, v.sg);
  }
  inline V2 v_neg(V2 v) noexcept {
    return v_mk(0ULL - v.a, v.w, v.sg);
  }
  inline V2 v_lnot(V2 v) noexcept {
    return V2{(v.a & mask64(v.w)) == 0ULL ? 1ULL : 0ULL, 1u, false};
  }
  inline V2 v_red_and(V2 v) noexcept {
    return V2{(v.a & mask64(v.w)) == mask64(v.w) ? 1ULL : 0ULL, 1u, false};
  }
  inline V2 v_red_nand(V2 v) noexcept {
    return v_lnot(v_red_and(v));
  }
  inline V2 v_red_or(V2 v) noexcept {
    return V2{(v.a & mask64(v.w)) != 0ULL ? 1ULL : 0ULL, 1u, false};
  }
  inline V2 v_red_nor(V2 v) noexcept {
    return v_lnot(v);
  }
  inline V2 v_red_xor(V2 v) noexcept {
    return V2{static_cast<uint64_t>(std::popcount(v.a & mask64(v.w)) & 1), 1u, false};
  }
  inline V2 v_red_xnor(V2 v) noexcept {
    return v_lnot(v_red_xor(v));
  }
  inline void align_pair(V2& l, V2& r, uint32_t cw) noexcept {
    const uint32_t w = (cw > l.w && cw > r.w) ? cw : (l.w > r.w ? l.w : r.w);
    const bool sg = l.sg && r.sg;
    l = v_resize(l, w, sg);
    r = v_resize(r, w, sg);
  }
  inline V2 v_and(V2 l, V2 r, uint32_t cw) noexcept {
    align_pair(l, r, cw);
    return v_mk(l.a & r.a, l.w, l.sg);
  }
  inline V2 v_or(V2 l, V2 r, uint32_t cw) noexcept {
    align_pair(l, r, cw);
    return v_mk(l.a | r.a, l.w, l.sg);
  }
  inline V2 v_xor(V2 l, V2 r, uint32_t cw) noexcept {
    align_pair(l, r, cw);
    return v_mk(l.a ^ r.a, l.w, l.sg);
  }
  inline V2 v_xnor(V2 l, V2 r, uint32_t cw) noexcept {
    align_pair(l, r, cw);
    return v_mk(~(l.a ^ r.a), l.w, l.sg);
  }
  inline V2 v_add(V2 l, V2 r, uint32_t cw) noexcept {
    align_pair(l, r, cw);
    return v_mk(l.a + r.a, l.w, l.sg);
  }
  inline V2 v_sub(V2 l, V2 r, uint32_t cw) noexcept {
    align_pair(l, r, cw);
    return v_mk(l.a - r.a, l.w, l.sg);
  }
  inline V2 v_mul(V2 l, V2 r, uint32_t cw) noexcept {
    align_pair(l, r, cw);
    return v_mk(l.a * r.a, l.w, l.sg);
  }
  inline V2 v_shl(V2 l, V2 r, uint32_t cw) noexcept {
    const uint32_t w = (cw > l.w) ? cw : l.w;
    l = v_resize(l, w, l.sg);
    return (r.a >= w) ? v_mk(0ULL, w, l.sg) : v_mk(l.a << r.a, w, l.sg);
  }
  inline V2 v_shr(V2 l, V2 r, uint32_t cw) noexcept {
    const uint32_t w = (cw > l.w) ? cw : l.w;
    l = v_resize(l, w, l.sg);
    return (r.a >= w) ? v_mk(0ULL, w, l.sg) : v_mk(l.a >> r.a, w, l.sg);
  }
  inline V2 v_ashr(V2 l, V2 r, uint32_t cw) noexcept {
    const uint32_t w = (cw > l.w) ? cw : l.w;
    l = v_resize(l, w, l.sg);
    if (!l.sg)
      return v_shr(l, r, cw);
    const int64_t sv = sext64(l.a, w);
    if (r.a >= w)
      return v_mk(sv < 0 ? mask64(w) : 0ULL, w, true);
    return v_mk(static_cast<uint64_t>(sv >> r.a), w, true);
  }
  inline V2 v_land(V2 l, V2 r, uint32_t) noexcept {
    return V2{(v_is_true(l) && v_is_true(r)) ? 1ULL : 0ULL, 1u, false};
  }
  inline V2 v_lor(V2 l, V2 r, uint32_t) noexcept {
    return V2{(v_is_true(l) || v_is_true(r)) ? 1ULL : 0ULL, 1u, false};
  }
  inline V2 v_eq(V2 l, V2 r, uint32_t) noexcept {
    align_pair(l, r, 0u);
    return V2{l.a == r.a ? 1ULL : 0ULL, 1u, false};
  }
  inline V2 v_neq(V2 l, V2 r, uint32_t) noexcept {
    return v_lnot(v_eq(l, r, 0u));
  }
  inline V2 v_ceq(V2 l, V2 r, uint32_t) noexcept {
    return v_eq(l, r, 0u);
  }
  inline V2 v_cneq(V2 l, V2 r, uint32_t) noexcept {
    return v_neq(l, r, 0u);
  }
  inline V2 v_weq(V2 l, V2 r, uint32_t) noexcept {
    return v_eq(l, r, 0u);
  }
  inline V2 v_wneq(V2 l, V2 r, uint32_t) noexcept {
    return v_neq(l, r, 0u);
  }
  inline V2 v_lt(V2 l, V2 r, uint32_t) noexcept {
    align_pair(l, r, 0u);
    const bool ok = l.sg ? (sext64(l.a, l.w) < sext64(r.a, r.w)) : (l.a < r.a);
    return V2{ok ? 1ULL : 0ULL, 1u, false};
  }
  inline V2 v_le(V2 l, V2 r, uint32_t) noexcept {
    align_pair(l, r, 0u);
    const bool ok = l.sg ? (sext64(l.a, l.w) <= sext64(r.a, r.w)) : (l.a <= r.a);
    return V2{ok ? 1ULL : 0ULL, 1u, false};
  }
  inline V2 v_gt(V2 l, V2 r, uint32_t) noexcept {
    return v_lt(r, l, 0u);
  }
  inline V2 v_ge(V2 l, V2 r, uint32_t) noexcept {
    return v_le(r, l, 0u);
  }
  inline V2 v_ternary(V2 c, V2 t, V2 e, uint32_t cw) noexcept {
    align_pair(t, e, cw);
    return v_is_true(c) ? t : e;
  }
  inline V2 v_slice(V2 base, V2 lsb, uint32_t w, int32_t base_lsb, bool desc, bool raw0,
                    int32_t idx_off, bool) noexcept {
    const int64_t raw_ix = lsb.sg ? sext64(lsb.a, lsb.w) : static_cast<int64_t>(lsb.a);
    const int64_t ix = static_cast<int64_t>(static_cast<uint64_t>(raw_ix) +
                                            static_cast<uint64_t>(static_cast<int64_t>(idx_off)));
    const int64_t phys = raw0 ? ix : (desc ? (ix - base_lsb) : (base_lsb - ix));
    uint64_t out = 0ULL;
    const int64_t hi_end = phys + static_cast<int64_t>(w);
    const int64_t lo = phys > 0 ? phys : 0;
    const int64_t hi = hi_end < static_cast<int64_t>(base.w) ? hi_end : static_cast<int64_t>(base.w);
    if (lo < hi) {
      const uint32_t cw = static_cast<uint32_t>(hi - lo);
      const uint32_t dst_off = static_cast<uint32_t>(lo - phys);
      const uint32_t src_off = static_cast<uint32_t>(lo);
      out = ((base.a >> src_off) & mask64(cw)) << dst_off;
    }
    return v_mk(out, w, false);
  }
  inline V2 v_concat(V2 hi, V2 lo) noexcept {
    if (hi.w == 0u)
      return v_mk(lo.a, lo.w, false);
    const uint32_t nw = hi.w + lo.w;
    return v_mk((hi.a << lo.w) | lo.a, nw > 64u ? 64u : nw, false);
  }
  inline V2 v_cast(V2 v, uint32_t tw, int tsg) noexcept {
    const uint32_t dw = (tw > 0u) ? tw : v.w;
    const bool dsg = (tsg < 0) ? v.sg : (tsg != 0);
    return v_resize(v, dw, dsg);
  }
  }  // namespace
)cpp";

}  // namespace svpp::sim::native_detail
