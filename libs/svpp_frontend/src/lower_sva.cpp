/// @file lower_sva.cpp
/// @brief SVA sequence event normalization, untyped checker port inference,
///        and sampled-value function clock resolution.

#include <fmt/format.h>

#include <algorithm>
#include <unordered_set>

#include "lower_sva_internal.hpp"

namespace svpp::frontend::detail {

namespace {

std::string FormatLogic4SvLiteral(const Logic4& lv) {
  const uint32_t w = lv.Width();
  std::string out = std::to_string(w);
  out.append(lv.IsSigned() ? "'s" : "'");
  if (lv.IsKnown()) {
    const uint32_t nibbles = (w + 3u) / 4u;
    out.push_back('h');
    out.reserve(out.size() + nibbles);
    for (uint32_t n = nibbles; n > 0u; --n) {
      const uint32_t base = (n - 1u) * 4u;
      uint32_t v = 0u;
      for (uint32_t k = 0u; k < 4u && base + k < w; ++k) {
        if (lv.Bit(base + k) == Bit4::kOne) {
          v |= (1u << k);
        }
      }
      out.push_back(static_cast<char>(v < 10u ? ('0' + v) : ('a' + (v - 10u))));
    }
    return out;
  }
  out.push_back('b');
  out.reserve(out.size() + w);
  for (uint32_t i = w; i > 0u; --i) {
    const Bit4 b = lv.Bit(i - 1u);
    out.push_back(b == Bit4::kZero ? '0' : (b == Bit4::kOne ? '1' : (b == Bit4::kX ? 'x' : 'z')));
  }
  return out;
}

lang::ExprPtr FormatConstValueExpr(const lang::ConstValue& cv, SourceLoc loc) {
  if (const auto* lv = std::get_if<Logic4>(&cv); lv != nullptr && lv->Width() > 0u) {
    return std::make_unique<lang::Expr>(
        lang::Expr{.node = lang::IntLiteralExpr{.raw = FormatLogic4SvLiteral(*lv)}, .loc = loc});
  }
  if (const auto* rv = std::get_if<double>(&cv); rv != nullptr) {
    return std::make_unique<lang::Expr>(
        lang::Expr{.node = lang::RealLiteralExpr{.value = *rv}, .loc = loc});
  }
  if (const auto* sv = std::get_if<std::string>(&cv); sv != nullptr) {
    return std::make_unique<lang::Expr>(
        lang::Expr{.node = lang::StringLiteralExpr{.value = *sv}, .loc = loc});
  }
  return nullptr;
}

std::optional<std::string> FindGenPrefixedKey(const ScopeContext& ctx,
                                              const lang::GenerateContext* gctx,
                                              std::string_view name) {
  if (gctx == nullptr || gctx->prefix.empty()) {
    return std::nullopt;
  }
  std::string_view pfx = gctx->prefix;
  while (!pfx.empty()) {
    std::string qualified;
    qualified.reserve(pfx.size() + 1u + name.size());
    qualified.append(pfx);
    qualified.push_back('.');
    qualified.append(name);
    if (ctx.HasDirectBinding(qualified) || ctx.child_scopes.contains(qualified)) {
      return qualified;
    }
    const size_t dot = pfx.rfind('.');
    if (dot == std::string_view::npos) {
      break;
    }
    pfx = pfx.substr(0, dot);
  }
  return std::nullopt;
}

}  // namespace

// §9.4.2.4. The SDK checks bare names in process sensitivity lists as nets
// before lowering. Express a declared sequence reference as its equivalent
// zero-argument call, leaving unknown names for the normal net diagnostics.
void NormalizeSequenceEventsInItems(std::vector<lang::ModuleItem>& items,
                                    const std::unordered_set<std::string_view>& outer_seqs) {
  std::unordered_set<std::string_view> sequences = outer_seqs;
  for (const auto& item : items) {
    if (const auto* vd = std::get_if<lang::VarDecl>(&item.node); vd != nullptr) {
      sequences.erase(vd->name);
    } else if (const auto* seq = std::get_if<lang::SvaNamedDecl>(&item.node); seq != nullptr) {
      if (seq->is_sequence) {
        sequences.insert(seq->name);
      } else {
        sequences.erase(seq->name);
      }
    }
  }
  for (auto& item : items) {
    if (auto* gfor = std::get_if<lang::GenerateForDecl>(&item.node); gfor != nullptr) {
      NormalizeSequenceEventsInItems(gfor->body_items, sequences);
      continue;
    }
    if (auto* gif = std::get_if<lang::GenerateIfDecl>(&item.node); gif != nullptr) {
      NormalizeSequenceEventsInItems(gif->then_items, sequences);
      NormalizeSequenceEventsInItems(gif->else_items, sequences);
      continue;
    }
    if (sequences.empty()) {
      continue;
    }
    auto* proc = std::get_if<lang::ProcessDecl>(&item.node);
    if (proc == nullptr || proc->body == nullptr) {
      continue;
    }
    auto* ctrl = std::get_if<lang::EventCtrlStmt>(&proc->body->node);
    if (ctrl == nullptr || ctrl->control.terms.size() != 1u) {
      continue;
    }
    auto& term = ctrl->control.terms[0];
    if (term.edge != lang::EdgeKind::kLevel || term.expr == nullptr) {
      continue;
    }
    const auto* id = std::get_if<lang::IdentExpr>(&term.expr->node);
    if (id != nullptr && id->package_scope.empty() && sequences.contains(id->name)) {
      const auto loc = term.expr->loc;
      lang::CallExpr call;
      call.callee = std::move(term.expr);
      term.expr = std::make_unique<lang::Expr>(lang::Expr{.node = std::move(call), .loc = loc});
    }
  }
}

void NormalizeSequenceEvents(lang::CompilationUnit& unit) {
  const std::unordered_set<std::string_view> empty_seqs;
  for (auto& module : unit.modules) {
    NormalizeSequenceEventsInItems(module.items, empty_seqs);
  }
}

std::optional<std::string> Lowerer::TryFormatGenBlockPrefix(const lang::Expr& expr,
                                                            size_t sidx) const {
  if (const auto* id = std::get_if<lang::IdentExpr>(&expr.node);
      id != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
    return id->name;
  }
  if (const auto* ix = std::get_if<lang::IndexExpr>(&expr.node);
      ix != nullptr && ix->base != nullptr && ix->index != nullptr) {
    auto base = TryFormatGenBlockPrefix(*ix->base, sidx);
    auto idx = EvalStaticI64(*ix->index, sidx);
    if (base.has_value() && idx.has_value()) {
      return fmt::format("{}[{}]", *base, *idx);
    }
    return std::nullopt;
  }
  if (const auto* mem = std::get_if<lang::MemberExpr>(&expr.node);
      mem != nullptr && mem->base != nullptr) {
    auto base = TryFormatGenBlockPrefix(*mem->base, sidx);
    if (base.has_value()) {
      return fmt::format("{}.{}", *base, mem->member);
    }
    return std::nullopt;
  }
  return std::nullopt;
}

Lowerer::ResolvedSvaNamedDecl Lowerer::ResolveSvaNamedDecl(
    size_t sidx, std::string_view name, bool expect_sequence,
    const std::unordered_map<std::string, const lang::SvaNamedDecl*>& fallback_named_decls,
    std::string_view explicit_gen_prefix) const {
  if (sidx < scopes_.size() && scopes_[sidx].elab != nullptr) {
    const auto& decls = scopes_[sidx].elab->SvaDecls();
    const auto& gctxs = scopes_[sidx].elab->SvaDeclGenCtxs();
    auto find_at_prefix = [&](std::string_view pfx) -> ResolvedSvaNamedDecl {
      for (size_t i = decls.size(); i-- > 0u;) {
        const lang::SvaNamedDecl* nd = decls[i];
        if (nd == nullptr || nd->is_sequence != expect_sequence || nd->name != name) {
          continue;
        }
        const lang::GenerateContext* dgctx = (i < gctxs.size()) ? gctxs[i].get() : nullptr;
        const std::string_view dpfx =
            (dgctx != nullptr) ? std::string_view(dgctx->prefix) : std::string_view{};
        if (dpfx == pfx) {
          return ResolvedSvaNamedDecl{.decl = nd, .gen_ctx = dgctx};
        }
      }
      return {};
    };

    const lang::GenerateContext* active_gctx = ActiveGenCtxForScope(sidx);
    const std::string_view cur_pfx =
        (active_gctx != nullptr) ? std::string_view(active_gctx->prefix) : std::string_view{};

    if (!explicit_gen_prefix.empty()) {
      if (!cur_pfx.empty()) {
        std::string_view walk = cur_pfx;
        while (!walk.empty()) {
          const std::string rel = fmt::format("{}.{}", walk, explicit_gen_prefix);
          if (auto hit = find_at_prefix(rel); hit.decl != nullptr) {
            return hit;
          }
          const size_t dot = walk.rfind('.');
          if (dot == std::string_view::npos) {
            break;
          }
          walk = walk.substr(0, dot);
        }
      }
      return find_at_prefix(explicit_gen_prefix);
    }

    if (!cur_pfx.empty()) {
      std::string_view walk = cur_pfx;
      while (!walk.empty()) {
        if (auto hit = find_at_prefix(walk); hit.decl != nullptr) {
          return hit;
        }
        const size_t dot = walk.rfind('.');
        if (dot == std::string_view::npos) {
          break;
        }
        walk = walk.substr(0, dot);
      }
    }
    if (auto hit = find_at_prefix({}); hit.decl != nullptr) {
      return hit;
    }
  }
  if (explicit_gen_prefix.empty()) {
    if (const auto it = fallback_named_decls.find(std::string(name));
        it != fallback_named_decls.end() && it->second != nullptr &&
        it->second->is_sequence == expect_sequence) {
      return ResolvedSvaNamedDecl{.decl = it->second, .gen_ctx = nullptr};
    }
  }
  return {};
}

Lowerer::ResolvedSvaNamedDecl Lowerer::ResolveSvaNamedDeclExpr(
    const lang::Expr& expr, size_t sidx, bool expect_sequence,
    const std::unordered_map<std::string, const lang::SvaNamedDecl*>& fallback_named_decls,
    const std::unordered_map<std::string, const lang::Expr*>& arg_subst,
    const decltype(lang::CallExpr::args)*& out_call_args) const {
  out_call_args = nullptr;
  const lang::Expr* callee = &expr;
  const decltype(lang::CallExpr::args)* candidate_args = nullptr;
  if (const auto* call = std::get_if<lang::CallExpr>(&expr.node);
      call != nullptr && call->callee != nullptr) {
    callee = call->callee.get();
    candidate_args = &call->args;
  }
  if (const auto* id = std::get_if<lang::IdentExpr>(&callee->node);
      id != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
    if (candidate_args == nullptr && arg_subst.contains(id->name)) {
      return {};
    }
    ResolvedSvaNamedDecl resolved =
        ResolveSvaNamedDecl(sidx, id->name, expect_sequence, fallback_named_decls);
    if (resolved.decl != nullptr) {
      out_call_args = candidate_args;
    }
    return resolved;
  }
  if (const auto* mem = std::get_if<lang::MemberExpr>(&callee->node);
      mem != nullptr && mem->base != nullptr) {
    const lang::Expr* base_expr = mem->base.get();
    lang::ExprPtr subst_base;
    if (!arg_subst.empty()) {
      subst_base = CloneAndSubstExpr(*base_expr, arg_subst);
      if (subst_base != nullptr) {
        base_expr = subst_base.get();
      }
    }
    if (const auto gen_pfx = TryFormatGenBlockPrefix(*base_expr, sidx); gen_pfx.has_value()) {
      ResolvedSvaNamedDecl resolved =
          ResolveSvaNamedDecl(sidx, mem->member, expect_sequence, fallback_named_decls, *gen_pfx);
      if (resolved.decl != nullptr) {
        out_call_args = candidate_args;
      }
      return resolved;
    }
  }
  return {};
}

lang::ExprPtr Lowerer::BuildRootedScopeMember(size_t target_sidx, std::string_view member_key,
                                              SourceLoc loc) const {
  if (target_sidx >= scopes_.size() || scopes_[target_sidx].elab == nullptr) {
    return nullptr;
  }
  std::vector<std::string_view> chain;
  std::optional<size_t> cur = target_sidx;
  for (uint32_t guard = 0u; guard < 128u && cur.has_value(); ++guard) {
    const ScopeContext& sc = scopes_[*cur];
    if (sc.elab == nullptr) {
      return nullptr;
    }
    chain.push_back(sc.elab->inst_name);
    cur = sc.parent_ctx_idx;
  }
  std::ranges::reverse(chain);
  lang::ExprPtr base = std::make_unique<lang::Expr>(
      lang::Expr{.node = lang::IdentExpr{.name = "$root"}, .loc = loc});
  for (std::string_view seg : chain) {
    base = std::make_unique<lang::Expr>(lang::Expr{
        .node = lang::MemberExpr{.base = std::move(base), .member = std::string(seg)},
        .loc = loc,
    });
  }
  while (true) {
    const size_t dot = member_key.find('.');
    if (dot == std::string_view::npos) {
      break;
    }
    base = std::make_unique<lang::Expr>(lang::Expr{
        .node = lang::MemberExpr{.base = std::move(base),
                                 .member = std::string(member_key.substr(0u, dot))},
        .loc = loc,
    });
    member_key.remove_prefix(dot + 1u);
  }
  return std::make_unique<lang::Expr>(lang::Expr{
      .node = lang::MemberExpr{.base = std::move(base), .member = std::string(member_key)},
      .loc = loc,
  });
}

lang::ExprPtr Lowerer::RewriteSvaExprForCallee(
    const lang::Expr& expr, size_t caller_sidx, const lang::GenerateContext* caller_gctx,
    size_t callee_sidx, const lang::GenerateContext* callee_gctx, const LocalFrameBuilder* fb,
    const std::unordered_map<std::string, const lang::Expr*>& subst, bool in_substituted,
    bool force_root, uint32_t depth) const {
  if (depth > 32u) {
    return nullptr;
  }
  auto rec = [&](const lang::Expr& sub) {
    return RewriteSvaExprForCallee(sub, caller_sidx, caller_gctx, callee_sidx, callee_gctx, fb,
                                   subst, in_substituted, force_root, depth + 1u);
  };
  auto is_shadowed_by_callee = [&](std::string_view name) -> bool {
    return callee_gctx != nullptr && callee_sidx < scopes_.size() &&
           FindGenPrefixedKey(scopes_[callee_sidx], callee_gctx, name).has_value();
  };
  return std::visit(
      [&](const auto& node) -> lang::ExprPtr {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, lang::IdentExpr>) {
          if (node.package_scope.empty() && node.scope_chain.empty()) {
            if (!in_substituted) {
              if (const auto it = subst.find(node.name);
                  it != subst.end() && it->second != nullptr) {
                const std::unordered_map<std::string, const lang::Expr*> empty_subst;
                return RewriteSvaExprForCallee(*it->second, caller_sidx, caller_gctx, callee_sidx,
                                               callee_gctx, fb, empty_subst,
                                               /*in_substituted=*/true, force_root, depth + 1u);
              }
            }
            if (fb != nullptr &&
                (fb->slot_by_name.contains(node.name) || fb->static_signals.contains(node.name) ||
                 fb->static_arrays.contains(node.name))) {
              return std::make_unique<lang::Expr>(
                  lang::Expr{.node = lang::IdentExpr{.name = node.name}, .loc = expr.loc});
            }
            if (node.name.find('.') != std::string::npos) {
              if (callee_sidx != caller_sidx || force_root || is_shadowed_by_callee(node.name)) {
                if (auto rooted = BuildRootedScopeMember(caller_sidx, node.name, expr.loc)) {
                  return rooted;
                }
              }
              return std::make_unique<lang::Expr>(
                  lang::Expr{.node = lang::IdentExpr{.name = node.name}, .loc = expr.loc});
            }
            if (caller_sidx < scopes_.size() && !node.name.empty() && node.name.front() != '$') {
              const ScopeContext& caller_ctx = scopes_[caller_sidx];
              if (!in_substituted) {
                if (auto qkey = FindGenPrefixedKey(caller_ctx, caller_gctx, node.name);
                    qkey.has_value()) {
                  if (callee_sidx != caller_sidx || force_root || is_shadowed_by_callee(*qkey)) {
                    if (auto rooted = BuildRootedScopeMember(caller_sidx, *qkey, expr.loc)) {
                      return rooted;
                    }
                  }
                  return std::make_unique<lang::Expr>(
                      lang::Expr{.node = lang::IdentExpr{.name = std::move(*qkey)},
                                 .loc = expr.loc});
                }
                if (caller_gctx != nullptr) {
                  if (const auto pit = caller_gctx->params.find(node.name);
                      pit != caller_gctx->params.end()) {
                    if (auto lit = FormatConstValueExpr(pit->second, expr.loc)) {
                      return lit;
                    }
                  }
                }
              }
              if (caller_ctx.HasDirectBinding(node.name) ||
                  caller_ctx.child_scopes.contains(node.name)) {
                if (callee_sidx != caller_sidx || force_root || is_shadowed_by_callee(node.name)) {
                  if (auto rooted = BuildRootedScopeMember(caller_sidx, node.name, expr.loc)) {
                    return rooted;
                  }
                }
                return std::make_unique<lang::Expr>(
                    lang::Expr{.node = lang::IdentExpr{.name = node.name}, .loc = expr.loc});
              }
              if (caller_ctx.elab != nullptr &&
                  (caller_gctx != callee_gctx || caller_sidx != callee_sidx)) {
                if (const auto* pv = caller_ctx.elab->FindParam(node.name); pv != nullptr) {
                  if (auto lit = FormatConstValueExpr(*pv, expr.loc)) {
                    return lit;
                  }
                }
              }
            }
          }
          return std::make_unique<lang::Expr>(lang::Expr{
              .node = lang::IdentExpr{.package_scope = node.package_scope,
                                      .scope_chain = {},
                                      .name = node.name},
              .loc = expr.loc,
          });
        } else if constexpr (std::is_same_v<T, lang::IntLiteralExpr> ||
                             std::is_same_v<T, lang::RealLiteralExpr> ||
                             std::is_same_v<T, lang::TimeLiteralExpr> ||
                             std::is_same_v<T, lang::StringLiteralExpr> ||
                             std::is_same_v<T, lang::DollarExpr> ||
                             std::is_same_v<T, lang::NullExpr> ||
                             std::is_same_v<T, lang::ThisExpr> ||
                             std::is_same_v<T, lang::SuperExpr>) {
          return std::make_unique<lang::Expr>(lang::Expr{.node = node, .loc = expr.loc});
        } else if constexpr (std::is_same_v<T, lang::UnaryExpr>) {
          return std::make_unique<lang::Expr>(lang::Expr{
              .node =
                  lang::UnaryExpr{
                      .op = node.op,
                      .operand = node.operand != nullptr ? rec(*node.operand) : nullptr,
                  },
              .loc = expr.loc,
          });
        } else if constexpr (std::is_same_v<T, lang::BinaryExpr>) {
          return std::make_unique<lang::Expr>(lang::Expr{
              .node =
                  lang::BinaryExpr{
                      .op = node.op,
                      .lhs = node.lhs != nullptr ? rec(*node.lhs) : nullptr,
                      .rhs = node.rhs != nullptr ? rec(*node.rhs) : nullptr,
                  },
              .loc = expr.loc,
          });
        } else if constexpr (std::is_same_v<T, lang::TernaryExpr>) {
          return std::make_unique<lang::Expr>(lang::Expr{
              .node =
                  lang::TernaryExpr{
                      .cond = node.cond != nullptr ? rec(*node.cond) : nullptr,
                      .then_expr = node.then_expr != nullptr ? rec(*node.then_expr) : nullptr,
                      .else_expr = node.else_expr != nullptr ? rec(*node.else_expr) : nullptr,
                  },
              .loc = expr.loc,
          });
        } else if constexpr (std::is_same_v<T, lang::MemberExpr>) {
          lang::ExprPtr rbase = node.base != nullptr ? rec(*node.base) : nullptr;
          if (!in_substituted && rbase != nullptr && caller_sidx < scopes_.size()) {
            const ScopeContext& caller_ctx = scopes_[caller_sidx];
            if (node.member == "triggered" && caller_gctx != nullptr) {
              if (const auto* bid = std::get_if<lang::IdentExpr>(&rbase->node);
                  bid != nullptr && bid->package_scope.empty() && bid->scope_chain.empty()) {
                const std::unordered_map<std::string, const lang::SvaNamedDecl*> empty_fb;
                const ScopedGenCtx cg(active_gen_ctx_, active_gen_scope_, caller_gctx, caller_sidx);
                const ResolvedSvaNamedDecl rseq =
                    ResolveSvaNamedDecl(caller_sidx, bid->name, /*expect_sequence=*/true, empty_fb);
                if (rseq.decl != nullptr && rseq.gen_ctx != nullptr &&
                    !rseq.gen_ctx->prefix.empty()) {
                  rbase = std::make_unique<lang::Expr>(lang::Expr{
                      .node =
                          lang::MemberExpr{
                              .base = std::make_unique<lang::Expr>(lang::Expr{
                                  .node = lang::IdentExpr{.name = rseq.gen_ctx->prefix},
                                  .loc = rbase->loc,
                              }),
                              .member = bid->name,
                          },
                      .loc = rbase->loc,
                  });
                }
              }
            } else if (const auto gpfx = TryFormatGenBlockPrefix(*rbase, caller_sidx);
                       gpfx.has_value()) {
              auto try_resolve_gen_member = [&](std::string cand) -> lang::ExprPtr {
                if (!caller_ctx.HasDirectBinding(cand) && !caller_ctx.child_scopes.contains(cand)) {
                  return nullptr;
                }
                if (callee_sidx != caller_sidx || force_root || is_shadowed_by_callee(cand)) {
                  if (auto rooted = BuildRootedScopeMember(caller_sidx, cand, expr.loc)) {
                    return rooted;
                  }
                }
                return std::make_unique<lang::Expr>(lang::Expr{
                    .node = lang::IdentExpr{.name = std::move(cand)},
                    .loc = expr.loc,
                });
              };
              if (caller_gctx != nullptr && !caller_gctx->prefix.empty()) {
                std::string_view walk = caller_gctx->prefix;
                while (!walk.empty()) {
                  if (auto hit =
                          try_resolve_gen_member(fmt::format("{}.{}.{}", walk, *gpfx, node.member));
                      hit != nullptr) {
                    return hit;
                  }
                  const size_t dot = walk.rfind('.');
                  if (dot == std::string_view::npos) {
                    break;
                  }
                  walk = walk.substr(0, dot);
                }
              }
              if (auto hit = try_resolve_gen_member(fmt::format("{}.{}", *gpfx, node.member));
                  hit != nullptr) {
                return hit;
              }
            }
          }
          return std::make_unique<lang::Expr>(lang::Expr{
              .node = lang::MemberExpr{.base = std::move(rbase), .member = node.member},
              .loc = expr.loc,
          });
        } else if constexpr (std::is_same_v<T, lang::IndexExpr>) {
          return std::make_unique<lang::Expr>(lang::Expr{
              .node =
                  lang::IndexExpr{
                      .base = node.base != nullptr ? rec(*node.base) : nullptr,
                      .index = node.index != nullptr ? rec(*node.index) : nullptr,
                  },
              .loc = expr.loc,
          });
        } else if constexpr (std::is_same_v<T, lang::SliceExpr>) {
          return std::make_unique<lang::Expr>(lang::Expr{
              .node =
                  lang::SliceExpr{
                      .base = node.base != nullptr ? rec(*node.base) : nullptr,
                      .kind = node.kind,
                      .lhs = node.lhs != nullptr ? rec(*node.lhs) : nullptr,
                      .rhs = node.rhs != nullptr ? rec(*node.rhs) : nullptr,
                  },
              .loc = expr.loc,
          });
        } else if constexpr (std::is_same_v<T, lang::ConcatExpr>) {
          lang::ConcatExpr cat;
          for (const lang::ExprPtr& el : node.elements) {
            cat.elements.push_back(el != nullptr ? rec(*el) : nullptr);
          }
          return std::make_unique<lang::Expr>(lang::Expr{.node = std::move(cat), .loc = expr.loc});
        } else if constexpr (std::is_same_v<T, lang::ReplicateExpr>) {
          lang::ReplicateExpr rep;
          rep.count = node.count != nullptr ? rec(*node.count) : nullptr;
          for (const lang::ExprPtr& el : node.elements) {
            rep.elements.push_back(el != nullptr ? rec(*el) : nullptr);
          }
          return std::make_unique<lang::Expr>(lang::Expr{.node = std::move(rep), .loc = expr.loc});
        } else if constexpr (std::is_same_v<T, lang::InsideExpr>) {
          lang::InsideExpr ins;
          ins.value = node.value != nullptr ? rec(*node.value) : nullptr;
          for (const lang::InsideRange& r : node.ranges) {
            ins.ranges.push_back(lang::InsideRange{
                .low = r.low != nullptr ? rec(*r.low) : nullptr,
                .high = r.high != nullptr ? rec(*r.high) : nullptr,
                .is_tol_plus_minus = r.is_tol_plus_minus,
                .is_tol_plus_pct = r.is_tol_plus_pct,
            });
          }
          return std::make_unique<lang::Expr>(lang::Expr{.node = std::move(ins), .loc = expr.loc});
        } else if constexpr (std::is_same_v<T, lang::CallExpr>) {
          lang::CallExpr call;
          call.callee = node.callee != nullptr ? rec(*node.callee) : nullptr;
          for (const lang::ExprPtr& a : node.args) {
            call.args.push_back(a != nullptr ? rec(*a) : nullptr);
          }
          call.arg_names = node.arg_names;
          if (node.clocking_arg != nullptr) {
            auto ev = std::make_unique<lang::EventControl>();
            ev->is_star = node.clocking_arg->is_star;
            for (const lang::EventTerm& term : node.clocking_arg->terms) {
              ev->terms.push_back(lang::EventTerm{
                  .edge = term.edge,
                  .expr = term.expr != nullptr ? rec(*term.expr) : nullptr,
              });
            }
            call.clocking_arg = std::move(ev);
          }
          return std::make_unique<lang::Expr>(lang::Expr{.node = std::move(call), .loc = expr.loc});
        } else if constexpr (std::is_same_v<T, lang::CastExpr>) {
          return std::make_unique<lang::Expr>(lang::Expr{
              .node =
                  lang::CastExpr{
                      .target_type = node.target_type,
                      .package_scope = node.package_scope,
                      .width_expr = node.width_expr != nullptr ? rec(*node.width_expr) : nullptr,
                      .operand = node.operand != nullptr ? rec(*node.operand) : nullptr,
                  },
              .loc = expr.loc,
          });
        } else if constexpr (std::is_same_v<T, lang::AssignExpr>) {
          return std::make_unique<lang::Expr>(lang::Expr{
              .node =
                  lang::AssignExpr{
                      .compound_op = node.compound_op,
                      .lhs = node.lhs != nullptr ? rec(*node.lhs) : nullptr,
                      .rhs = node.rhs != nullptr ? rec(*node.rhs) : nullptr,
                  },
              .loc = expr.loc,
          });
        } else {
          return nullptr;
        }
      },
      expr.node);
}

Status Lowerer::LowerScopeAssertions(size_t sidx) {
  return LowerScopeAssertionsFull(sidx);
}

lang::ElaboratedSignal Lowerer::ResolveCheckerUntypedPort(const lang::ElaboratedSignal& port,
                                                          size_t parent_ctx_idx,
                                                          const lang::Expr* conn_expr) const {
  lang::ElaboratedSignal out = port;
  const std::string lookup_name = [&]() -> std::string {
    if (conn_expr == nullptr) {
      return port.name;
    }
    if (const auto* id = std::get_if<lang::IdentExpr>(&conn_expr->node);
        id != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
      return id->name;
    }
    return {};
  }();

  if (!lookup_name.empty()) {
    if (const auto* st = LookupScopeSignalType(parent_ctx_idx, lookup_name); st != nullptr) {
      out.type = *st;
      out.type.net_kind = lang::NetKind::kNone;
      return out;
    }
  }
  if (conn_expr != nullptr) {
    const uint32_t w = InferAstExprWidth(*conn_expr, parent_ctx_idx, nullptr);
    if (w > 1u) {
      out.type.width = w;
      out.type.msb = static_cast<int32_t>(w - 1u);
      out.type.lsb = 0;
    }
  }
  return out;
}

std::optional<std::pair<SignalId, ir::IrEdge>> Lowerer::ResolveSampledFuncClock(
    const lang::EventControl* explicit_ev, std::optional<size_t> sidx) const {
  auto to_ir_edge = [](lang::EdgeKind ek) noexcept {
    if (ek == lang::EdgeKind::kNegedge) {
      return ir::IrEdge::kNegedge;
    }
    if (ek == lang::EdgeKind::kEdge) {
      return ir::IrEdge::kEdge;
    }
    if (ek == lang::EdgeKind::kLevel) {
      return ir::IrEdge::kLevel;
    }
    return ir::IrEdge::kPosedge;
  };
  if (explicit_ev != nullptr && !explicit_ev->terms.empty() && sidx.has_value()) {
    const lang::EventTerm& term = explicit_ev->terms[0];
    if (term.expr != nullptr) {
      if (const auto* id = std::get_if<lang::IdentExpr>(&term.expr->node); id != nullptr) {
        if (const auto sid = LookupScopeSignal(*sidx, id->name); sid.has_value()) {
          return std::make_pair(*sid, to_ir_edge(term.edge));
        }
      } else if (const auto* mem = std::get_if<lang::MemberExpr>(&term.expr->node);
                 mem != nullptr) {
        if (auto xmr = TryLowerHierarchicalXmrExpr(*mem, sidx, nullptr, term.expr->loc);
            xmr.has_value() && xmr->has_value() && **xmr != nullptr) {
          if (const auto* sr = std::get_if<ir::SignalReadExpr>(&(**xmr)->node);
              sr != nullptr && sr->signal.IsValid()) {
            return std::make_pair(sr->signal, to_ir_edge(term.edge));
          }
        }
      }
    }
  }
  if (current_proc_clock_.has_value()) {
    return current_proc_clock_;
  }
  if (sidx.has_value()) {
    const auto cb_idx = scopes_[*sidx].default_clocking_idx;
    if (cb_idx.has_value()) {
      const ir::SimClockingBlock& cb = design_.clockings[*cb_idx];
      if (cb.clock_sig.IsValid()) {
        return std::make_pair(cb.clock_sig, cb.clock_edge);
      }
    }
  }
  return std::nullopt;
}

}  // namespace svpp::frontend::detail
