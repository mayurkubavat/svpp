#include <algorithm>
#include <bit>
#include <cstdint>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

constexpr size_t kMaxWildcardExpandedBlocks = 4096u;
constexpr uint64_t kMaxWithEvalValues = 65536u;

std::pair<int64_t, int64_t> ComputeCoverpointDomain(uint32_t width, bool is_signed) noexcept {
  const uint32_t w = width == 0u ? 32u : std::min(width, 64u);
  if (is_signed) {
    if (w >= 64u) {
      return {std::numeric_limits<int64_t>::min(), std::numeric_limits<int64_t>::max()};
    }
    const uint64_t half = uint64_t{1} << (w - 1u);
    return {-static_cast<int64_t>(half), static_cast<int64_t>(half - 1u)};
  }
  if (w >= 63u) {
    return {0, std::numeric_limits<int64_t>::max()};
  }
  return {0, static_cast<int64_t>((uint64_t{1} << w) - 1u)};
}

std::vector<ir::BinRangeIR> CoalesceBinRanges(std::vector<std::pair<int64_t, int64_t>> ivs) {
  std::vector<ir::BinRangeIR> out;
  if (ivs.empty()) {
    return out;
  }
  std::ranges::sort(ivs, [](const auto& a, const auto& b) {
    if (a.first != b.first) {
      return a.first < b.first;
    }
    return a.second < b.second;
  });
  std::vector<std::pair<int64_t, int64_t>> merged;
  merged.push_back(ivs.front());
  for (size_t i = 1; i < ivs.size(); ++i) {
    auto& back = merged.back();
    if (ivs[i].first <= back.second ||
        (back.second < std::numeric_limits<int64_t>::max() && ivs[i].first == back.second + 1)) {
      back.second = std::max(back.second, ivs[i].second);
    } else {
      merged.push_back(ivs[i]);
    }
  }
  out.reserve(merged.size());
  for (const auto& [lo, hi] : merged) {
    out.push_back(ir::BinRangeIR{.low = lo, .high = hi, .is_range = (lo != hi)});
  }
  return out;
}

int64_t SignExtendWidth(uint64_t raw, uint32_t width, bool is_signed) noexcept {
  const uint32_t w = width == 0u ? 32u : std::min(width, 64u);
  const uint64_t mask = (w >= 64u) ? ~uint64_t{0} : ((uint64_t{1} << w) - 1u);
  const uint64_t masked = raw & mask;
  if (!is_signed || w >= 64u) {
    return static_cast<int64_t>(masked);
  }
  const uint64_t sign_bit = uint64_t{1} << (w - 1u);
  if ((masked & sign_bit) != 0u) {
    return static_cast<int64_t>(masked | ~mask);
  }
  return static_cast<int64_t>(masked);
}

std::optional<int64_t> EvalWithItemExpr(const lang::Expr& expr, int64_t item_val, uint32_t cp_w,
                                        bool cp_signed, const lang::ElaboratedInstance* elab) {
  if (const auto* lit = std::get_if<lang::IntLiteralExpr>(&expr.node); lit != nullptr) {
    if (auto parsed = Logic4::ParseSvLiteral(lit->raw); parsed.has_value()) {
      return static_cast<int64_t>(parsed->Resize(64, parsed->IsSigned()).ToU64().value_or(0));
    }
    return std::nullopt;
  }
  if (const auto* id = std::get_if<lang::IdentExpr>(&expr.node); id != nullptr) {
    if (id->name == "item") {
      return item_val;
    }
    if (elab != nullptr) {
      if (const auto pit = elab->params.find(id->name); pit != elab->params.end()) {
        if (const auto* lv = std::get_if<Logic4>(&pit->second); lv != nullptr) {
          return static_cast<int64_t>(lv->Resize(64, lv->IsSigned()).ToU64().value_or(0));
        }
      }
      if (const auto eit = elab->enum_constants.find(id->name); eit != elab->enum_constants.end()) {
        return static_cast<int64_t>(
            eit->second.Resize(64, eit->second.IsSigned()).ToU64().value_or(0));
      }
    }
    return std::nullopt;
  }
  if (const auto* u = std::get_if<lang::UnaryExpr>(&expr.node); u != nullptr) {
    const auto ov = EvalWithItemExpr(*u->operand, item_val, cp_w, cp_signed, elab);
    if (!ov.has_value()) {
      return std::nullopt;
    }
    const auto uv = static_cast<uint64_t>(*ov);
    const uint32_t w = std::min<uint32_t>(std::max<uint32_t>(1u, cp_w), 64u);
    const uint64_t mask = (w >= 64u) ? ~uint64_t{0} : ((uint64_t{1} << w) - 1u);
    switch (u->op) {
      case lang::UnaryOp::kPlus:
        return ov;
      case lang::UnaryOp::kMinus:
        return -*ov;
      case lang::UnaryOp::kBitNot:
        return static_cast<int64_t>(~uv);
      case lang::UnaryOp::kLogNot:
        return (*ov == 0) ? 1 : 0;
      case lang::UnaryOp::kRedAnd:
        return ((uv & mask) == mask) ? 1 : 0;
      case lang::UnaryOp::kRedNand:
        return ((uv & mask) != mask) ? 1 : 0;
      case lang::UnaryOp::kRedOr:
        return ((uv & mask) != 0u) ? 1 : 0;
      case lang::UnaryOp::kRedNor:
        return ((uv & mask) == 0u) ? 1 : 0;
      case lang::UnaryOp::kRedXor:
        return (static_cast<unsigned>(std::popcount(uv & mask)) & 1u) != 0u ? 1 : 0;
      case lang::UnaryOp::kRedXnor:
        return (static_cast<unsigned>(std::popcount(uv & mask)) & 1u) == 0u ? 1 : 0;
      default:
        return std::nullopt;
    }
  }
  if (const auto* b = std::get_if<lang::BinaryExpr>(&expr.node); b != nullptr) {
    const auto lv = EvalWithItemExpr(*b->lhs, item_val, cp_w, cp_signed, elab);
    const auto rv = EvalWithItemExpr(*b->rhs, item_val, cp_w, cp_signed, elab);
    if (!lv.has_value() || !rv.has_value()) {
      return std::nullopt;
    }
    const auto lu = static_cast<uint64_t>(*lv);
    const auto ru = static_cast<uint64_t>(*rv);
    switch (b->op) {
      case lang::BinaryOp::kAdd:
        return *lv + *rv;
      case lang::BinaryOp::kSub:
        return *lv - *rv;
      case lang::BinaryOp::kMul:
        return *lv * *rv;
      case lang::BinaryOp::kDiv:
        return (*rv != 0) ? std::optional<int64_t>(*lv / *rv) : std::optional<int64_t>(0);
      case lang::BinaryOp::kMod:
        return (*rv != 0) ? std::optional<int64_t>(*lv % *rv) : std::optional<int64_t>(0);
      case lang::BinaryOp::kBitAnd:
        return static_cast<int64_t>(lu & ru);
      case lang::BinaryOp::kBitOr:
        return static_cast<int64_t>(lu | ru);
      case lang::BinaryOp::kBitXor:
        return static_cast<int64_t>(lu ^ ru);
      case lang::BinaryOp::kBitXnor:
        return static_cast<int64_t>(~(lu ^ ru));
      case lang::BinaryOp::kLogAnd:
        return (*lv != 0 && *rv != 0) ? 1 : 0;
      case lang::BinaryOp::kLogOr:
        return (*lv != 0 || *rv != 0) ? 1 : 0;
      case lang::BinaryOp::kEq:
      case lang::BinaryOp::kCaseEq:
      case lang::BinaryOp::kWildEq:
        return (*lv == *rv) ? 1 : 0;
      case lang::BinaryOp::kNeq:
      case lang::BinaryOp::kCaseNeq:
      case lang::BinaryOp::kWildNeq:
        return (*lv != *rv) ? 1 : 0;
      case lang::BinaryOp::kLt:
        return (*lv < *rv) ? 1 : 0;
      case lang::BinaryOp::kLe:
        return (*lv <= *rv) ? 1 : 0;
      case lang::BinaryOp::kGt:
        return (*lv > *rv) ? 1 : 0;
      case lang::BinaryOp::kGe:
        return (*lv >= *rv) ? 1 : 0;
      case lang::BinaryOp::kShl:
      case lang::BinaryOp::kAShl:
        return (ru >= 64u) ? 0 : static_cast<int64_t>(lu << ru);
      case lang::BinaryOp::kShr:
        return (ru >= 64u) ? 0 : static_cast<int64_t>(lu >> ru);
      case lang::BinaryOp::kAShr: {
        if (ru >= 64u) {
          return (*lv < 0) ? -1 : 0;
        }
        if (ru == 0u) {
          return lv;
        }
        const uint64_t sign_ext = (*lv < 0) ? (~uint64_t{0} << (64u - ru)) : uint64_t{0};
        return static_cast<int64_t>((lu >> ru) | sign_ext);
      }
      default:
        return std::nullopt;
    }
  }
  if (const auto* t = std::get_if<lang::TernaryExpr>(&expr.node); t != nullptr) {
    const auto cv = EvalWithItemExpr(*t->cond, item_val, cp_w, cp_signed, elab);
    if (!cv.has_value()) {
      return std::nullopt;
    }
    return (*cv != 0) ? EvalWithItemExpr(*t->then_expr, item_val, cp_w, cp_signed, elab)
                      : EvalWithItemExpr(*t->else_expr, item_val, cp_w, cp_signed, elab);
  }
  if (const auto* ix = std::get_if<lang::IndexExpr>(&expr.node); ix != nullptr) {
    const auto bv = EvalWithItemExpr(*ix->base, item_val, cp_w, cp_signed, elab);
    const auto iv = EvalWithItemExpr(*ix->index, item_val, cp_w, cp_signed, elab);
    if (!bv.has_value() || !iv.has_value() || *iv < 0 || *iv >= 64) {
      return 0;
    }
    return static_cast<int64_t>((static_cast<uint64_t>(*bv) >> static_cast<uint32_t>(*iv)) & 1u);
  }
  if (const auto* sl = std::get_if<lang::SliceExpr>(&expr.node); sl != nullptr) {
    const auto bv = EvalWithItemExpr(*sl->base, item_val, cp_w, cp_signed, elab);
    const auto lv = EvalWithItemExpr(*sl->lhs, item_val, cp_w, cp_signed, elab);
    const auto rv = EvalWithItemExpr(*sl->rhs, item_val, cp_w, cp_signed, elab);
    if (!bv.has_value() || !lv.has_value() || !rv.has_value()) {
      return std::nullopt;
    }
    int64_t msb = *lv;
    int64_t lsb = *rv;
    if (sl->kind == lang::SliceKind::kIndexedPlus) {
      lsb = *lv;
      msb = *lv + std::max<int64_t>(1, *rv) - 1;
    } else if (sl->kind == lang::SliceKind::kIndexedMinus) {
      msb = *lv;
      lsb = *lv - std::max<int64_t>(1, *rv) + 1;
    } else if (msb < lsb) {
      std::swap(msb, lsb);
    }
    if (lsb < 0 || lsb >= 64) {
      return 0;
    }
    const uint32_t sw = static_cast<uint32_t>(std::min<int64_t>(64, msb - lsb + 1));
    const uint64_t mask = (sw >= 64u) ? ~uint64_t{0} : ((uint64_t{1} << sw) - 1u);
    return static_cast<int64_t>((static_cast<uint64_t>(*bv) >> static_cast<uint32_t>(lsb)) & mask);
  }
  if (const auto* ie = std::get_if<lang::InsideExpr>(&expr.node); ie != nullptr) {
    const auto vv = EvalWithItemExpr(*ie->value, item_val, cp_w, cp_signed, elab);
    if (!vv.has_value()) {
      return std::nullopt;
    }
    for (const lang::InsideRange& r : ie->ranges) {
      const auto lo = EvalWithItemExpr(*r.low, item_val, cp_w, cp_signed, elab);
      if (!lo.has_value()) {
        continue;
      }
      if (r.high == nullptr) {
        if (*vv == *lo) {
          return 1;
        }
      } else {
        const auto hi = EvalWithItemExpr(*r.high, item_val, cp_w, cp_signed, elab);
        if (hi.has_value()) {
          const int64_t a = std::min(*lo, *hi);
          const int64_t b = std::max(*lo, *hi);
          if (*vv >= a && *vv <= b) {
            return 1;
          }
        }
      }
    }
    return 0;
  }
  if (const auto* call = std::get_if<lang::CallExpr>(&expr.node); call != nullptr) {
    if (const auto* cid = std::get_if<lang::IdentExpr>(&call->callee->node);
        cid != nullptr && !call->args.empty()) {
      const auto av = EvalWithItemExpr(*call->args[0], item_val, cp_w, cp_signed, elab);
      if (!av.has_value()) {
        return std::nullopt;
      }
      const uint32_t w = std::min<uint32_t>(std::max<uint32_t>(1u, cp_w), 64u);
      const uint64_t mask = (w >= 64u) ? ~uint64_t{0} : ((uint64_t{1} << w) - 1u);
      const uint64_t uv = static_cast<uint64_t>(*av) & mask;
      const int ones = std::popcount(uv);
      if (cid->name == "$countones") {
        return ones;
      }
      if (cid->name == "$onehot") {
        return (ones == 1) ? 1 : 0;
      }
      if (cid->name == "$onehot0") {
        return (ones <= 1) ? 1 : 0;
      }
      if (cid->name == "$clog2") {
        if (uv <= 1u) {
          return 0;
        }
        return static_cast<int64_t>(64u - static_cast<uint32_t>(std::countl_zero(uv - 1u)));
      }
      if (cid->name == "$signed") {
        return SignExtendWidth(uv, w, true);
      }
      if (cid->name == "$unsigned") {
        return static_cast<int64_t>(uv);
      }
    }
  }
  if (const auto* cast = std::get_if<lang::CastExpr>(&expr.node); cast != nullptr) {
    return EvalWithItemExpr(*cast->operand, item_val, cp_w, cp_signed, elab);
  }
  return std::nullopt;
}

}  // namespace

void Lowerer::ExpandWildcardBin(const lang::AstBinDecl& b, uint32_t cp_w, bool cp_signed,
                                std::optional<size_t> sidx, ir::BinSpecIR& out) {
  out.is_wildcard = true;
  const uint32_t eff_w = std::min<uint32_t>(std::max<uint32_t>(1u, cp_w), 64u);
  std::vector<std::pair<int64_t, int64_t>> expanded_ivs;

  for (const lang::AstBinRange& r : b.ranges) {
    if (r.is_range || r.low == nullptr) {
      const ir::BinRangeIR br = LowerBinRange(r, sidx);
      const auto [dom_lo, dom_hi] = ComputeCoverpointDomain(eff_w, cp_signed);
      const int64_t lo = br.is_open_low ? dom_lo : br.low;
      const int64_t hi = br.is_open_high ? dom_hi : (br.is_range ? br.high : br.low);
      expanded_ivs.emplace_back(std::min(lo, hi), std::max(lo, hi));
      continue;
    }

    const Logic4 lv =
        EvalStaticLogic(*r.low, sidx.value_or(0)).value_or(Logic4::Zero(eff_w, cp_signed));
    uint64_t val_bits = 0;
    uint64_t care_mask = 0;
    for (uint32_t bit = 0; bit < eff_w; ++bit) {
      const Bit4 b4 = (bit < lv.Width()) ? lv.Bit(bit) : Bit4::kZero;
      if (b4 == Bit4::kOne) {
        val_bits |= (uint64_t{1} << bit);
        care_mask |= (uint64_t{1} << bit);
      } else if (b4 == Bit4::kZero) {
        care_mask |= (uint64_t{1} << bit);
      }
      // Bit4::kX / Bit4::kZ (`x`, `z`, `?`) leave care_mask bit = 0 (don't-care).
    }

    // Group trailing contiguous don't-care bits into single intervals!
    // Never cross the sign bit if signed (keep sign bit in `high_dc` so intervals stay monotonic).
    uint32_t low_dc = 0;
    const uint32_t low_dc_limit = (cp_signed && eff_w > 1u) ? (eff_w - 1u) : eff_w;
    while (low_dc < low_dc_limit && ((care_mask >> low_dc) & 1u) == 0u) {
      ++low_dc;
    }
    std::vector<uint32_t> high_dc;
    for (uint32_t bit = low_dc; bit < eff_w; ++bit) {
      if (((care_mask >> bit) & 1u) == 0u) {
        high_dc.push_back(bit);
      }
    }

    if (high_dc.size() <= 12u && (uint64_t{1} << high_dc.size()) <= kMaxWildcardExpandedBlocks) {
      const uint64_t num_blocks = uint64_t{1} << high_dc.size();
      const uint64_t block_span = (low_dc >= 64u) ? ~uint64_t{0} : ((uint64_t{1} << low_dc) - 1u);
      for (uint64_t combo = 0; combo < num_blocks; ++combo) {
        uint64_t base = val_bits & care_mask;
        for (size_t k = 0; k < high_dc.size(); ++k) {
          if (((combo >> k) & 1u) != 0u) {
            base |= (uint64_t{1} << high_dc[k]);
          }
        }
        const int64_t lo = SignExtendWidth(base, eff_w, cp_signed);
        const int64_t hi = SignExtendWidth(base | block_span, eff_w, cp_signed);
        expanded_ivs.emplace_back(std::min(lo, hi), std::max(lo, hi));
      }
    } else {
      // Sparse wide wildcard (>4096 intervals): preserve exact bitmask for collector matching.
      out.wildcard_patterns.push_back(
          ir::WildcardPatternIR{.value = val_bits & care_mask, .mask = care_mask});
    }
  }

  out.ranges = CoalesceBinRanges(std::move(expanded_ivs));
}

void Lowerer::FilterBinRangesWithExpr(const lang::Expr& with_expr, uint32_t cp_w, bool cp_signed,
                                      std::optional<size_t> sidx,
                                      std::vector<ir::BinRangeIR>& ranges) {
  const auto [dom_lo, dom_hi] = ComputeCoverpointDomain(cp_w, cp_signed);
  const lang::ElaboratedInstance* elab = sidx.has_value() ? scopes_[*sidx].elab : nullptr;

  std::vector<std::pair<int64_t, int64_t>> kept;
  uint64_t evaluated = 0;
  for (const ir::BinRangeIR& r : ranges) {
    int64_t lo = r.is_open_low ? dom_lo : r.low;
    int64_t hi = r.is_open_high ? dom_hi : (r.is_range ? r.high : r.low);
    if (lo > hi) {
      std::swap(lo, hi);
    }
    for (int64_t v = lo; v <= hi && evaluated < kMaxWithEvalValues; ++v, ++evaluated) {
      const auto res = EvalWithItemExpr(with_expr, v, cp_w, cp_signed, elab);
      if (res.has_value() && *res != 0) {
        kept.emplace_back(v, v);
      }
      if (v == hi) {
        break;
      }
    }
  }
  ranges = CoalesceBinRanges(std::move(kept));
}

}  // namespace svpp::frontend::detail
