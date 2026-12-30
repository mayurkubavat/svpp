/**
 * @file lower_crv_ext.cpp
 * @brief Extended CRV constraint lowering for `local::`, array reductions, object-array members,
 * and `rand_mode`/`constraint_mode`.
 */
#include <fmt/format.h>

#include <algorithm>
#include <ranges>
#include <utility>

#include "elab_bind_gen.hpp"
#include "lower_internal.hpp"

namespace svpp::frontend::detail {

struct ResolvedCrvFieldChain {
  std::string dotted_name;
  const ir::ClassFieldMeta* leaf = nullptr;
};

std::optional<ResolvedCrvFieldChain> WalkClassFieldSegs(
    const ir::SimClassDef* cls, const std::vector<std::string>& segs,
    const std::vector<ir::SimClassDef>& classes);
std::optional<ResolvedCrvFieldChain> ResolveCrvFieldChain(
    const lang::Expr& expr, const ir::SimClassDef* root_cls,
    const std::vector<ir::SimClassDef>& classes);

namespace {

bool IsCrvArrayField(const ir::ClassFieldMeta& fm) noexcept {
  return fm.is_array || fm.hvl_kind == ir::HvlKind::kQueue || fm.hvl_kind == ir::HvlKind::kDynArray;
}

std::optional<ir::CArrayReduceOp> ClassifyConstraintReduceOp(std::string_view name) noexcept {
  static constexpr std::pair<std::string_view, ir::CArrayReduceOp> kOps[] = {
      {"sum", ir::CArrayReduceOp::kSum}, {"product", ir::CArrayReduceOp::kProduct},
      {"and", ir::CArrayReduceOp::kAnd}, {"or", ir::CArrayReduceOp::kOr},
      {"xor", ir::CArrayReduceOp::kXor},
  };
  for (const auto& [k, v] : kOps) {
    if (name == k)
      return v;
  }
  return std::nullopt;
}

void StripLocalPrefixesInPlace(lang::Expr& expr) {
  if (auto* id = std::get_if<lang::IdentExpr>(&expr.node); id != nullptr) {
    if (id->package_scope == "local") {
      if (id->name == "this" && id->scope_chain.empty()) {
        expr.node = lang::ThisExpr{};
      } else {
        id->package_scope.clear();
      }
    }
    return;
  }
  auto rec = [](lang::ExprPtr& p) {
    if (p)
      StripLocalPrefixesInPlace(*p);
  };
  auto rec_vec = [&](auto& v) {
    for (auto& el : v)
      rec(el);
  };
  std::visit(
      [&](auto& n) {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, lang::MemberExpr>)
          rec(n.base);
        else if constexpr (std::is_same_v<T, lang::IndexExpr>) {
          rec(n.base);
          rec(n.index);
        } else if constexpr (std::is_same_v<T, lang::SliceExpr>) {
          rec(n.base);
          rec(n.lhs);
          rec(n.rhs);
        } else if constexpr (std::is_same_v<T, lang::UnaryExpr>)
          rec(n.operand);
        else if constexpr (std::is_same_v<T, lang::BinaryExpr>) {
          rec(n.lhs);
          rec(n.rhs);
        } else if constexpr (std::is_same_v<T, lang::TernaryExpr>) {
          rec(n.cond);
          rec(n.then_expr);
          rec(n.else_expr);
        } else if constexpr (std::is_same_v<T, lang::ConcatExpr>)
          rec_vec(n.elements);
        else if constexpr (std::is_same_v<T, lang::ReplicateExpr>) {
          rec(n.count);
          rec_vec(n.elements);
        } else if constexpr (std::is_same_v<T, lang::CastExpr>) {
          rec(n.operand);
          rec(n.width_expr);
        } else if constexpr (std::is_same_v<T, lang::CallExpr>) {
          rec(n.callee);
          rec_vec(n.args);
          rec(n.array_with_expr);
        } else if constexpr (std::is_same_v<T, lang::InsideExpr>) {
          rec(n.value);
          for (auto& r : n.ranges) {
            rec(r.low);
            rec(r.high);
          }
        }
      },
      expr.node);
}

bool HasLocalRootExpr(const lang::Expr& expr) noexcept {
  const lang::Expr* cur = &expr;
  while (cur != nullptr) {
    if (const auto* id = std::get_if<lang::IdentExpr>(&cur->node); id != nullptr) {
      return id->package_scope == "local";
    }
    if (const auto* m = std::get_if<lang::MemberExpr>(&cur->node); m != nullptr) {
      cur = m->base.get();
    } else if (const auto* ix = std::get_if<lang::IndexExpr>(&cur->node); ix != nullptr) {
      cur = ix->base.get();
    } else if (const auto* sl = std::get_if<lang::SliceExpr>(&cur->node); sl != nullptr) {
      cur = sl->base.get();
    } else {
      break;
    }
  }
  return false;
}

}  // namespace

/// Deep-clones an expression with every `local::` scope prefix stripped so it lowers cleanly
/// in the caller's scope (supports identifiers, members, general index expressions, slices, calls).
Result<lang::Expr> CloneWithoutLocalPrefix(const lang::Expr& expr) {
  lang::ExprPtr copy = CloneAstExpr(&expr);
  if (copy == nullptr) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "unsupported expression under 'local::'", expr.loc));
  }
  if (const auto* orig_call = std::get_if<lang::CallExpr>(&expr.node);
      orig_call != nullptr && orig_call->has_array_with && orig_call->array_with_expr != nullptr) {
    if (auto* copy_call = std::get_if<lang::CallExpr>(&copy->node); copy_call != nullptr) {
      copy_call->has_array_with = true;
      copy_call->array_with_iter = orig_call->array_with_iter;
      copy_call->array_with_expr = CloneAstExpr(orig_call->array_with_expr.get());
    }
  }
  StripLocalPrefixesInPlace(*copy);
  return std::move(*copy);
}

bool ExprReferencesConstraintTarget(
    const lang::Expr& expr, const ir::SimClassDef* target_cls,
    const std::vector<ir::SimClassDef>& classes,
    const std::unordered_map<std::string, ir::RandFieldDecl>* adhoc_fields,
    const std::unordered_map<std::string, std::pair<uint32_t, bool>>& iter_vars) {
  auto check = [&](auto&& self, const lang::Expr* p) -> bool {
    if (p == nullptr) {
      return false;
    }
    return std::visit(
        [&](const auto& n) -> bool {
          using T = std::decay_t<decltype(n)>;
          if constexpr (std::is_same_v<T, lang::IdentExpr>) {
            if (n.package_scope == "local" || !n.package_scope.empty() || !n.scope_chain.empty()) {
              return false;
            }
            return iter_vars.contains(n.name) ||
                   (target_cls != nullptr && target_cls->field_index.contains(n.name)) ||
                   (adhoc_fields != nullptr && adhoc_fields->contains(n.name));
          } else if constexpr (std::is_same_v<T, lang::MemberExpr>) {
            return (!HasLocalRootExpr(*p) &&
                    ResolveCrvFieldChain(*p, target_cls, classes).has_value()) ||
                   self(self, n.base.get());
          } else if constexpr (std::is_same_v<T, lang::IndexExpr>) {
            return (n.base && !HasLocalRootExpr(*n.base) && self(self, n.base.get())) ||
                   self(self, n.index.get());
          } else if constexpr (std::is_same_v<T, lang::SliceExpr>) {
            return (n.base && !HasLocalRootExpr(*n.base) && self(self, n.base.get())) ||
                   self(self, n.lhs.get()) || self(self, n.rhs.get());
          } else if constexpr (std::is_same_v<T, lang::UnaryExpr>) {
            return self(self, n.operand.get());
          } else if constexpr (std::is_same_v<T, lang::BinaryExpr>) {
            return self(self, n.lhs.get()) || self(self, n.rhs.get());
          } else if constexpr (std::is_same_v<T, lang::TernaryExpr>) {
            return self(self, n.cond.get()) || self(self, n.then_expr.get()) ||
                   self(self, n.else_expr.get());
          } else if constexpr (std::is_same_v<T, lang::ConcatExpr>) {
            return std::ranges::any_of(
                n.elements, [&](const lang::ExprPtr& el) { return self(self, el.get()); });
          } else if constexpr (std::is_same_v<T, lang::ReplicateExpr>) {
            return self(self, n.count.get()) ||
                   std::ranges::any_of(
                       n.elements, [&](const lang::ExprPtr& el) { return self(self, el.get()); });
          } else if constexpr (std::is_same_v<T, lang::CastExpr>) {
            return self(self, n.operand.get()) || self(self, n.width_expr.get());
          } else if constexpr (std::is_same_v<T, lang::InsideExpr>) {
            return self(self, n.value.get()) ||
                   std::ranges::any_of(n.ranges, [&](const lang::InsideRange& r) {
                     return self(self, r.low.get()) || self(self, r.high.get());
                   });
          } else if constexpr (std::is_same_v<T, lang::CallExpr>) {
            if (n.callee != nullptr) {
              if (const auto* mem = std::get_if<lang::MemberExpr>(&n.callee->node);
                  mem != nullptr && mem->base != nullptr && !HasLocalRootExpr(*mem->base) &&
                  self(self, mem->base.get())) {
                return true;
              }
            }
            for (const lang::ExprPtr& a : n.args) {
              if (self(self, a.get())) {
                return true;
              }
            }
            return n.has_array_with && self(self, n.array_with_expr.get());
          } else {
            return false;
          }
        },
        p->node);
  };
  return check(check, &expr);
}

bool Lowerer::HasLocalScopeRoot(const lang::Expr& expr) const {
  return HasLocalRootExpr(expr);
}

std::pair<uint32_t, bool> InferCapturedIrExprWS(const ir::IrExpr& e, const ir::SimDesign& design,
                                                const LocalFrameBuilder* fb, ClassId cur_cls,
                                                uint32_t fallback_w) {
  auto recv_class = [&](auto&& self, const ir::IrExpr* p) -> ClassId {
    if (p == nullptr)
      return ClassId::Invalid();
    if (std::holds_alternative<ir::ThisIrExpr>(p->node))
      return cur_cls;
    if (const auto* lr = std::get_if<ir::LocalReadExpr>(&p->node);
        lr != nullptr && fb != nullptr && fb->slots != nullptr && lr->slot < fb->slots->size()) {
      return (*fb->slots)[lr->slot].class_id;
    }
    if (const auto* sr = std::get_if<ir::SignalReadExpr>(&p->node);
        sr != nullptr && sr->signal.IsValid() && sr->signal.Index() < design.signals.size()) {
      return design.signals[sr->signal.Index()].class_id;
    }
    if (const auto* of = std::get_if<ir::ObjFieldReadIrExpr>(&p->node); of != nullptr) {
      const ClassId bc = self(self, of->obj_expr.get());
      if (bc.IsValid() && bc.Index() < design.classes.size()) {
        const auto& cdef = design.classes[bc.Index()];
        if (const auto it = cdef.field_index.find(of->field_name); it != cdef.field_index.end()) {
          return cdef.fields[it->second].class_id;
        }
      }
    }
    return ClassId::Invalid();
  };
  return std::visit(
      [&](const auto& n) -> std::pair<uint32_t, bool> {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, ir::ConstExpr>) {
          return {std::max<uint32_t>(1u, n.value.Width()), n.value.IsSigned()};
        } else if constexpr (std::is_same_v<T, ir::LocalReadExpr>) {
          return {std::max<uint32_t>(1u, n.width), n.is_signed};
        } else if constexpr (std::is_same_v<T, ir::SignalReadExpr>) {
          const auto& s = design.signals[n.signal.Index()];
          return {std::max<uint32_t>(1u, s.width), s.is_signed};
        } else if constexpr (std::is_same_v<T, ir::ArrayReadExpr>) {
          const auto& a = design.arrays[n.array.Index()];
          return {std::max<uint32_t>(1u, a.elem_width), a.elem_signed};
        } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
          return {std::max<uint32_t>(1u, n.width), n.result_signed};
        } else if constexpr (std::is_same_v<T, ir::FuncCallIrExpr>) {
          const auto& sub = design.subprograms[n.subprogram_id];
          return {std::max<uint32_t>(1u, sub.return_width), sub.return_signed};
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::HvlMethodCallIrExpr>>) {
          if (n != nullptr) {
            if (const ClassId rc = recv_class(recv_class, n->receiver.get());
                rc.IsValid() && rc.Index() < design.classes.size()) {
              const auto& cdef = design.classes[rc.Index()];
              if (const auto mit = cdef.vtable.find(n->method); mit != cdef.vtable.end()) {
                const auto& sub = design.subprograms[mit->second];
                return {std::max<uint32_t>(1u, sub.return_width), sub.return_signed};
              }
            }
          }
          return {32u, true};
        } else if constexpr (std::is_same_v<T, ir::HvlIndexReadIrExpr>) {
          if (n.handle_sig.IsValid() && n.handle_sig.Index() < design.signals.size()) {
            const auto& s = design.signals[n.handle_sig.Index()];
            return {std::max<uint32_t>(1u, s.hvl_elem_width), s.hvl_elem_signed};
          }
          if (n.local_slot.has_value() && fb != nullptr && fb->slots != nullptr &&
              *n.local_slot < fb->slots->size()) {
            const auto& lm = (*fb->slots)[*n.local_slot];
            return {std::max<uint32_t>(1u, lm.hvl_elem_width), lm.hvl_elem_signed};
          }
          if (const auto* of = n.handle_expr
                                   ? std::get_if<ir::ObjFieldReadIrExpr>(&n.handle_expr->node)
                                   : nullptr;
              of != nullptr) {
            if (const ClassId rc = recv_class(recv_class, of->obj_expr.get());
                rc.IsValid() && rc.Index() < design.classes.size()) {
              const auto& cdef = design.classes[rc.Index()];
              if (const auto it = cdef.field_index.find(of->field_name);
                  it != cdef.field_index.end()) {
                return {std::max<uint32_t>(1u, cdef.fields[it->second].elem_width),
                        cdef.fields[it->second].elem_signed};
              }
            }
          }
          return {fallback_w > 0u ? fallback_w : 32u, false};
        } else if constexpr (std::is_same_v<T, ir::ObjFieldReadIrExpr>) {
          if (const ClassId rc = recv_class(recv_class, n.obj_expr.get());
              rc.IsValid() && rc.Index() < design.classes.size()) {
            const auto& cdef = design.classes[rc.Index()];
            if (const auto it = cdef.field_index.find(n.field_name); it != cdef.field_index.end()) {
              return {std::max<uint32_t>(1u, cdef.fields[it->second].width),
                      cdef.fields[it->second].is_signed};
            }
          }
          return {fallback_w > 0u ? fallback_w : 32u, true};
        } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
          return {n.target_width > 0u ? n.target_width : (fallback_w > 0u ? fallback_w : 32u),
                  n.target_signed.value_or(false)};
        } else {
          return {fallback_w > 0u ? fallback_w : 32u, true};
        }
      },
      e.node);
}

ir::ConstraintExprPtr TryLowerTargetFieldQuery(
    std::string_view fn, const lang::Expr& arg, const ir::SimClassDef* target_cls,
    const std::vector<ir::SimClassDef>& classes,
    const std::unordered_map<std::string, ir::RandFieldDecl>* adhoc_fields, int64_t dim,
    SourceLoc loc) {
  auto mk = [&](ir::ConstraintExprVariant v) {
    return std::make_shared<ir::ConstraintExpr>(
        ir::ConstraintExpr{.node = std::move(v), .loc = loc});
  };
  auto mk_i32 = [&](int64_t v) { return mk(ir::CConstExpr{Logic4::FromI64(32u, v, true)}); };
  auto packed_q = [&](int64_t w) {
    return mk_i32((fn == "$size")                    ? w
                  : (fn == "$left" || fn == "$high") ? (w - 1)
                  : (fn == "$increment")             ? 1
                                                     : 0);
  };
  if (const auto chain = ResolveCrvFieldChain(arg, target_cls, classes); chain.has_value()) {
    const ir::ClassFieldMeta& fm = *chain->leaf;
    const bool is_arr = IsCrvArrayField(fm);
    if (fn == "$bits") {
      if (!is_arr)
        return mk_i32(std::max<uint32_t>(1u, fm.width));
      const uint32_t ew = std::max<uint32_t>(1u, fm.elem_width);
      if (!fm.is_dynamic_array && fm.hvl_kind != ir::HvlKind::kQueue && fm.fixed_array_size > 0u) {
        return mk_i32(static_cast<int64_t>(fm.fixed_array_size) * ew);
      }
      return mk(ir::CBinaryExpr{ir::CBinaryOp::kMul, mk(ir::CArraySizeExpr{chain->dotted_name}),
                                mk_i32(ew)});
    }
    if (is_arr) {
      const bool is_dyn = fm.is_dynamic_array || fm.hvl_kind == ir::HvlKind::kQueue;
      const uint32_t ew = std::max<uint32_t>(1u, fm.elem_width);
      if (fn == "$unpacked_dimensions")
        return mk_i32(1);
      if (fn == "$dimensions")
        return mk_i32(ew > 1u ? 2 : 1);
      if (dim == 1) {
        if (fn == "$size")
          return mk(ir::CArraySizeExpr{chain->dotted_name});
        if (fn == "$left" || fn == "$low")
          return mk_i32(0);
        if (fn == "$increment")
          return mk_i32(-1);
        if (fn == "$right" || fn == "$high") {
          return is_dyn ? mk(ir::CBinaryExpr{ir::CBinaryOp::kSub,
                                             mk(ir::CArraySizeExpr{chain->dotted_name}), mk_i32(1)})
                        : mk_i32(static_cast<int64_t>(fm.fixed_array_size) - 1);
        }
      } else if (dim == 2 && ew > 1u) {
        return packed_q(static_cast<int64_t>(ew));
      }
      return nullptr;
    }
    const int64_t w = static_cast<int64_t>(std::max<uint32_t>(1u, fm.width));
    if (fn == "$unpacked_dimensions")
      return mk_i32(0);
    if (fn == "$dimensions")
      return mk_i32(w > 1 ? 1 : 0);
    return (dim == 1 && w > 1) ? packed_q(w) : nullptr;
  }
  if (adhoc_fields != nullptr) {
    if (const auto* aid = std::get_if<lang::IdentExpr>(&arg.node);
        aid != nullptr && aid->package_scope.empty() && aid->scope_chain.empty()) {
      if (const auto ait = adhoc_fields->find(aid->name);
          ait != adhoc_fields->end() && ait->second.is_array) {
        const ir::RandFieldDecl& af = ait->second;
        const uint32_t ew = std::max<uint32_t>(1u, af.elem_width);
        const bool is_fixed = (!af.is_dynamic_array && af.fixed_array_size > 0u);
        const int64_t lo = is_fixed ? af.fixed_array_lo : 0;
        const int64_t hi = is_fixed ? (lo + static_cast<int64_t>(af.fixed_array_size) - 1) : -1;
        if (fn == "$bits") {
          return is_fixed ? mk_i32(static_cast<int64_t>(af.fixed_array_size) * ew)
                          : mk(ir::CBinaryExpr{ir::CBinaryOp::kMul, mk(ir::CArraySizeExpr{af.name}),
                                               mk_i32(ew)});
        }
        if (fn == "$unpacked_dimensions")
          return mk_i32(1);
        if (fn == "$dimensions")
          return mk_i32(ew > 1u ? 2 : 1);
        if (dim == 1) {
          if (fn == "$size")
            return is_fixed ? mk_i32(af.fixed_array_size) : mk(ir::CArraySizeExpr{af.name});
          if (fn == "$low")
            return mk_i32(lo);
          if (fn == "$left")
            return mk_i32(is_fixed ? (af.fixed_array_descending ? hi : lo) : 0);
          if (fn == "$high")
            return is_fixed ? mk_i32(hi)
                            : mk(ir::CBinaryExpr{ir::CBinaryOp::kSub,
                                                 mk(ir::CArraySizeExpr{af.name}), mk_i32(1)});
          if (fn == "$right")
            return is_fixed ? mk_i32(af.fixed_array_descending ? lo : hi)
                            : mk(ir::CBinaryExpr{ir::CBinaryOp::kSub,
                                                 mk(ir::CArraySizeExpr{af.name}), mk_i32(1)});
          if (fn == "$increment")
            return mk_i32(is_fixed && af.fixed_array_descending ? 1 : -1);
        } else if (dim == 2 && ew > 1u) {
          return packed_q(static_cast<int64_t>(ew));
        }
      }
    }
  }
  return nullptr;
}

Result<ir::ConstraintExprPtr> Lowerer::LowerLocalScopeConstraintExpr(
    const lang::Expr& expr, std::optional<size_t> sidx, LocalFrameBuilder* fb,
    const std::string& pkg_ctx, std::vector<std::pair<std::string, ir::IrExprPtr>>& captures) {
  SVPP_ASSIGN_OR_RETURN(lang::Expr stripped, CloneWithoutLocalPrefix(expr));
  SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr lowered_outer,
                        LowerExpr(stripped, sidx, fb, nullptr, pkg_ctx));
  if (const auto* ce = std::get_if<ir::ConstExpr>(&lowered_outer->node); ce != nullptr) {
    return std::make_shared<ir::ConstraintExpr>(
        ir::ConstraintExpr{.node = ir::CConstExpr{.value = ce->value}, .loc = expr.loc});
  }
  const uint32_t fw = InferAstExprWidth(stripped, sidx.value_or(scopes_.size()), fb);
  const auto [w, is_s] = InferCapturedIrExprWS(*lowered_outer, design_, fb, current_class_, fw);
  std::string hint = "local";
  if (const auto* id = std::get_if<lang::IdentExpr>(&stripped.node); id != nullptr) {
    hint = id->name;
  } else if (const auto* mem = std::get_if<lang::MemberExpr>(&stripped.node); mem != nullptr) {
    hint = mem->member;
  }
  const std::string cap_key = fmt::format("__local_{}_{}", captures.size(), hint);
  captures.emplace_back(cap_key, std::move(lowered_outer));
  return std::make_shared<ir::ConstraintExpr>(ir::ConstraintExpr{
      .node = ir::CVarRefExpr{.name = cap_key, .width = w, .is_signed = is_s},
      .loc = expr.loc,
  });
}

std::optional<Result<ir::IrStmtPtr>> Lowerer::TryLowerCrvModeStmt(const lang::CallExpr& call,
                                                                  std::optional<size_t> sidx,
                                                                  LocalFrameBuilder* fb,
                                                                  const std::string& pkg_ctx,
                                                                  SourceLoc loc) {
  if (call.args.empty()) {
    return std::nullopt;
  }
  // Bare `rand_mode(v)` / `constraint_mode(v)` / `srandom(seed)` / `set_randstate(s)` on `this`.
  if (const auto* cid = std::get_if<lang::IdentExpr>(&call.callee->node);
      cid != nullptr && cid->package_scope.empty() && cid->scope_chain.empty() &&
      current_class_.IsValid()) {
    if (cid->name == "rand_mode" || cid->name == "constraint_mode") {
      auto val = LowerExpr(*call.args[0], sidx, fb, nullptr, pkg_ctx);
      if (!val.has_value()) {
        return std::unexpected(std::move(val).error());
      }
      ir::CrvModeIrStmt ms{
          .is_constraint_mode = (cid->name == "constraint_mode"),
          .obj_expr = std::make_unique<ir::IrExpr>(
              ir::IrExpr{.node = ir::ThisIrExpr{}, .loc = call.callee->loc}),
          .target_name = {},
          .value_expr = std::move(*val),
      };
      return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(ms), .loc = loc});
    }
    if (cid->name == "srandom" || cid->name == "set_randstate") {
      ir::HvlMethodCallIrStmt mc;
      mc.receiver = std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::ThisIrExpr{}, .loc = call.callee->loc});
      mc.method = cid->name;
      if (auto st = LowerHvlCallArgs(call.args, sidx, fb, pkg_ctx, nullptr, false, loc, mc.args,
                                     mc.arg_lvals);
          !st.has_value()) {
        return std::unexpected(std::move(st).error());
      }
      return std::make_unique<ir::IrStmt>(
          ir::IrStmt{.node = std::make_unique<ir::HvlMethodCallIrStmt>(std::move(mc)), .loc = loc});
    }
  }
  const auto* mem = std::get_if<lang::MemberExpr>(&call.callee->node);
  if (mem == nullptr || (mem->member != "rand_mode" && mem->member != "constraint_mode")) {
    return std::nullopt;
  }
  lang::CallExpr probe_call;
  probe_call.callee = CloneAstExpr(call.callee.get());
  auto query_res = TryLowerCrvModeExpr(probe_call, sidx, fb, pkg_ctx, loc);
  if (!query_res.has_value()) {
    return std::nullopt;
  }
  if (!query_res->has_value()) {
    return std::unexpected(std::move(*query_res).error());
  }
  auto val = LowerExpr(*call.args[0], sidx, fb, nullptr, pkg_ctx);
  if (!val.has_value()) {
    return std::unexpected(std::move(val).error());
  }
  auto& mq = std::get<ir::CrvModeIrExpr>((**query_res)->node);
  ir::CrvModeIrStmt ms{
      .is_constraint_mode = mq.is_constraint_mode,
      .obj_expr = std::move(mq.obj_expr),
      .target_name = std::move(mq.target_name),
      .value_expr = std::move(*val),
  };
  return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(ms), .loc = loc});
}

std::optional<Result<ir::IrExprPtr>> Lowerer::TryLowerCrvModeExpr(const lang::CallExpr& call,
                                                                  std::optional<size_t> sidx,
                                                                  LocalFrameBuilder* fb,
                                                                  const std::string& pkg_ctx,
                                                                  SourceLoc loc) {
  if (!call.args.empty()) {
    return std::nullopt;
  }
  const auto* mem = std::get_if<lang::MemberExpr>(&call.callee->node);
  if (mem == nullptr || (mem->member != "rand_mode" && mem->member != "constraint_mode")) {
    return std::nullopt;
  }
  const bool is_cm = (mem->member == "constraint_mode");
  ir::CrvModeIrExpr mq;
  mq.is_constraint_mode = is_cm;

  const lang::Expr* obj_ast = mem->base.get();
  if (const auto* inner = std::get_if<lang::MemberExpr>(&mem->base->node); inner != nullptr) {
    obj_ast = inner->base.get();
    mq.target_name = inner->member;
  } else if (const auto* bid = std::get_if<lang::IdentExpr>(&mem->base->node);
             bid != nullptr && current_class_.IsValid()) {
    const bool is_other_obj = (InferClassDefOfExpr(*mem->base, sidx, fb) != nullptr);
    const bool is_this_field =
        design_.classes[current_class_.Index()].field_index.contains(bid->name);
    if (!is_other_obj && (is_cm || is_this_field)) {
      mq.obj_expr =
          std::make_unique<ir::IrExpr>(ir::IrExpr{.node = ir::ThisIrExpr{}, .loc = mem->base->loc});
      mq.target_name = bid->name;
      return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(mq), .loc = loc});
    }
  }
  auto obj = LowerExpr(*obj_ast, sidx, fb, nullptr, pkg_ctx);
  if (!obj.has_value()) {
    return std::unexpected(std::move(obj).error());
  }
  mq.obj_expr = std::move(*obj);
  return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(mq), .loc = loc});
}

std::optional<Result<ir::ConstraintExprPtr>> Lowerer::TryLowerConstraintReduceIterExpr(
    const lang::Expr& expr,
    const std::unordered_map<std::string, std::pair<uint32_t, bool>>& iter_vars) const {
  (void)iter_vars;
  if (reduce_ctx_stack_.empty()) {
    return std::nullopt;
  }
  auto make_node = [&](ir::ConstraintExprVariant v) -> ir::ConstraintExprPtr {
    return std::make_shared<ir::ConstraintExpr>(
        ir::ConstraintExpr{.node = std::move(v), .loc = expr.loc});
  };
  // Handle `item.index()` call expression.
  if (const auto* call = std::get_if<lang::CallExpr>(&expr.node); call != nullptr) {
    if (const auto* mem = std::get_if<lang::MemberExpr>(&call->callee->node);
        mem != nullptr && mem->member == "index" && call->args.empty()) {
      if (const auto* id = std::get_if<lang::IdentExpr>(&mem->base->node);
          id != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
        for (const auto& ctx : std::views::reverse(reduce_ctx_stack_)) {
          if (id->name == ctx.iter_name) {
            return make_node(
                ir::CVarRefExpr{.name = ctx.index_var, .width = 32u, .is_signed = true});
          }
        }
      }
    }
    return std::nullopt;
  }
  // Handle `item` identifier for scalar array reductions.
  if (const auto* id = std::get_if<lang::IdentExpr>(&expr.node);
      id != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
    for (const auto& ctx : std::views::reverse(reduce_ctx_stack_)) {
      if (id->name == ctx.iter_name && !ctx.elem_class_id.IsValid()) {
        auto idx_ref =
            make_node(ir::CVarRefExpr{.name = ctx.index_var, .width = 32u, .is_signed = true});
        return make_node(ir::CArrayIndexExpr{.array_name = ctx.array_name,
                                             .index = std::move(idx_ref),
                                             .elem_width = ctx.elem_width,
                                             .elem_signed = ctx.elem_signed,
                                             .field_suffix = {}});
      }
    }
    return std::nullopt;
  }
  // Handle `item.index` or `item.field[.sub...]` for object-array reductions.
  if (const auto* mem = std::get_if<lang::MemberExpr>(&expr.node); mem != nullptr) {
    std::vector<std::string> segs;
    const lang::Expr* cur = &expr;
    const lang::IdentExpr* root_id = nullptr;
    for (size_t d = 0; d < 32u && cur != nullptr; ++d) {
      if (const auto* m = std::get_if<lang::MemberExpr>(&cur->node); m != nullptr) {
        segs.push_back(m->member);
        cur = m->base.get();
      } else if (const auto* id = std::get_if<lang::IdentExpr>(&cur->node);
                 id != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
        root_id = id;
        break;
      } else {
        break;
      }
    }
    if (root_id == nullptr || segs.empty()) {
      return std::nullopt;
    }
    std::ranges::reverse(segs);
    for (const auto& ctx : std::views::reverse(reduce_ctx_stack_)) {
      if (root_id->name != ctx.iter_name) {
        continue;
      }
      if (segs.size() == 1u && segs[0] == "index") {
        return make_node(ir::CVarRefExpr{.name = ctx.index_var, .width = 32u, .is_signed = true});
      }
      if (ctx.elem_class_id.IsValid() && ctx.elem_class_id.Index() < design_.classes.size()) {
        if (auto walked = WalkClassFieldSegs(&design_.classes[ctx.elem_class_id.Index()], segs,
                                             design_.classes);
            walked.has_value()) {
          auto idx_ref =
              make_node(ir::CVarRefExpr{.name = ctx.index_var, .width = 32u, .is_signed = true});
          return make_node(ir::CArrayIndexExpr{.array_name = ctx.array_name,
                                               .index = std::move(idx_ref),
                                               .elem_width = walked->leaf->width,
                                               .elem_signed = walked->leaf->is_signed,
                                               .field_suffix = std::move(walked->dotted_name)});
        }
      }
    }
  }
  return std::nullopt;
}

std::optional<Result<ir::ConstraintExprPtr>> Lowerer::TryLowerConstraintArrayReduce(
    const lang::Expr& base_expr, std::string_view method_name, const lang::CallExpr* call,
    const ir::SimClassDef* target_cls,
    const std::unordered_map<std::string, ir::RandFieldDecl>* adhoc_fields,
    std::optional<size_t> sidx, LocalFrameBuilder* fb, const std::string& pkg_ctx,
    const std::unordered_map<std::string, std::pair<uint32_t, bool>>& iter_vars,
    std::vector<std::pair<std::string, ir::IrExprPtr>>& captures, SourceLoc loc) {
  const auto op_opt = ClassifyConstraintReduceOp(method_name);
  if (!op_opt.has_value()) {
    return std::nullopt;
  }
  if (call != nullptr && !call->args.empty()) {
    return std::nullopt;
  }

  std::string arr_name;
  uint32_t elem_w = 32u;
  bool elem_s = false;
  ClassId elem_cid = ClassId::Invalid();
  bool matched = false;

  if (const auto chain = ResolveCrvFieldChain(base_expr, target_cls, design_.classes);
      chain.has_value() && IsCrvArrayField(*chain->leaf)) {
    arr_name = chain->dotted_name;
    elem_w = std::max<uint32_t>(1u, chain->leaf->elem_width);
    elem_s = chain->leaf->elem_signed;
    elem_cid = chain->leaf->class_id;
    matched = true;
  } else if (adhoc_fields != nullptr) {
    if (const auto* aid = std::get_if<lang::IdentExpr>(&base_expr.node); aid != nullptr) {
      if (const auto ait = adhoc_fields->find(aid->name);
          ait != adhoc_fields->end() && ait->second.is_array) {
        arr_name = ait->second.name;
        elem_w = std::max<uint32_t>(1u, ait->second.elem_width);
        elem_s = ait->second.elem_signed;
        matched = true;
      }
    }
  }
  if (!matched) {
    return std::nullopt;
  }

  ir::CArrayReduceExpr red;
  red.array_name = arr_name;
  red.op = *op_opt;
  red.elem_width = elem_w;
  red.elem_signed = elem_s;
  red.is_obj_array = elem_cid.IsValid();

  if (call != nullptr && call->has_array_with && call->array_with_expr != nullptr) {
    red.item_var = call->array_with_iter.empty() ? "item" : std::string(call->array_with_iter);
    red.index_var = fmt::format("__red_idx_{}", reduce_ctx_stack_.size());
    reduce_ctx_stack_.push_back(ConstraintReduceCtx{
        .iter_name = red.item_var,
        .index_var = red.index_var,
        .array_name = arr_name,
        .elem_width = elem_w,
        .elem_signed = elem_s,
        .elem_class_id = elem_cid,
    });
    auto nested_iters = iter_vars;
    nested_iters.insert_or_assign(red.index_var, std::make_pair(32u, true));
    auto with_res = LowerConstraintExpr(*call->array_with_expr, target_cls, adhoc_fields, sidx, fb,
                                        pkg_ctx, nested_iters, captures);
    reduce_ctx_stack_.pop_back();
    if (!with_res.has_value()) {
      return std::unexpected(std::move(with_res).error());
    }
    red.with_expr = std::move(*with_res);
  }
  return std::make_shared<ir::ConstraintExpr>(
      ir::ConstraintExpr{.node = std::move(red), .loc = loc});
}

Result<ir::CCastExpr> Lowerer::ResolveCrvCastExpr(const lang::CastExpr& cast,
                                                  ir::ConstraintExprPtr op,
                                                  std::optional<size_t> sidx, size_t eval_sidx,
                                                  const LocalFrameBuilder* fb,
                                                  SourceLoc loc) const {
  ir::CCastExpr cc{.operand = std::move(op)};
  static constexpr std::pair<std::string_view, std::pair<uint32_t, bool>> kCasts[] = {
      {"signed", {0u, true}},   {"unsigned", {0u, false}}, {"int", {32u, true}},
      {"integer", {32u, true}}, {"byte", {8u, true}},      {"shortint", {16u, true}},
      {"longint", {64u, true}}, {"bit", {1u, false}},      {"logic", {1u, false}},
      {"reg", {1u, false}},     {"time", {64u, false}},
  };
  bool matched = false;
  for (const auto& [name, ws] : kCasts) {
    if (cast.target_type == name) {
      cc.target_width = ws.first;
      cc.target_signed = ws.second;
      matched = true;
      break;
    }
  }
  if (!matched && cast.target_data_type) {
    const auto rt = ResolveAstTypeQuick(*cast.target_data_type, sidx);
    cc.target_width = std::max<uint32_t>(1u, rt.width);
    cc.target_signed = rt.is_signed;
  } else if (!matched && cast.width_expr) {
    const auto lv = EvalStaticLogic(*cast.width_expr, eval_sidx, fb);
    if (!lv.has_value() || !lv->IsKnown()) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration, "cast width must be a known constant", loc));
    }
    const int64_t wv = static_cast<int64_t>(lv->Resize(64u, lv->IsSigned()).ToU64().value_or(0u));
    if (wv <= 0 || wv > 4096) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration, "cast width out of supported range (1..4096)", loc));
    }
    cc.target_width = static_cast<uint32_t>(wv);
  } else if (!matched && !cast.target_type.empty()) {
    lang::DataType named_dt;
    named_dt.kind = lang::BaseTypeKind::kNamed;
    const std::string_view tt = cast.target_type;
    if (const size_t sep = tt.rfind("::"); sep != std::string_view::npos) {
      named_dt.package_name = lang::CompactString(tt.substr(0u, sep));
      named_dt.type_name = lang::CompactString(tt.substr(sep + 2u));
    } else {
      named_dt.package_name = lang::CompactString(cast.package_scope);
      named_dt.type_name = lang::CompactString(tt);
    }
    const auto rt = ResolveAstTypeQuick(named_dt, sidx);
    if (rt.kind != lang::BaseTypeKind::kNamed && rt.width > 0u) {
      if (rt.width > 4096u) {
        return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                           "cast width out of supported range (1..4096)", loc));
      }
      cc.target_width = rt.width;
      cc.target_signed = rt.is_signed;
    }
  }
  return cc;
}

}  // namespace svpp::frontend::detail
