/**
 * @file lower_modport_hier.cpp
 * @brief Hierarchical interface / instance-array resolution, shadowing checks, and deferred
 * interface-port binding (IEEE 1800-2023 §23.6, §23.8, §25.3).
 */
#include <fmt/format.h>

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

std::string StripIfaceParams(std::string_view type_name) {
  const size_t pos = type_name.find("#(");
  return std::string(pos == std::string_view::npos ? type_name : type_name.substr(0, pos));
}

std::optional<size_t> NormalizeIfArrayOffset(int32_t left, int32_t right, int64_t idx,
                                             size_t count) noexcept {
  const int64_t lo = std::min<int64_t>(left, right);
  const int64_t hi = std::max<int64_t>(left, right);
  if (idx < lo || idx > hi) {
    return std::nullopt;
  }
  const uint64_t diff =
      (left <= right) ? (static_cast<uint64_t>(idx) - static_cast<uint64_t>(left))
                      : (static_cast<uint64_t>(left) - static_cast<uint64_t>(idx));
  return (diff < count) ? std::optional<size_t>(static_cast<size_t>(diff)) : std::nullopt;
}

bool IsDeclaredModportOnInstance(const lang::ElaboratedInstance* iface_elab,
                                 std::string_view name) noexcept {
  if (iface_elab == nullptr || !iface_elab->is_interface || name.empty()) {
    return false;
  }
  for (const lang::ModportDecl* mp : iface_elab->Modports()) {
    if (mp != nullptr && mp->name == name) {
      return true;
    }
  }
  return false;
}

const lang::IdentExpr* LeftmostHierIdent(const lang::Expr* cur) noexcept {
  while (cur != nullptr) {
    if (const auto* id = std::get_if<lang::IdentExpr>(&cur->node); id != nullptr) {
      return (id->package_scope.empty() && id->scope_chain.empty()) ? id : nullptr;
    }
    const auto* mem = std::get_if<lang::MemberExpr>(&cur->node);
    const auto* ix = std::get_if<lang::IndexExpr>(&cur->node);
    cur = (mem != nullptr) ? mem->base.get() : ((ix != nullptr) ? ix->base.get() : nullptr);
  }
  return nullptr;
}

std::string LookupScopeModport(const std::vector<ScopeContext>& scopes, std::optional<size_t> owner,
                               const std::string& key) {
  if (owner.has_value() && *owner < scopes.size()) {
    if (const auto it = scopes[*owner].interface_port_modports.find(key);
        it != scopes[*owner].interface_port_modports.end()) {
      return it->second;
    }
  }
  return {};
}

bool IsFrameBinding(const LocalFrameBuilder* fb, const std::string& head) noexcept {
  return fb != nullptr &&
         (fb->slot_by_name.contains(head) || fb->static_signals.contains(head) ||
          fb->static_arrays.contains(head) || fb->local_val_params.contains(head) ||
          fb->local_real_params.contains(head) || fb->local_str_params.contains(head) ||
          fb->local_array_params.contains(head));
}

bool IsClassFieldShadowed(ClassId cur_cls, const ir::SimDesign& design,
                          const std::string& head) noexcept {
  if (!cur_cls.IsValid() || cur_cls.Index() >= design.classes.size()) {
    return false;
  }
  const ir::SimClassDef& cdef = design.classes[cur_cls.Index()];
  return cdef.field_index.contains(head) || cdef.static_fields.contains(head);
}

bool IsSyntheticImplicitNet(const ScopeContext& sc, const lang::GenerateContext* gen_ctx,
                            std::string_view name) {
  if (sc.elab == nullptr) {
    return false;
  }
  auto is_declared = [&](std::string_view candidate) noexcept {
    for (const lang::ElaboratedSignal& p : sc.elab->Ports()) {
      if (p.name == candidate) {
        return true;
      }
    }
    for (const lang::ElaboratedSignal& s : sc.elab->Signals()) {
      if (s.name == candidate) {
        return true;
      }
    }
    return false;
  };
  if (gen_ctx != nullptr) {
    for (std::string_view pfx = gen_ctx->prefix; !pfx.empty();) {
      if (is_declared(std::string(pfx) + "." + std::string(name))) {
        return false;
      }
      const size_t dot = pfx.rfind('.');
      pfx = (dot == std::string_view::npos) ? std::string_view{} : pfx.substr(0u, dot);
    }
  }
  return !is_declared(name);
}

struct WalkedScopeOwner {
  size_t scope_idx = 0u;
  std::optional<size_t> owner_sidx;
  std::string key;
};

std::optional<WalkedScopeOwner> WalkDownScopeWithOwner(const std::vector<ScopeContext>& scopes,
                                                       size_t start_sidx,
                                                       const std::vector<std::string>& segs,
                                                       size_t start_idx) {
  size_t cur = start_sidx;
  std::optional<size_t> last_owner;
  std::string last_key;
  for (size_t i = start_idx; i < segs.size(); ++i) {
    bool matched = false;
    std::string acc;
    for (size_t j = i; j < segs.size(); ++j) {
      if (!acc.empty()) {
        acc.push_back('.');
      }
      acc += segs[j];
      if (const auto cit = scopes[cur].child_scopes.find(acc);
          cit != scopes[cur].child_scopes.end()) {
        last_owner = cur;
        last_key = acc;
        cur = cit->second;
        i = j;
        matched = true;
        break;
      }
    }
    if (!matched) {
      return std::nullopt;
    }
  }
  return WalkedScopeOwner{.scope_idx = cur, .owner_sidx = last_owner, .key = std::move(last_key)};
}

std::optional<WalkedScopeOwner> TryWalkScopeOwnerFromGenPrefix(
    const std::vector<ScopeContext>& scopes, size_t start_sidx, std::string_view active_prefix,
    const std::vector<std::string>& segs) {
  for (std::string_view pfx = active_prefix; !pfx.empty();) {
    std::vector<std::string> prefixed;
    prefixed.reserve(segs.size() + 1u);
    prefixed.emplace_back(pfx);
    prefixed.insert(prefixed.end(), segs.begin(), segs.end());
    if (auto res = WalkDownScopeWithOwner(scopes, start_sidx, prefixed, 0u); res.has_value()) {
      return res;
    }
    const size_t dot = pfx.rfind('.');
    pfx = (dot == std::string_view::npos) ? std::string_view{} : pfx.substr(0u, dot);
  }
  return WalkDownScopeWithOwner(scopes, start_sidx, segs, 0u);
}

template <typename ProbeFn>
auto TryProbeWithGenPrefix(std::string_view active_prefix, const std::string& tail,
                           ProbeFn&& probe) -> decltype(probe(tail)) {
  for (std::string_view pfx = active_prefix; !pfx.empty();) {
    if (auto found = probe(std::string(pfx) + "." + tail); found.has_value()) {
      return found;
    }
    const size_t dot = pfx.rfind('.');
    pfx = (dot == std::string_view::npos) ? std::string_view{} : pfx.substr(0u, dot);
  }
  return probe(tail);
}

template <typename EvalFn>
const lang::IndexExpr* SplitDynamicGenPath(const lang::Expr& expr, EvalFn&& eval_i64,
                                           std::string& full_tail) {
  if (const auto* mem = std::get_if<lang::MemberExpr>(&expr.node);
      mem != nullptr && mem->base != nullptr) {
    if (const auto* dyn = SplitDynamicGenPath(*mem->base, eval_i64, full_tail); dyn != nullptr) {
      full_tail = full_tail.empty() ? mem->member : (full_tail + "." + mem->member);
      return dyn;
    }
  } else if (const auto* ix = std::get_if<lang::IndexExpr>(&expr.node);
             ix != nullptr && ix->base != nullptr && ix->index != nullptr) {
    const auto cidx = eval_i64(*ix->index);
    if (!cidx.has_value()) {
      return ix;
    }
    if (const auto* dyn = SplitDynamicGenPath(*ix->base, eval_i64, full_tail);
        dyn != nullptr && !full_tail.empty()) {
      full_tail += fmt::format("[{}]", *cidx);
      return dyn;
    }
  }
  return nullptr;
}

std::optional<InstanceArrayCtx> CollectGenIfaceFamily(const std::vector<ScopeContext>& scopes,
                                                      size_t owner_sidx, const std::string& gen_pfx,
                                                      const std::string& full_tail,
                                                      bool require_interface) {
  const std::string pfx_open = gen_pfx + "[";
  std::vector<std::pair<int64_t, size_t>> found;
  for (const auto& [cname, csidx] : scopes[owner_sidx].child_scopes) {
    const size_t close = cname.starts_with(pfx_open) ? cname.find(']', pfx_open.size())
                                                     : std::string::npos;
    if (close == std::string::npos || close + 2u > cname.size() || cname[close + 1u] != '.') {
      continue;
    }
    int64_t idx_val = 0;
    const auto fr = std::from_chars(cname.data() + pfx_open.size(), cname.data() + close, idx_val);
    if (fr.ec != std::errc{} || fr.ptr != cname.data() + close || close == pfx_open.size()) {
      continue;
    }
    const std::string_view rest = std::string_view(cname).substr(close + 2u);
    std::optional<size_t> target =
        (rest == full_tail) ? std::optional<size_t>(csidx) : std::nullopt;
    if (!target.has_value() && full_tail.size() > rest.size() && full_tail.starts_with(rest) &&
        full_tail[rest.size()] == '.') {
      if (const auto sit = scopes[csidx].child_scopes.find(full_tail.substr(rest.size() + 1u));
          sit != scopes[csidx].child_scopes.end()) {
        target = sit->second;
      }
    }
    if (target.has_value() && *target < scopes.size() && scopes[*target].elab != nullptr &&
        (!require_interface || scopes[*target].elab->is_interface)) {
      found.emplace_back(idx_val, *target);
    }
  }
  if (found.empty()) {
    return std::nullopt;
  }
  std::ranges::sort(found, [](const auto& a, const auto& b) { return a.first < b.first; });
  const int64_t k_min = found.front().first;
  const int64_t k_max = found.back().first;
  if (k_min < std::numeric_limits<int32_t>::min() || k_max > std::numeric_limits<int32_t>::max()) {
    return std::nullopt;
  }
  InstanceArrayCtx actx{.left = static_cast<int32_t>(k_min),
                        .right = static_cast<int32_t>(k_max),
                        .is_interface = scopes[found[0].second].elab->is_interface,
                        .elem_scope_indices = {}};
  actx.elem_scope_indices.reserve(found.size());
  for (size_t i = 0; i < found.size(); ++i) {
    if (found[i].first != k_min + static_cast<int64_t>(i)) {
      return std::nullopt;
    }
    actx.elem_scope_indices.push_back(found[i].second);
  }
  return actx;
}

template <typename EvalFn, typename ResolveScopeFn, typename ShadowFn, typename ProbeFn>
auto PeelAndProbeOwnerScope(const lang::Expr& expr, const std::vector<ScopeContext>& scopes,
                            const lang::GenerateContext* active_gen_ctx, std::optional<size_t> sidx,
                            const std::string& head, EvalFn&& eval_i64,
                            ResolveScopeFn&& resolve_scope, ShadowFn&& hier_shadowed,
                            ProbeFn&& probe) -> decltype(probe(size_t{0}, std::string{})) {
  const lang::Expr* cur = &expr;
  std::string tail;
  while (cur != nullptr) {
    std::string idx_suffix;
    while (const auto* ix = std::get_if<lang::IndexExpr>(&cur->node)) {
      const auto cidx = (ix->base && ix->index) ? eval_i64(*ix->index) : std::nullopt;
      if (!cidx.has_value()) {
        return std::nullopt;
      }
      idx_suffix = fmt::format("[{}]{}", *cidx, idx_suffix);
      cur = ix->base.get();
    }
    if (const auto* mem = std::get_if<lang::MemberExpr>(&cur->node); mem && mem->base) {
      tail = tail.empty() ? (mem->member + idx_suffix) : (mem->member + idx_suffix + "." + tail);
      cur = mem->base.get();
      if (const auto owner = resolve_scope(*cur); owner.has_value() && *owner < scopes.size()) {
        if (auto res = probe(*owner, tail); res.has_value()) {
          return res;
        }
      }
      continue;
    }
    if (const auto* id = std::get_if<lang::IdentExpr>(&cur->node);
        id != nullptr && head != "$root" && id->name != "$root" && sidx.has_value() &&
        *sidx < scopes.size()) {
      tail = tail.empty() ? (id->name + idx_suffix) : (id->name + idx_suffix + "." + tail);
      std::string_view pfx =
          active_gen_ctx ? std::string_view(active_gen_ctx->prefix) : std::string_view{};
      for (std::optional<size_t> walk = sidx; walk.has_value();
           walk = scopes[*walk].parent_ctx_idx) {
        if (auto res = TryProbeWithGenPrefix(
                pfx, tail, [&](const std::string& k) { return probe(*walk, k); });
            res.has_value()) {
          return res;
        }
        if (*walk == *sidx && hier_shadowed(head)) {
          break;
        }
        const std::string_view in =
            scopes[*walk].elab ? std::string_view(scopes[*walk].elab->inst_name)
                               : std::string_view{};
        const size_t dot = in.rfind('.');
        pfx = (dot == std::string_view::npos) ? std::string_view{} : in.substr(0u, dot);
      }
    }
    break;
  }
  return std::nullopt;
}

}  // namespace

bool Lowerer::IsHierHeadShadowedFull(const std::string& head, std::optional<size_t> sidx,
                                     const LocalFrameBuilder* fb,
                                     bool ignore_implicit_nets) const {
  if (IsFrameBinding(fb, head)) {
    return true;
  }
  const bool has_scope = sidx.has_value() && *sidx < scopes_.size();
  if (has_scope && ignore_implicit_nets) {
    if (IsClassFieldShadowed(current_class_, design_, head) ||
        scopes_[*sidx].inout_aliases.contains(head) || LookupScopeArray(*sidx, head).has_value() ||
        (LookupScopeSignal(*sidx, head).has_value() &&
         !IsSyntheticImplicitNet(scopes_[*sidx],
                                 (active_gen_scope_ == *sidx) ? active_gen_ctx_ : nullptr,
                                 head))) {
      return true;
    }
  } else if (IsHierHeadShadowed(head, sidx, fb)) {
    return true;
  }
  auto pkg_has_var = [&](const std::string& p) {
    const auto pit = pkg_signals_.find(p);
    return pit != pkg_signals_.end() && pit->second.contains(head);
  };
  if (has_scope) {
    if (pkg_has_var("$unit") || ForEachLocalImportPkg(head, pkg_has_var, fb)) {
      return true;
    }
    if (scopes_[*sidx].elab != nullptr && scopes_[*sidx].elab->decl != nullptr) {
      for (const lang::ModuleItem& item : scopes_[*sidx].elab->decl->items) {
        if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node);
            imp != nullptr && (imp->symbol_name == "*" || imp->symbol_name == head) &&
            pkg_has_var(imp->package_name)) {
          return true;
        }
      }
    }
    for (const lang::ImportDecl& imp : elab_.unit_imports) {
      if ((imp.symbol_name == "*" || imp.symbol_name == head) && pkg_has_var(imp.package_name)) {
        return true;
      }
    }
  }
  return false;
}

std::optional<Lowerer::ResolvedInstanceArrayBase> Lowerer::ResolveInstanceArrayBase(
    const lang::Expr& base_expr, std::optional<size_t> sidx, const LocalFrameBuilder* fb) const {
  const ScopedActiveLocalFrame fb_guard((fb != nullptr) ? fb : GetActiveLocalFrame());
  const lang::IdentExpr* root_id = LeftmostHierIdent(&base_expr);
  if (root_id == nullptr) {
    return std::nullopt;
  }
  const bool is_rooted = (root_id->name == "$root");
  if (!is_rooted && (IsFrameBinding(fb, root_id->name) ||
                     IsClassFieldShadowed(current_class_, design_, root_id->name) ||
                     (!sidx.has_value() && IsHierHeadShadowedFull(root_id->name, sidx, fb)))) {
    return std::nullopt;
  }
  const size_t eval_sidx = sidx.value_or(scopes_.size());
  return PeelAndProbeOwnerScope(
      base_expr, scopes_, active_gen_ctx_, sidx, root_id->name,
      [&](const lang::Expr& e) -> std::optional<int64_t> {
        auto v = EvalStaticI64(e, eval_sidx, fb);
        return v.has_value() ? std::optional<int64_t>(*v) : std::nullopt;
      },
      [&](const lang::Expr& p) { return ResolveHierarchicalScopeTarget(p, sidx, fb); },
      [&](const std::string& h) {
        return IsHierHeadShadowedFull(h, sidx, fb, /*ignore_implicit_nets=*/true);
      },
      [&](size_t owner, const std::string& key) -> std::optional<ResolvedInstanceArrayBase> {
        const auto ait = scopes_[owner].instance_arrays.find(key);
        if (ait == scopes_[owner].instance_arrays.end()) {
          return std::nullopt;
        }
        return ResolvedInstanceArrayBase{.owner_sidx = owner,
                                         .array = &ait->second,
                                         .key = key,
                                         .modport = LookupScopeModport(scopes_, owner, key)};
      });
}

std::optional<Lowerer::ResolvedIfaceTarget> Lowerer::ResolveHierarchicalIfaceExpr(
    const lang::Expr& expr, std::optional<size_t> sidx, const LocalFrameBuilder* fb,
    bool allow_modport_suffix, bool require_interface) const {
  const ScopedActiveLocalFrame fb_guard((fb != nullptr) ? fb : GetActiveLocalFrame());
  const size_t eval_sidx = sidx.value_or(scopes_.size());
  auto eval_i64 = [&](const lang::Expr& e) -> std::optional<int64_t> {
    auto v = EvalStaticI64(e, eval_sidx, fb);
    return v.has_value() ? std::optional<int64_t>(*v) : std::nullopt;
  };
  auto is_local_shadowed = [&](const std::string& head, bool rooted) {
    if (rooted) {
      return false;
    }
    if (IsFrameBinding(fb, head) || IsClassFieldShadowed(current_class_, design_, head)) {
      return true;
    }
    return !sidx.has_value() && IsHierHeadShadowedFull(head, sidx, fb);
  };

  // 1. Direct instance-array indexing (`if_arr[i]`, `u_sub.if_arr[i]`, `gen[k].if_arr[i]`).
  if (const auto* ix = std::get_if<lang::IndexExpr>(&expr.node);
      ix != nullptr && ix->base != nullptr && ix->index != nullptr) {
    if (const auto base = ResolveInstanceArrayBase(*ix->base, sidx, fb);
        base.has_value() && (!require_interface || base->array->is_interface)) {
      const InstanceArrayCtx& arr = *base->array;
      ResolvedIfaceTarget out{
          .owner_sidx = base->owner_sidx, .key = base->key, .modport = base->modport};
      if (const auto cidx = eval_i64(*ix->index); cidx.has_value()) {
        if (const auto off =
                NormalizeIfArrayOffset(arr.left, arr.right, *cidx, arr.elem_scope_indices.size());
            off.has_value()) {
          out.scope_idx = arr.elem_scope_indices[*off];
        } else {
          out.oob_error = fmt::format("interface array index {} out of range [{}:{}] on '{}'",
                                      *cidx, arr.left, arr.right, base->key);
        }
      } else {
        out.dyn_array = arr;
        out.dyn_index_expr = ix->index.get();
      }
      return out;
    }
  }

  // 2. Static hierarchical path with exact `(owner_sidx, key)` tracking for modport inheritance.
  std::vector<std::string> segs;
  bool is_rooted = false;
  if (CollectHierarchicalPath(expr, sidx, segs, is_rooted) && !segs.empty()) {
    const std::string& head = segs[0];
    const std::string base_head = head.substr(0u, head.find('['));
    if (!is_local_shadowed(base_head, is_rooted)) {
      auto matches_scope = [](const lang::ElaboratedInstance& el, std::string_view n) noexcept {
        return el.inst_name == n || el.module_name == n || LogicalModuleName(el.module_name) == n;
      };
      auto accept_walk = [&](const std::optional<WalkedScopeOwner>& w)
          -> std::optional<ResolvedIfaceTarget> {
        if (!w.has_value() || w->scope_idx >= scopes_.size() ||
            scopes_[w->scope_idx].elab == nullptr ||
            (require_interface && !scopes_[w->scope_idx].elab->is_interface)) {
          return std::nullopt;
        }
        return ResolvedIfaceTarget{.scope_idx = w->scope_idx,
                                   .owner_sidx = w->owner_sidx.value_or(0u),
                                   .key = w->key,
                                   .modport = LookupScopeModport(scopes_, w->owner_sidx, w->key)};
      };
      auto try_roots = [&]() -> std::optional<ResolvedIfaceTarget> {
        for (const size_t r : root_scope_indices_) {
          if (scopes_[r].elab != nullptr && matches_scope(*scopes_[r].elab, head)) {
            if (auto res = accept_walk(WalkDownScopeWithOwner(scopes_, r, segs, 1u));
                res.has_value()) {
              return res;
            }
          }
        }
        return std::nullopt;
      };
      if (is_rooted) {
        if (auto res = try_roots(); res.has_value()) {
          return res;
        }
      } else {
        const bool has_scope = sidx.has_value() && *sidx < scopes_.size();
        if (has_scope) {
          const std::string_view pfx = (active_gen_ctx_ != nullptr)
                                           ? std::string_view(active_gen_ctx_->prefix)
                                           : std::string_view{};
          if (auto res = accept_walk(TryWalkScopeOwnerFromGenPrefix(scopes_, *sidx, pfx, segs));
              res.has_value()) {
            return res;
          }
        }
        if (!IsHierHeadShadowedFull(base_head, sidx, fb,
                                    /*ignore_implicit_nets=*/require_interface)) {
          if (has_scope) {
            std::optional<size_t> walk = sidx;
            std::string_view prev_pfx;
            for (uint32_t guard = 0u; guard < 128u && walk.has_value(); ++guard) {
              const ScopeContext& sc = scopes_[*walk];
              if (sc.elab != nullptr && matches_scope(*sc.elab, head)) {
                if (auto res = accept_walk(WalkDownScopeWithOwner(scopes_, *walk, segs, 1u));
                    res.has_value()) {
                  return res;
                }
              }
              if (*walk != *sidx) {
                if (auto res =
                        accept_walk(TryWalkScopeOwnerFromGenPrefix(scopes_, *walk, prev_pfx, segs));
                    res.has_value()) {
                  return res;
                }
              }
              const std::string_view in =
                  (sc.elab != nullptr) ? std::string_view(sc.elab->inst_name) : std::string_view{};
              const size_t dot = in.rfind('.');
              prev_pfx = (dot == std::string_view::npos) ? std::string_view{} : in.substr(0u, dot);
              walk = sc.parent_ctx_idx;
            }
          }
          if (auto res = try_roots(); res.has_value()) {
            return res;
          }
        }
      }
    }
  }

  // 3. Dynamic generate-block interface family (`gen[i].if_inst`, `u_sub.gen[i].if_inst`).
  std::string full_tail;
  const lang::IndexExpr* dyn_ix = SplitDynamicGenPath(expr, eval_i64, full_tail);
  if (dyn_ix != nullptr && !full_tail.empty() && dyn_ix->base != nullptr) {
    if (const lang::IdentExpr* rid = LeftmostHierIdent(dyn_ix->base.get());
        rid != nullptr && !is_local_shadowed(rid->name, rid->name == "$root")) {
      auto res = PeelAndProbeOwnerScope(
          *dyn_ix->base, scopes_, active_gen_ctx_, sidx, rid->name, eval_i64,
          [&](const lang::Expr& p) { return ResolveHierarchicalScopeTarget(p, sidx, fb); },
          [&](const std::string& h) {
        return IsHierHeadShadowedFull(h, sidx, fb, /*ignore_implicit_nets=*/true);
      },
          [&](size_t owner, const std::string& gkey) -> std::optional<ResolvedIfaceTarget> {
            auto actx = CollectGenIfaceFamily(scopes_, owner, gkey, full_tail, require_interface);
            return actx.has_value() ? std::optional<ResolvedIfaceTarget>(ResolvedIfaceTarget{
                                          .dyn_array = std::move(*actx),
                                          .dyn_index_expr = dyn_ix->index.get(),
                                          .owner_sidx = owner,
                                          .key = gkey})
                                    : std::nullopt;
          });
      if (res.has_value()) {
        return res;
      }
    }
  }

  // 4. Optional trailing `.modport` suffix (`bus.slave`, `u_sub.if_arr[i].slave`).
  if (const auto* mem = allow_modport_suffix ? std::get_if<lang::MemberExpr>(&expr.node) : nullptr;
      mem != nullptr && mem->base != nullptr) {
    if (auto base_res = ResolveHierarchicalIfaceExpr(*mem->base, sidx, fb, false, true);
        base_res.has_value()) {
      if (!base_res->oob_error.empty()) {
        return base_res;
      }
      const std::optional<size_t> sample =
          base_res->scope_idx.has_value()
              ? base_res->scope_idx
              : ((base_res->dyn_array.has_value() &&
                  !base_res->dyn_array->elem_scope_indices.empty())
                     ? std::optional<size_t>(base_res->dyn_array->elem_scope_indices[0])
                     : std::nullopt);
      if (sample.has_value() && *sample < scopes_.size() &&
          IsDeclaredModportOnInstance(scopes_[*sample].elab, mem->member)) {
        base_res->modport = mem->member;
        return base_res;
      }
    }
  }
  return std::nullopt;
}

bool Lowerer::DeferInterfacePortIfEligible(size_t ctx_idx, size_t parent_ctx_idx,
                                           const lang::ElaboratedSignal& port,
                                           const lang::Expr* conn_expr,
                                           const lang::GenerateContext* gen_ctx) {
  if (port.port_dir != lang::PortDir::kNone) {
    return false;
  }
  bool is_explicit_iface = false;
  if (port.type.kind == lang::BaseTypeKind::kNamed) {
    const std::string base_t = StripIfaceParams(port.type.type_name);
    if (base_t == "interface") {
      is_explicit_iface = true;
    } else {
      const auto mit = elab_.module_decls.find(base_t);
      if (mit == elab_.module_decls.end() || !mit->second->is_interface) {
        return false;
      }
      is_explicit_iface = true;
    }
  } else if (port.type.kind == lang::BaseTypeKind::kLogic && port.type.width == 1u &&
             port.type.net_kind == lang::NetKind::kNone) {
    if (conn_expr == nullptr || (!std::holds_alternative<lang::MemberExpr>(conn_expr->node) &&
                                 !std::holds_alternative<lang::IndexExpr>(conn_expr->node))) {
      return false;
    }
    const lang::IdentExpr* root_id = LeftmostHierIdent(conn_expr);
    if (root_id == nullptr ||
        (root_id->name != "$root" &&
         (scopes_[parent_ctx_idx].inout_aliases.contains(root_id->name) ||
          LookupScopeSignal(parent_ctx_idx, root_id->name).has_value() ||
          LookupScopeArray(parent_ctx_idx, root_id->name).has_value()))) {
      return false;
    }
  } else {
    return false;
  }
  deferred_iface_ports_.push_back(PendingInterfacePort{.ctx_idx = ctx_idx,
                                                       .parent_ctx_idx = parent_ctx_idx,
                                                       .port = &port,
                                                       .conn_expr = conn_expr,
                                                       .gen_ctx = gen_ctx,
                                                       .is_explicit_iface = is_explicit_iface});
  return true;
}

void Lowerer::ResolveDeferredInterfacePorts() {
  if (deferred_iface_ports_.empty()) {
    return;
  }
  std::vector<bool> bound(deferred_iface_ports_.size(), false);
  bool progress = true;
  for (size_t pass = 0; progress && pass <= deferred_iface_ports_.size(); ++pass) {
    progress = false;
    for (size_t i = 0; i < deferred_iface_ports_.size(); ++i) {
      if (bound[i]) {
        continue;
      }
      const PendingInterfacePort& p = deferred_iface_ports_[i];
      const ScopedGenCtx guard(active_gen_ctx_, active_gen_scope_, p.gen_ctx, p.parent_ctx_idx);
      if (TryBindInterfacePort(p.ctx_idx, p.parent_ctx_idx, *p.port, p.conn_expr)) {
        bound[i] = true;
        progress = true;
      }
    }
  }
  for (size_t i = 0; i < deferred_iface_ports_.size(); ++i) {
    if (!bound[i] && !deferred_iface_ports_[i].is_explicit_iface) {
      const PendingInterfacePort& p = deferred_iface_ports_[i];
      AllocateSignalOrArray(p.ctx_idx, *p.port, /*is_port=*/true);
    }
  }
  deferred_iface_ports_.clear();
}

}  // namespace svpp::frontend::detail
