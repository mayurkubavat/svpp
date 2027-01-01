/**
 * @file lower_nd_const_array.cpp
 * @brief N-D constant unpacked-array evaluation and single-eval indexing, unpacked dimension
 * descriptor builders for locals/signals, scoped static HVL resolution, and indexed array-method
 * receiver resolution.
 */
#include <fmt/format.h>

#include <algorithm>
#include <bit>
#include <charconv>
#include <cstddef>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

constexpr size_t kMaxNdConstArrayElems = 4096u;
constexpr uint32_t kMaxNdConstArrayDims = 16u;

lang::Expr MakeScopedKeyIdent(std::string_view key, SourceLoc loc) {
  lang::IdentExpr id;
  std::vector<std::string> parts;
  for (size_t pos = 0u; pos <= key.size();) {
    const size_t sep = key.find("::", pos);
    if (sep == std::string_view::npos) {
      parts.emplace_back(key.substr(pos));
      break;
    }
    parts.emplace_back(key.substr(pos, sep - pos));
    pos = sep + 2u;
  }
  if (parts.size() <= 1u) {
    id.name = parts.empty() ? std::string(key) : std::move(parts[0]);
  } else {
    id.name = std::move(parts.back());
    parts.pop_back();
    if (parts.size() == 1u) id.package_scope = parts[0];
    for (std::string& seg : parts) id.scope_chain.push_back(lang::ScopeSegment{.name = std::move(seg)});
  }
  return lang::Expr{.node = std::move(id), .loc = loc};
}

ir::IrExprPtr MakeTempSlotRead(uint32_t slot, SourceLoc loc) {
  return std::make_unique<ir::IrExpr>(ir::IrExpr{
      .node = ir::LocalReadExpr{.slot = slot, .width = 64u, .is_signed = true, .four_state = true},
      .loc = loc});
}

ir::IrExprPtr MakeCastI64(ir::IrExprPtr op, SourceLoc loc) {
  return std::make_unique<ir::IrExpr>(ir::IrExpr{
      .node = ir::CastIrExpr{.target_width = 64u,
                             .target_signed = true,
                             .self_determined_operand = true,
                             .operand = std::move(op)},
      .loc = loc});
}

ir::IrExprPtr MakeAssignToTempSlot(LocalFrameBuilder& fb, std::string_view prefix,
                                   ir::IrExprPtr rhs, SourceLoc loc, uint32_t& out_slot) {
  const auto slot = static_cast<uint32_t>(fb.slots->size());
  fb.slots->push_back(ir::LocalSlotMeta{.name = fmt::format("{}_{}", prefix, slot),
                                        .width = 64u,
                                        .is_signed = true,
                                        .four_state = true,
                                        .init_val = Logic4::AllX(64u, true)});
  auto dst = std::make_unique<ir::IrLvalue>(ir::IrLvalue{
      .target = ir::LocalLval{.slot = slot, .width = 64u, .is_signed = true, .four_state = true},
      .width = 64u,
      .is_signed = true,
      .four_state = true});
  out_slot = slot;
  return std::make_unique<ir::IrExpr>(ir::IrExpr{
      .node = ir::AssignmentIrExpr{.lhs = std::move(dst), .rhs = std::move(rhs)}, .loc = loc});
}

ir::IrExprPtr MakeBool1(bool v, SourceLoc loc) {
  return std::make_unique<ir::IrExpr>(
      ir::IrExpr{.node = ir::ConstExpr{.value = Logic4::FromU64(1u, v ? 1u : 0u, false)},
                 .loc = loc});
}

}  // namespace

std::optional<ir::IrExprPtr> Lowerer::HoistSingleEvalIndexSlot(
    const lang::Expr& index_expr, std::optional<size_t> sidx, LocalFrameBuilder* fb,
    const std::string& pkg_ctx, SourceLoc loc, uint32_t& out_slot) {
  if (fb == nullptr || fb->slots == nullptr || fb->assignment_forbidden) {
    return std::nullopt;
  }
  auto raw_idx = LowerExpr(index_expr, sidx, fb, nullptr, pkg_ctx);
  if (!raw_idx.has_value()) {
    return std::nullopt;
  }
  return MakeAssignToTempSlot(*fb, "$const_arr_idx", MakeCastI64(std::move(*raw_idx), loc), loc,
                              out_slot);
}

std::optional<ClassConstArrayParam> Lowerer::EvalConstArrayLocalParamNd(
    const lang::ResolvedType& ert, std::span<const lang::RangeDim> dims,
    const lang::Expr& init_expr, size_t eval_sidx, const LocalFrameBuilder* fb) const {
  if (dims.empty() || dims.size() > kMaxNdConstArrayDims) {
    return std::nullopt;
  }
  if (dims.size() == 1u) {
    return EvalConstArrayLocalParam(ert, dims[0], init_expr, eval_sidx, fb);
  }
  auto eval_i64 = [&](const lang::Expr& ex) -> std::optional<int64_t> {
    auto r = EvalStaticI64(ex, eval_sidx, fb);
    return r.has_value() ? std::optional<int64_t>{*r} : std::nullopt;
  };
  const auto opt_sidx =
      (eval_sidx < scopes_.size()) ? std::optional<size_t>{eval_sidx} : std::nullopt;

  // Resolve each dimension's (left, right, count).
  std::vector<std::pair<int64_t, int64_t>> bounds;
  std::vector<size_t> counts;
  bounds.reserve(dims.size());
  counts.reserve(dims.size());
  size_t total = 1u;
  const lang::Expr* probe_expr = &init_expr;
  for (size_t d = 0u; d < dims.size(); ++d) {
    const lang::RangeDim& rd = dims[d];
    int64_t l = 0;
    int64_t r = 0;
    size_t cnt = 0u;
    if (rd.kind == lang::RangeDim::Kind::kSize && rd.msb != nullptr) {
      const auto n = eval_i64(*rd.msb);
      if (!n || *n <= 0 || *n > static_cast<int64_t>(kMaxNdConstArrayElems)) return std::nullopt;
      cnt = static_cast<size_t>(*n);
      l = 0;
      r = static_cast<int64_t>(cnt - 1u);
    } else if (rd.kind == lang::RangeDim::Kind::kRange && rd.msb != nullptr && rd.lsb != nullptr) {
      const auto hi = eval_i64(*rd.msb);
      const auto lo = eval_i64(*rd.lsb);
      if (!hi || !lo) return std::nullopt;
      const uint64_t diff = (*hi >= *lo) ? (static_cast<uint64_t>(*hi) - static_cast<uint64_t>(*lo))
                                         : (static_cast<uint64_t>(*lo) - static_cast<uint64_t>(*hi));
      if (diff >= kMaxNdConstArrayElems) return std::nullopt;
      cnt = static_cast<size_t>(diff + 1u);
      l = *hi;
      r = *lo;
    } else if ((rd.kind == lang::RangeDim::Kind::kDynamic ||
                rd.kind == lang::RangeDim::Kind::kQueue) &&
               probe_expr != nullptr) {
      const auto* pat = std::get_if<lang::AssignPatternExpr>(&probe_expr->node);
      if (pat == nullptr || pat->items.empty()) return std::nullopt;
      cnt = pat->items.size();
      l = 0;
      r = static_cast<int64_t>(cnt - 1u);
    } else {
      return std::nullopt;
    }
    if (cnt == 0u || cnt > kMaxNdConstArrayElems / total) return std::nullopt;
    total *= cnt;
    bounds.emplace_back(l, r);
    counts.push_back(cnt);
    if (probe_expr != nullptr) {
      if (const auto* pat = std::get_if<lang::AssignPatternExpr>(&probe_expr->node);
          pat != nullptr && !pat->items.empty() && pat->items[0].value != nullptr) {
        probe_expr = pat->items[0].value.get();
      } else {
        probe_expr = nullptr;
      }
    }
  }

  std::vector<size_t> strides(dims.size(), 1u);
  for (size_t d = dims.size() - 1u; d-- > 0u;) {
    strides[d] = strides[d + 1u] * counts[d + 1u];
  }

  const bool is_str = (ert.kind == lang::BaseTypeKind::kString);
  const bool is_real = (ert.kind == lang::BaseTypeKind::kReal);
  const uint32_t elem_w = (ert.width > 0u) ? ert.width : 32u;
  auto coerce_logic = [&](const Logic4& lv) {
    Logic4 out = lv.Resize(elem_w, lv.IsSigned());
    if (out.IsSigned() != ert.is_signed) out = out.Resize(elem_w, ert.is_signed);
    return ert.four_state ? out : out.ToTwoState();
  };
  auto coerce_cv = [&](const lang::ConstValue& src) -> std::optional<lang::ConstValue> {
    if (is_str) {
      if (const auto* sv = std::get_if<std::string>(&src)) return lang::ConstValue(*sv);
      if (const auto* lv = std::get_if<Logic4>(&src)) return lang::ConstValue(UnpackLogicToString(*lv));
      return std::nullopt;
    }
    if (is_real) {
      if (const auto* rv = std::get_if<double>(&src)) return lang::ConstValue(*rv);
      if (const auto* lv = std::get_if<Logic4>(&src); lv != nullptr && lv->IsKnown()) {
        if (const auto u = lv->Resize(64u, lv->IsSigned()).ToU64()) {
          return lang::ConstValue(lv->IsSigned() ? static_cast<double>(static_cast<int64_t>(*u))
                                                 : static_cast<double>(*u));
        }
      }
      return std::nullopt;
    }
    if (const auto* lv = std::get_if<Logic4>(&src)) return lang::ConstValue(coerce_logic(*lv));
    if (const auto* sv = std::get_if<std::string>(&src))
      return lang::ConstValue(PackStringLiteralToLogic4(*sv, elem_w, ert.is_signed));
    return std::nullopt;
  };
  auto eval_elem = [&](const lang::Expr& ex) -> std::optional<lang::ConstValue> {
    if (is_str) {
      if (auto sv = EvalStaticString(ex, eval_sidx, fb)) return lang::ConstValue(std::move(*sv));
      if (auto lv = EvalStaticLogic(ex, eval_sidx, fb)) return lang::ConstValue(UnpackLogicToString(*lv));
      return std::nullopt;
    }
    if (!is_real) {
      if (const auto* sp = std::get_if<lang::AssignPatternExpr>(&ex.node)) {
        if (auto pr = EvalStaticAssignPattern(*sp, &ert, eval_sidx, fb); pr && pr->has_value()) {
          return lang::ConstValue(coerce_logic(**pr));
        }
      }
    }
    if (auto sv = EvalStaticString(ex, eval_sidx, fb)) {
      return is_real ? std::nullopt
                     : std::optional<lang::ConstValue>(
                           PackStringLiteralToLogic4(*sv, elem_w, ert.is_signed));
    }
    if (is_real) {
      auto rv = EvalStaticReal(ex, eval_sidx, fb);
      return rv ? std::optional<lang::ConstValue>(*rv) : std::nullopt;
    }
    if (auto cv = EvalStaticLogic(ex, eval_sidx, fb)) return lang::ConstValue(coerce_logic(*cv));
    if (auto rv = EvalStaticReal(ex, eval_sidx, fb)) {
      if (auto i64_val = SafeRoundDoubleToI64(*rv); i64_val.has_value()) {
        return lang::ConstValue(coerce_logic(Logic4::FromI64(elem_w, *i64_val, ert.is_signed)));
      }
    }
    return std::nullopt;
  };
  auto parse_key = [&](const lang::PatternItem& item, int64_t& out_key) -> bool {
    if (!item.key.has_value() || *item.key == "default") return false;
    const char* end = item.key->data() + item.key->size();
    if (const auto r = std::from_chars(item.key->data(), end, out_key);
        r.ec == std::errc{} && r.ptr == end)
      return true;
    if (item.key_expr != nullptr) {
      if (auto kv = eval_i64(*item.key_expr)) return out_key = *kv, true;
    }
    if (auto lit = Logic4::ParseSvLiteral(*item.key); lit.has_value() && lit->IsKnown()) {
      if (auto u = lit->Resize(64u, lit->IsSigned()).ToU64())
        return out_key = static_cast<int64_t>(*u), true;
    }
    if (item.value != nullptr) {
      if (auto kv = eval_i64(MakeScopedKeyIdent(*item.key, item.value->loc)))
        return out_key = *kv, true;
    }
    return false;
  };

  const lang::ConstValue def_val =
      is_str ? lang::ConstValue(std::string{})
             : (is_real ? lang::ConstValue(0.0) : lang::ConstValue(DefaultInitForType(ert)));
  std::vector<lang::ConstValue> elems(total, def_val);

  auto fill_dim = [&](auto&& self, size_t d, size_t base_off, const lang::Expr& ex) -> bool {
    if (d == dims.size()) {
      if (auto ev = eval_elem(ex)) {
        elems[base_off] = std::move(*ev);
        return true;
      }
      return false;
    }
    const size_t cnt = counts[d];
    const size_t stride = strides[d];
    const size_t slice_len = cnt * stride;
    const auto [left, right] = bounds[d];
    const bool asc = (left <= right);

    if (std::holds_alternative<lang::IdentExpr>(ex.node)) {
      if (auto src = LookupConstArrayParamForExpr(ex, opt_sidx, fb, current_pkg_ctx_);
          src.has_value() && src->elems.size() == slice_len) {
        for (size_t i = 0u; i < slice_len; ++i) {
          auto cv = coerce_cv(src->elems[i]);
          if (!cv) return false;
          elems[base_off + i] = std::move(*cv);
        }
        return true;
      }
      return false;
    }

    const auto* pat = std::get_if<lang::AssignPatternExpr>(&ex.node);
    if (pat == nullptr) {
      return false;
    }
    bool has_default = false;
    bool any_non_default_key = false;
    for (const lang::PatternItem& item : pat->items) {
      if (!item.key.has_value()) continue;
      if (*item.key == "default") {
        has_default = true;
        if (item.value != nullptr) {
          if (std::holds_alternative<lang::AssignPatternExpr>(item.value->node) &&
              self(self, d + 1u, base_off, *item.value)) {
            for (size_t s = 1u; s < cnt; ++s) {
              std::copy_n(elems.begin() + static_cast<std::ptrdiff_t>(base_off), stride,
                          elems.begin() + static_cast<std::ptrdiff_t>(base_off + s * stride));
            }
          } else if (auto dv = eval_elem(*item.value)) {
            std::fill_n(elems.begin() + static_cast<std::ptrdiff_t>(base_off), slice_len, *dv);
          } else {
            return false;
          }
        }
      } else {
        any_non_default_key = true;
      }
    }
    if (any_non_default_key) {
      for (const lang::PatternItem& item : pat->items) {
        if (!item.key.has_value() || *item.key == "default" || item.value == nullptr) continue;
        int64_t key = 0;
        if (!parse_key(item, key)) {
          return false;
        }
        if (asc ? (key < left || key > right) : (key > left || key < right)) {
          continue;
        }
        const auto slot = static_cast<size_t>(asc ? (key - left) : (left - key));
        if (slot < cnt && !self(self, d + 1u, base_off + slot * stride, *item.value)) {
          return false;
        }
      }
      return true;
    }
    size_t pos = 0u;
    for (const lang::PatternItem& item : pat->items) {
      if (item.key.has_value() || item.value == nullptr) continue;
      if (const auto* rep = std::get_if<lang::ReplicateExpr>(&item.value->node);
          item.is_replication && rep != nullptr) {
        const auto rcnt = rep->count ? eval_i64(*rep->count) : std::nullopt;
        if (!rcnt || *rcnt < 0 || *rcnt > static_cast<int64_t>(kMaxNdConstArrayElems)) return false;
        for (int64_t r = 0; r < *rcnt && pos < cnt; ++r) {
          for (const lang::ExprPtr& re : rep->elements) {
            if (!re || pos >= cnt) break;
            if (!self(self, d + 1u, base_off + pos * stride, *re)) return false;
            ++pos;
          }
        }
      } else if (pos < cnt) {
        if (!self(self, d + 1u, base_off + pos * stride, *item.value)) return false;
        ++pos;
      }
    }
    return pos > 0u || has_default || pat->items.empty();
  };

  if (!fill_dim(fill_dim, 0u, 0u, init_expr)) {
    return std::nullopt;
  }
  return ClassConstArrayParam{.elems = std::move(elems),
                              .left = bounds[0].first,
                              .right = bounds[0].second,
                              .dims = std::move(bounds),
                              .is_four_state = ert.four_state,
                              .elem_type = ert};
}

std::optional<Result<ir::IrExprPtr>> Lowerer::TryLowerSingleEvalConstArrayIndexNd(
    const lang::IndexExpr& node, std::optional<size_t> sidx, LocalFrameBuilder* fb,
    const std::string& pkg_ctx, SourceLoc loc) {
  if (node.base == nullptr || node.index == nullptr) {
    return std::nullopt;
  }
  std::vector<const lang::Expr*> idxs;
  idxs.push_back(node.index.get());
  const lang::Expr* root = node.base.get();
  while (const auto* nix = root ? std::get_if<lang::IndexExpr>(&root->node) : nullptr) {
    if (nix->base == nullptr || nix->index == nullptr) return std::nullopt;
    idxs.push_back(nix->index.get());
    root = nix->base.get();
  }
  std::ranges::reverse(idxs);
  const auto ca = LookupConstArrayParamForExpr(*root, sidx, fb, pkg_ctx);
  if (!ca.has_value() || ca->elems.empty()) {
    return std::nullopt;
  }

  std::vector<std::pair<int64_t, int64_t>> dims =
      !ca->dims.empty() ? ca->dims
                        : std::vector<std::pair<int64_t, int64_t>>{{ca->left, ca->right}};
  if (idxs.size() != dims.size()) {
    return std::nullopt;
  }

  const size_t nd = dims.size();
  std::vector<size_t> counts(nd, 0u);
  std::vector<bool> asc(nd, true);
  size_t total = 1u;
  for (size_t d = 0u; d < nd; ++d) {
    const auto [l, r] = dims[d];
    asc[d] = (l <= r);
    const uint64_t diff = asc[d] ? (static_cast<uint64_t>(r) - static_cast<uint64_t>(l))
                                 : (static_cast<uint64_t>(l) - static_cast<uint64_t>(r));
    if (diff >= kMaxNdConstArrayElems) return std::nullopt;
    counts[d] = static_cast<size_t>(diff + 1u);
    if (counts[d] > kMaxNdConstArrayElems / total) return std::nullopt;
    total *= counts[d];
  }
  if (total == 0u || total > ca->elems.size()) {
    return std::nullopt;
  }
  std::vector<size_t> strides(nd, 1u);
  for (size_t d = nd - 1u; d-- > 0u;) {
    strides[d] = strides[d + 1u] * counts[d + 1u];
  }

  auto elem_ir = [&](size_t slot) -> ir::IrExprPtr {
    const lang::ConstValue& cv = ca->elems[slot];
    if (const auto* lv = std::get_if<Logic4>(&cv))
      return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = ir::ConstExpr{.value = *lv}, .loc = loc});
    if (const auto* sv = std::get_if<std::string>(&cv))
      return std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::StringConstExpr{.value = *sv}, .loc = loc});
    if (const auto* rv = std::get_if<double>(&cv))
      return std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::ConstExpr{.value = Logic4::FromU64(64u, std::bit_cast<uint64_t>(*rv), false),
                                .is_real = true},
          .loc = loc});
    return nullptr;
  };
  const bool is_str = std::holds_alternative<std::string>(ca->elems[0]);
  const bool is_real = std::holds_alternative<double>(ca->elems[0]);
  const auto* first_lv = std::get_if<Logic4>(&ca->elems[0]);
  const uint32_t elem_w = first_lv != nullptr ? first_lv->Width() : std::max(1u, ca->elem_type.width);
  const bool elem_sgn = first_lv != nullptr ? first_lv->IsSigned() : ca->elem_type.is_signed;
  auto default_elem = [&]() -> ir::IrExprPtr {
    if (is_str)
      return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = ir::StringConstExpr{}, .loc = loc});
    if (is_real)
      return std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::ConstExpr{.value = Logic4::Zero(64u, false), .is_real = true}, .loc = loc});
    const Logic4 dv =
        ca->is_four_state ? Logic4::AllX(elem_w, elem_sgn) : Logic4::Zero(elem_w, elem_sgn);
    return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = ir::ConstExpr{.value = dv}, .loc = loc});
  };

  const size_t eval_sidx = sidx.value_or(scopes_.size());
  std::vector<std::optional<int64_t>> static_idxs(nd);
  bool all_static = true;
  for (size_t d = 0u; d < nd; ++d) {
    if (auto ci = EvalStaticI64(*idxs[d], eval_sidx, fb); ci.has_value()) {
      static_idxs[d] = *ci;
    } else {
      all_static = false;
    }
  }
  if (all_static) {
    size_t flat = 0u;
    for (size_t d = 0u; d < nd; ++d) {
      const int64_t off = asc[d] ? (*static_idxs[d] - dims[d].first) : (dims[d].first - *static_idxs[d]);
      if (off < 0 || static_cast<size_t>(off) >= counts[d]) {
        return Result<ir::IrExprPtr>(default_elem());
      }
      flat += static_cast<size_t>(off) * strides[d];
    }
    if (auto e = elem_ir(flat); e != nullptr) return Result<ir::IrExprPtr>(std::move(e));
    return Result<ir::IrExprPtr>(default_elem());
  }

  auto build_offset_expr = [&](size_t d, ir::IrExprPtr raw_i64) -> ir::IrExprPtr {
    const int64_t left = dims[d].first;
    if (asc[d]) {
      if (left == 0) return raw_i64;
      return std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::BinaryIrExpr{
              .op = ir::IrBinaryOp::kSub, .lhs = std::move(raw_i64), .rhs = MakeConstI64(left, loc)},
          .loc = loc});
    }
    return std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::BinaryIrExpr{
            .op = ir::IrBinaryOp::kSub, .lhs = MakeConstI64(left, loc), .rhs = std::move(raw_i64)},
        .loc = loc});
  };
  auto build_bounds_check = [&](ir::IrExprPtr off_first, ir::IrExprPtr off_second,
                                size_t cnt) -> ir::IrExprPtr {
    auto ge0 = std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::BinaryIrExpr{
            .op = ir::IrBinaryOp::kGe, .lhs = std::move(off_first), .rhs = MakeConstI64(0, loc)},
        .loc = loc});
    auto lt_cnt = std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kLt,
                                 .lhs = std::move(off_second),
                                 .rhs = MakeConstI64(static_cast<int64_t>(cnt), loc)},
        .loc = loc});
    auto in_rng = std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::TernaryIrExpr{
            .cond = std::move(ge0), .then_expr = std::move(lt_cnt), .else_expr = MakeBool1(false, loc)},
        .loc = loc});
    return std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::BinaryIrExpr{
            .op = ir::IrBinaryOp::kCaseEq, .lhs = std::move(in_rng), .rhs = MakeBool1(true, loc)},
        .loc = loc});
  };

  // Single-eval linearized flat index computation.
  const bool can_hoist = (fb != nullptr && fb->slots != nullptr && !fb->assignment_forbidden &&
                          (total > 1u || nd > 1u));
  std::optional<uint32_t> flat_slot;
  ir::IrExprPtr hoisted_flat;
  if (can_hoist) {
    if (nd == 1u) {
      auto raw = LowerExpr(*idxs[0], sidx, fb, nullptr, pkg_ctx);
      if (!raw.has_value()) return Result<ir::IrExprPtr>(std::unexpected(std::move(raw).error()));
      uint32_t slot = 0u;
      hoisted_flat =
          MakeAssignToTempSlot(*fb, "$const_arr_idx", MakeCastI64(std::move(*raw), loc), loc, slot);
      flat_slot = slot;
    } else {
      std::vector<std::optional<uint32_t>> dim_slots(nd);
      ir::IrExprPtr all_ok;
      bool static_oob = false;
      for (size_t d = 0u; d < nd; ++d) {
        if (static_idxs[d].has_value()) {
          const int64_t off =
              asc[d] ? (*static_idxs[d] - dims[d].first) : (dims[d].first - *static_idxs[d]);
          if (off < 0 || static_cast<size_t>(off) >= counts[d]) static_oob = true;
          continue;
        }
        auto raw = LowerExpr(*idxs[d], sidx, fb, nullptr, pkg_ctx);
        if (!raw.has_value()) return Result<ir::IrExprPtr>(std::unexpected(std::move(raw).error()));
        ir::IrExprPtr off_e = build_offset_expr(d, MakeCastI64(std::move(*raw), loc));
        uint32_t dslot = 0u;
        ir::IrExprPtr d_asgn =
            MakeAssignToTempSlot(*fb, "$const_arr_dim", std::move(off_e), loc, dslot);
        dim_slots[d] = dslot;
        ir::IrExprPtr ok_d =
            build_bounds_check(std::move(d_asgn), MakeTempSlotRead(dslot, loc), counts[d]);
        all_ok = (all_ok == nullptr)
                     ? std::move(ok_d)
                     : std::make_unique<ir::IrExpr>(ir::IrExpr{
                           .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kBitAnd,
                                                    .lhs = std::move(all_ok),
                                                    .rhs = std::move(ok_d)},
                           .loc = loc});
      }
      if (static_oob) {
        ir::IrExprPtr f0 = MakeBool1(false, loc);
        all_ok = (all_ok == nullptr)
                     ? std::move(f0)
                     : std::make_unique<ir::IrExpr>(ir::IrExpr{
                           .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kBitAnd,
                                                    .lhs = std::move(all_ok),
                                                    .rhs = std::move(f0)},
                           .loc = loc});
      }
      ir::IrExprPtr flat_sum;
      if (!static_oob) {
        for (size_t d = 0u; d < nd; ++d) {
          ir::IrExprPtr term;
          if (dim_slots[d].has_value()) {
            term = MakeTempSlotRead(*dim_slots[d], loc);
            if (strides[d] > 1u) {
              term = std::make_unique<ir::IrExpr>(ir::IrExpr{
                  .node = ir::BinaryIrExpr{
                      .op = ir::IrBinaryOp::kMul,
                      .lhs = std::move(term),
                      .rhs = MakeConstI64(static_cast<int64_t>(strides[d]), loc)},
                  .loc = loc});
            }
          } else {
            const int64_t off =
                asc[d] ? (*static_idxs[d] - dims[d].first) : (dims[d].first - *static_idxs[d]);
            const int64_t contrib = off * static_cast<int64_t>(strides[d]);
            if (contrib == 0) continue;
            term = MakeConstI64(contrib, loc);
          }
          flat_sum = (flat_sum == nullptr)
                         ? std::move(term)
                         : std::make_unique<ir::IrExpr>(ir::IrExpr{
                               .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kAdd,
                                                        .lhs = std::move(flat_sum),
                                                        .rhs = std::move(term)},
                               .loc = loc});
        }
      }
      if (flat_sum == nullptr) flat_sum = MakeConstI64(0, loc);
      ir::IrExprPtr guarded = std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::TernaryIrExpr{.cond = all_ok != nullptr ? std::move(all_ok) : MakeBool1(true, loc),
                                    .then_expr = std::move(flat_sum),
                                    .else_expr = MakeConstI64(-1, loc)},
          .loc = loc});
      uint32_t fslot = 0u;
      hoisted_flat = MakeAssignToTempSlot(*fb, "$const_arr_idx", std::move(guarded), loc, fslot);
      flat_slot = fslot;
    }
  }

  auto build_inline_flat = [&]() -> Result<ir::IrExprPtr> {
    if (nd == 1u) {
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr raw, LowerExpr(*idxs[0], sidx, fb, nullptr, pkg_ctx));
      return MakeCastI64(std::move(raw), loc);
    }
    ir::IrExprPtr all_ok;
    ir::IrExprPtr flat_sum;
    for (size_t d = 0u; d < nd; ++d) {
      if (static_idxs[d].has_value()) {
        const int64_t off =
            asc[d] ? (*static_idxs[d] - dims[d].first) : (dims[d].first - *static_idxs[d]);
        if (off < 0 || static_cast<size_t>(off) >= counts[d]) return MakeConstI64(-1, loc);
        const int64_t contrib = off * static_cast<int64_t>(strides[d]);
        if (contrib != 0) {
          ir::IrExprPtr t = MakeConstI64(contrib, loc);
          flat_sum = (flat_sum == nullptr)
                         ? std::move(t)
                         : std::make_unique<ir::IrExpr>(ir::IrExpr{
                               .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kAdd,
                                                        .lhs = std::move(flat_sum),
                                                        .rhs = std::move(t)},
                               .loc = loc});
        }
        continue;
      }
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr r1, LowerExpr(*idxs[d], sidx, fb, nullptr, pkg_ctx));
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr r2, LowerExpr(*idxs[d], sidx, fb, nullptr, pkg_ctx));
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr r3, LowerExpr(*idxs[d], sidx, fb, nullptr, pkg_ctx));
      ir::IrExprPtr ok_d = build_bounds_check(build_offset_expr(d, MakeCastI64(std::move(r1), loc)),
                                              build_offset_expr(d, MakeCastI64(std::move(r2), loc)),
                                              counts[d]);
      all_ok = (all_ok == nullptr)
                   ? std::move(ok_d)
                   : std::make_unique<ir::IrExpr>(ir::IrExpr{
                         .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kBitAnd,
                                                  .lhs = std::move(all_ok),
                                                  .rhs = std::move(ok_d)},
                         .loc = loc});
      ir::IrExprPtr term = build_offset_expr(d, MakeCastI64(std::move(r3), loc));
      if (strides[d] > 1u) {
        term = std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kMul,
                                     .lhs = std::move(term),
                                     .rhs = MakeConstI64(static_cast<int64_t>(strides[d]), loc)},
            .loc = loc});
      }
      flat_sum = (flat_sum == nullptr)
                     ? std::move(term)
                     : std::make_unique<ir::IrExpr>(ir::IrExpr{
                           .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kAdd,
                                                    .lhs = std::move(flat_sum),
                                                    .rhs = std::move(term)},
                           .loc = loc});
    }
    if (flat_sum == nullptr) flat_sum = MakeConstI64(0, loc);
    if (all_ok == nullptr) return flat_sum;
    return std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::TernaryIrExpr{
            .cond = std::move(all_ok), .then_expr = std::move(flat_sum), .else_expr = MakeConstI64(-1, loc)},
        .loc = loc});
  };

  size_t first_valid = total;
  for (size_t i = 0u; i < total; ++i) {
    if (elem_ir(i) != nullptr) {
      first_valid = i;
      break;
    }
  }
  ir::IrExprPtr acc = default_elem();
  for (size_t i = total; i-- > 0u;) {
    ir::IrExprPtr val = elem_ir(i);
    if (val == nullptr) continue;
    ir::IrExprPtr lhs_idx;
    if (flat_slot.has_value()) {
      lhs_idx = (i == first_valid) ? std::move(hoisted_flat) : MakeTempSlotRead(*flat_slot, loc);
    } else {
      auto inl = build_inline_flat();
      if (!inl.has_value()) return Result<ir::IrExprPtr>(std::unexpected(std::move(inl).error()));
      lhs_idx = std::move(*inl);
    }
    const int64_t target_key =
        (nd == 1u) ? (asc[0] ? (dims[0].first + static_cast<int64_t>(i))
                             : (dims[0].first - static_cast<int64_t>(i)))
                   : static_cast<int64_t>(i);
    ir::IrExprPtr cmp = std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::BinaryIrExpr{
            .op = ir::IrBinaryOp::kCaseEq, .lhs = std::move(lhs_idx), .rhs = MakeConstI64(target_key, loc)},
        .loc = loc});
    acc = std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::TernaryIrExpr{
            .cond = std::move(cmp), .then_expr = std::move(val), .else_expr = std::move(acc)},
        .loc = loc});
  }
  return Result<ir::IrExprPtr>(std::move(acc));
}

std::optional<Result<Logic4>> Lowerer::TryEvalConstArrayElemNd(
    const lang::Expr& root_expr, std::span<const lang::Expr* const> idx_exprs, size_t sidx,
    const LocalFrameBuilder* fb) const {
  const auto* bid = std::get_if<lang::IdentExpr>(&root_expr.node);
  if (bid == nullptr || idx_exprs.empty()) {
    return std::nullopt;
  }
  if (idx_exprs.size() == 1u) {
    return TryEvalConstArrayElem(*bid, *idx_exprs[0], sidx, fb);
  }
  const std::optional<size_t> opt_sidx =
      (sidx < scopes_.size()) ? std::optional<size_t>{sidx} : std::nullopt;
  const auto ca = LookupConstArrayParamForExpr(root_expr, opt_sidx, fb, current_pkg_ctx_);
  if (!ca.has_value() || ca->elems.empty()) {
    return std::nullopt;
  }
  const size_t nd = ca->dims.empty() ? 1u : ca->dims.size();
  if (idx_exprs.size() != nd) {
    return std::nullopt;
  }
  size_t linear = 0u;
  bool oob = false;
  for (size_t d = 0u; d < nd; ++d) {
    auto iv = EvalStaticI64(*idx_exprs[d], sidx, fb);
    if (!iv.has_value()) {
      return Result<Logic4>(std::unexpected(std::move(iv).error()));
    }
    const auto [left, right] = ca->dims[d];
    const bool asc = (left <= right);
    const uint64_t span = (asc ? (static_cast<uint64_t>(right) - static_cast<uint64_t>(left))
                               : (static_cast<uint64_t>(left) - static_cast<uint64_t>(right))) +
                          1u;
    if (asc ? (*iv < left || *iv > right) : (*iv > left || *iv < right)) {
      oob = true;
      continue;
    }
    const auto norm = static_cast<size_t>(asc ? (*iv - left) : (left - *iv));
    linear = linear * static_cast<size_t>(span) + norm;
  }
  if (oob || linear >= ca->elems.size()) {
    if (const auto* lv0 = std::get_if<Logic4>(&ca->elems[0]); lv0 != nullptr) {
      return Result<Logic4>(ca->is_four_state ? Logic4::AllX(lv0->Width(), lv0->IsSigned())
                                              : Logic4::Zero(lv0->Width(), lv0->IsSigned()));
    }
    return std::nullopt;
  }
  if (const auto* lv = std::get_if<Logic4>(&ca->elems[linear]); lv != nullptr) {
    return Result<Logic4>(*lv);
  }
  return std::nullopt;
}

}  // namespace svpp::frontend::detail
