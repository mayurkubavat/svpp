/**
 * @file lower_xmr_hier.cpp
 * @brief Cross-module hierarchical reference (XMR) path resolution and expression/lvalue lowering.
 */
#include <fmt/format.h>

#include <algorithm>
#include <bit>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "config_libmap.hpp"
#include "lower_internal.hpp"

namespace svpp::frontend::detail {

bool Lowerer::CollectHierarchicalPath(const lang::Expr& expr, std::optional<size_t> sidx,
                                      std::vector<std::string>& segs, bool& is_rooted) const {
  if (const auto* id = std::get_if<lang::IdentExpr>(&expr.node); id != nullptr) {
    if (!id->package_scope.empty() || !id->scope_chain.empty()) {
      return false;
    }
    if (id->name == "$root") {
      is_rooted = true;
      return true;
    }
    segs.push_back(id->name);
    return true;
  }
  if (const auto* mem = std::get_if<lang::MemberExpr>(&expr.node);
      mem != nullptr && mem->base != nullptr) {
    if (!CollectHierarchicalPath(*mem->base, sidx, segs, is_rooted)) {
      return false;
    }
    segs.push_back(mem->member);
    return true;
  }
  if (const auto* ix = std::get_if<lang::IndexExpr>(&expr.node);
      ix != nullptr && ix->base != nullptr && ix->index != nullptr) {
    if (!CollectHierarchicalPath(*ix->base, sidx, segs, is_rooted) || segs.empty()) {
      return false;
    }
    const auto idx_val = EvalStaticI64(*ix->index, sidx.value_or(scopes_.size()));
    if (!idx_val.has_value()) {
      return false;
    }
    segs.back() += fmt::format("[{}]", *idx_val);
    return true;
  }
  return false;
}

namespace {

/// Result of resolving a hierarchical base path `segs[0..N-1]`:
/// `scope_idx` is the enclosing module/interface scope, and `gen_tail` is any
/// trailing generate-block prefix inside `scope_idx` (e.g., `"lane[0].sub"`).
struct ResolvedHierBase {
  size_t scope_idx = 0u;
  std::string gen_tail;
};

std::optional<ResolvedHierBase> WalkDownHierarchical(const std::vector<ScopeContext>& scopes,
                                                     size_t start_sidx,
                                                     const std::vector<std::string>& hsegs,
                                                     size_t seg_idx, std::string_view member_name) {
  size_t cur_s = start_sidx;
  while (seg_idx < hsegs.size()) {
    bool matched = false;
    std::string acc;
    for (size_t k = seg_idx; k < hsegs.size(); ++k) {
      if (!acc.empty()) {
        acc.push_back('.');
      }
      acc += hsegs[k];
      if (const auto cit = scopes[cur_s].child_scopes.find(acc);
          cit != scopes[cur_s].child_scopes.end()) {
        cur_s = cit->second;
        seg_idx = k + 1u;
        matched = true;
        break;
      }
    }
    if (!matched) {
      // Remaining segments may form a generate-block prefix for a generate-local signal/array.
      std::string tail;
      for (size_t k = seg_idx; k < hsegs.size(); ++k) {
        if (!tail.empty()) {
          tail.push_back('.');
        }
        tail += hsegs[k];
      }
      const std::string qname = tail + "." + std::string(member_name);
      if (scopes[cur_s].HasDirectBinding(qname) || scopes[cur_s].child_scopes.contains(qname)) {
        return ResolvedHierBase{.scope_idx = cur_s, .gen_tail = std::move(tail)};
      }
      return std::nullopt;
    }
  }
  return ResolvedHierBase{.scope_idx = cur_s, .gen_tail = {}};
}

std::string_view GenPrefixOfInstName(std::string_view inst_name) noexcept {
  const size_t dot = inst_name.rfind('.');
  return (dot == std::string_view::npos) ? std::string_view{} : inst_name.substr(0u, dot);
}

template <typename ResolveFn>
auto TryWalkFromGenPrefix(const std::vector<ScopeContext>& scopes, size_t start_sidx,
                          std::string_view active_prefix, const std::vector<std::string>& hsegs,
                          std::string_view member_name, ResolveFn&& resolve_fn)
    -> decltype(resolve_fn(std::declval<const ResolvedHierBase&>())) {
  if (!active_prefix.empty()) {
    std::string_view pfx = active_prefix;
    while (!pfx.empty()) {
      std::vector<std::string> prefixed;
      prefixed.reserve(hsegs.size() + 1u);
      prefixed.emplace_back(pfx);
      prefixed.insert(prefixed.end(), hsegs.begin(), hsegs.end());
      if (const auto rb = WalkDownHierarchical(scopes, start_sidx, prefixed, 0u, member_name);
          rb.has_value()) {
        if (auto found = resolve_fn(*rb); found.has_value()) {
          return found;
        }
      }
      const size_t dot = pfx.rfind('.');
      if (dot == std::string_view::npos) {
        break;
      }
      pfx = pfx.substr(0u, dot);
    }
  }
  if (const auto rb = WalkDownHierarchical(scopes, start_sidx, hsegs, 0u, member_name);
      rb.has_value()) {
    if (auto found = resolve_fn(*rb); found.has_value()) {
      return found;
    }
  }
  return std::nullopt;
}

bool MatchesScopeName(const lang::ElaboratedInstance& elab, std::string_view seg) noexcept {
  return elab.inst_name == seg || elab.module_name == seg ||
         StripLibMangle(elab.module_name) == seg;
}

template <typename ShadowedFn, typename ResolveFn>
auto SearchHierMember(const std::vector<ScopeContext>& scopes,
                      const std::vector<size_t>& root_scope_indices,
                      const lang::GenerateContext* active_gen_ctx, std::optional<size_t> sidx,
                      const std::vector<std::string>& hsegs, bool is_rooted,
                      std::string_view member_name, ShadowedFn&& is_shadowed,
                      ResolveFn&& resolve_fn)
    -> decltype(resolve_fn(std::declval<const ResolvedHierBase&>())) {
  if (is_rooted) {
    for (const size_t r : root_scope_indices) {
      if (scopes[r].elab != nullptr && MatchesScopeName(*scopes[r].elab, hsegs[0])) {
        if (const auto rb = WalkDownHierarchical(scopes, r, hsegs, 1u, member_name);
            rb.has_value()) {
          if (auto found = resolve_fn(*rb); found.has_value()) {
            return found;
          }
        }
      }
    }
    return std::nullopt;
  }

  const bool has_scope = sidx.has_value() && *sidx < scopes.size();

  // 1. Direct downward lookup from current scope (honoring active generate block prefix).
  if (has_scope) {
    const std::string_view active_pfx =
        (active_gen_ctx != nullptr) ? std::string_view(active_gen_ctx->prefix) : std::string_view{};
    if (auto found =
            TryWalkFromGenPrefix(scopes, *sidx, active_pfx, hsegs, member_name, resolve_fn);
        found.has_value()) {
      return found;
    }
  }

  // Avoid hijacking local/signal/class-field/package-var object member reads (`obj.field`,
  // `vif.sig`).
  const std::string& head = hsegs[0];
  if (is_shadowed(head)) {
    return std::nullopt;
  }

  // 2. IEEE 1800-2023 §23.8 upward hierarchical search through enclosing scopes.
  if (has_scope) {
    std::optional<size_t> walk = sidx;
    std::string_view prev_gen_pfx;
    for (uint32_t guard = 0u; guard < 128u && walk.has_value(); ++guard) {
      const ScopeContext& sc = scopes[*walk];
      if (sc.elab != nullptr && MatchesScopeName(*sc.elab, head)) {
        if (const auto rb = WalkDownHierarchical(scopes, *walk, hsegs, 1u, member_name);
            rb.has_value()) {
          if (auto found = resolve_fn(*rb); found.has_value()) {
            return found;
          }
        }
      }
      if (*walk != *sidx) {
        if (auto found =
                TryWalkFromGenPrefix(scopes, *walk, prev_gen_pfx, hsegs, member_name, resolve_fn);
            found.has_value()) {
          return found;
        }
      }
      prev_gen_pfx =
          (sc.elab != nullptr) ? GenPrefixOfInstName(sc.elab->inst_name) : std::string_view{};
      walk = sc.parent_ctx_idx;
    }
  }

  // 3. IEEE 1800-2023 §23.6 rooted top-level module/instance lookup.
  for (const size_t r : root_scope_indices) {
    if (scopes[r].elab != nullptr && MatchesScopeName(*scopes[r].elab, head)) {
      if (const auto rb = WalkDownHierarchical(scopes, r, hsegs, 1u, member_name); rb.has_value()) {
        if (auto found = resolve_fn(*rb); found.has_value()) {
          return found;
        }
      }
    }
  }
  return std::nullopt;
}

std::string MakeHierCacheKey(char kind, std::optional<size_t> sidx, bool is_rooted,
                             const lang::GenerateContext* gen_ctx, std::string_view pkg_ctx,
                             const std::vector<std::string>& hsegs,
                             std::string_view member_name) {
  std::string key = fmt::format("{}|{}|{}|{}|{}|", kind, sidx.value_or(SIZE_MAX),
                                is_rooted ? 1 : 0,
                                gen_ctx != nullptr ? gen_ctx->prefix : std::string{},
                                sidx.has_value() ? std::string_view{} : pkg_ctx);
  for (size_t i = 0u; i < hsegs.size(); ++i) {
    if (i > 0u) key.push_back('.');
    key += hsegs[i];
  }
  key.push_back('|');
  key += member_name;
  return key;
}

}  // namespace

bool Lowerer::IsHierHeadShadowed(const std::string& head, std::optional<size_t> sidx,
                                 const LocalFrameBuilder* fb) const {
  if (fb != nullptr && (fb->slot_by_name.contains(head) || fb->static_signals.contains(head) ||
                        fb->static_arrays.contains(head))) {
    return true;
  }
  if (current_class_.IsValid() && current_class_.Index() < design_.classes.size()) {
    const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
    if (cdef.field_index.contains(head) || cdef.static_fields.contains(head)) {
      return true;
    }
  }
  const bool has_scope = sidx.has_value() && *sidx < scopes_.size();
  if (has_scope &&
      (scopes_[*sidx].inout_aliases.contains(head) || LookupScopeSignal(*sidx, head).has_value() ||
       LookupScopeArray(*sidx, head).has_value())) {
    return true;
  }
  if (has_scope) {
    return false;
  }
  auto pkg_has_var = [&](const std::string& p) {
    const auto pit = pkg_signals_.find(p);
    return pit != pkg_signals_.end() && pit->second.contains(head);
  };
  const std::string eff_pkg =
      !current_pkg_ctx_.empty()
          ? current_pkg_ctx_
          : ((current_class_.IsValid() && current_class_.Index() < class_pkg_by_id_.size())
                 ? class_pkg_by_id_[current_class_.Index()]
                 : std::string{});
  if (!eff_pkg.empty() && pkg_has_var(eff_pkg)) {
    return true;
  }
  if (eff_pkg.empty() && pkg_has_var("$unit")) {
    return true;
  }
  if (ForEachLocalImportPkg(head, pkg_has_var, fb)) {
    return true;
  }
  if (!eff_pkg.empty()) {
    if (const auto iit = pkg_imports_by_pkg_.find(eff_pkg); iit != pkg_imports_by_pkg_.end()) {
      for (const lang::ImportDecl* imp : iit->second.imports) {
        if ((imp->symbol_name == "*" || imp->symbol_name == head) &&
            pkg_has_var(imp->package_name)) {
          return true;
        }
      }
    }
  } else {
    for (const lang::ImportDecl& imp : elab_.unit_imports) {
      if ((imp.symbol_name == "*" || imp.symbol_name == head) && pkg_has_var(imp.package_name)) {
        return true;
      }
    }
  }
  return false;
}

ScopeBinding Lowerer::ResolveHierOrIfaceMemberBinding(const lang::Expr& base_expr,
                                                      std::string_view member_name,
                                                      std::optional<size_t> sidx,
                                                      const LocalFrameBuilder* fb) const {
  if (clocking_index_size_ != design_.clockings.size()) {
    if (clocking_index_size_ > design_.clockings.size()) {
      clocking_by_scope_name_.clear();
      clocking_index_size_ = 0u;
    }
    for (; clocking_index_size_ < design_.clockings.size(); ++clocking_index_size_) {
      const ir::SimClockingBlock& cb = design_.clockings[clocking_index_size_];
      if (cb.owner_scope.IsValid() && !cb.name.empty())
        clocking_by_scope_name_[cb.owner_scope.raw].try_emplace(cb.name, clocking_index_size_);
    }
  }
  const HierCacheEpoch cur_epoch = CurrentHierCacheEpoch();
  if (hier_member_cache_epoch_ != cur_epoch) {
    hier_member_binding_cache_.clear();
    hier_member_cache_epoch_ = cur_epoch;
  }

  std::vector<std::string> hsegs;
  bool is_rooted = false;
  const bool has_hpath = CollectHierarchicalPath(base_expr, sidx, hsegs, is_rooted) && !hsegs.empty();
  const bool can_memoize =
      has_hpath && !current_class_.IsValid() && active_local_imports_ == nullptr &&
      (fb == nullptr || (fb->local_imports.empty() && !fb->slot_by_name.contains(hsegs[0]) &&
                         !fb->static_signals.contains(hsegs[0]) &&
                         !fb->static_arrays.contains(hsegs[0])));
  std::string cache_key;
  if (can_memoize) {
    cache_key =
        MakeHierCacheKey('B', sidx, is_rooted, active_gen_ctx_, current_pkg_ctx_, hsegs, member_name);
    if (const auto cit = hier_member_binding_cache_.find(cache_key);
        cit != hier_member_binding_cache_.end()) {
      if (cit->second.is_nonlocal) MarkNonLocalRef();
      return cit->second.binding;
    }
  }
  auto store_and_return = [&](ScopeBinding b, bool is_nonlocal) -> ScopeBinding {
    if (is_nonlocal) MarkNonLocalRef();
    if (can_memoize)
      hier_member_binding_cache_.emplace(std::move(cache_key), HierMemberCacheEntry{b, is_nonlocal});
    return b;
  };

  auto probe_scope = [&](const ScopeContext& tctx,
                         const std::string& key) -> std::optional<ScopeBinding> {
    if (const auto sid = tctx.FindDirectSignal(key); sid.has_value())
      return ScopeBinding{.signal = *sid, .type = tctx.FindDirectSignalType(key)};
    if (const auto aid = tctx.FindDirectArray(key); aid.has_value())
      return ScopeBinding{.array = *aid, .type = tctx.FindDirectArrayElemType(key)};
    if (const auto* st = tctx.FindDirectSignalType(key); st != nullptr)
      return ScopeBinding{.type = st};
    return std::nullopt;
  };

  const std::string member_key(member_name);
  auto probe_clocking_in_scope = [&](ScopeId owner_scope,
                                     std::string_view cb_name) -> std::optional<ScopeBinding> {
    if (!owner_scope.IsValid()) return std::nullopt;
    const auto sit = clocking_by_scope_name_.find(owner_scope.raw);
    if (sit == clocking_by_scope_name_.end()) return std::nullopt;
    const auto nit = sit->second.find(std::string(cb_name));
    if (nit == sit->second.end() || nit->second >= design_.clockings.size()) return std::nullopt;
    const ir::SimClockingBlock& cb = design_.clockings[nit->second];
    if (const auto msit = cb.signals.find(member_key); msit != cb.signals.end())
      return ScopeBinding{.signal = msit->second, .type = FindSignalType(msit->second)};
    return std::nullopt;
  };

  if (const auto* id = std::get_if<lang::IdentExpr>(&base_expr.node);
      id != nullptr && id->package_scope.empty() && id->scope_chain.empty() && sidx.has_value() &&
      *sidx < scopes_.size()) {
    if (const auto b = probe_clocking_in_scope(scopes_[*sidx].scope_id, id->name); b.has_value()) {
      return store_and_return(*b, false);
    }
  }

  if (const auto* mem = std::get_if<lang::MemberExpr>(&base_expr.node);
      mem != nullptr && mem->base != nullptr) {
    if (const auto target_sidx = ResolveHierarchicalScopeTarget(*mem->base, sidx, fb);
        target_sidx.has_value() && *target_sidx < scopes_.size()) {
      if (const auto b = probe_clocking_in_scope(scopes_[*target_sidx].scope_id, mem->member);
          b.has_value()) {
        return store_and_return(*b, false);
      }
    }
    if (const auto if_sidx = FindInterfaceScopeForExpr(*mem->base, sidx, fb);
        if_sidx.has_value() && *if_sidx < scopes_.size()) {
      if (const auto b = probe_clocking_in_scope(scopes_[*if_sidx].scope_id, mem->member);
          b.has_value()) {
        return store_and_return(*b, false);
      }
    }
    if (const auto* bix = std::get_if<lang::IndexExpr>(&mem->base->node);
        bix != nullptr && bix->base != nullptr && sidx.has_value() && *sidx < scopes_.size()) {
      if (const auto* aid = std::get_if<lang::IdentExpr>(&bix->base->node); aid != nullptr) {
        if (const auto ait = scopes_[*sidx].instance_arrays.find(aid->name);
            ait != scopes_[*sidx].instance_arrays.end() &&
            !ait->second.elem_scope_indices.empty()) {
          const size_t esidx = ait->second.elem_scope_indices[0];
          if (esidx < scopes_.size()) {
            if (const auto b = probe_clocking_in_scope(scopes_[esidx].scope_id, mem->member);
                b.has_value()) {
              return store_and_return(*b, false);
            }
          }
        }
      }
    }
    if (!ResolveVifInterfaceType(*mem->base, sidx, fb).empty()) {
      if (const auto vif_cb = LookupVifClocking(*mem->base, mem->member, member_name,
                                                ClockingLookupDir::kWrite, sidx, fb);
          vif_cb.has_value() && vif_cb->ir_cb != nullptr) {
        const auto& cb = *vif_cb->ir_cb;
        if (const auto sit = cb.signals.find(member_key); sit != cb.signals.end()) {
          return store_and_return(
              ScopeBinding{.signal = sit->second, .type = FindSignalType(sit->second)}, false);
        }
      }
    }
  }

  if (const auto if_sidx = FindInterfaceScopeForExpr(base_expr, sidx, fb);
      if_sidx.has_value() && *if_sidx < scopes_.size()) {
    if (const auto b = probe_scope(scopes_[*if_sidx], member_key); b.has_value()) {
      return store_and_return(*b, true);
    }
  }

  if (!has_hpath) {
    return {};
  }
  auto resolve_binding = [&](const ResolvedHierBase& rb) -> std::optional<ScopeBinding> {
    if (rb.scope_idx >= scopes_.size()) {
      return std::nullopt;
    }
    const std::string key = rb.gen_tail.empty() ? std::string(member_name)
                                                : (rb.gen_tail + "." + std::string(member_name));
    return probe_scope(scopes_[rb.scope_idx], key);
  };
  if (const auto found = SearchHierMember(
          scopes_, root_scope_indices_, active_gen_ctx_, sidx, hsegs, is_rooted, member_name,
          [&](const std::string& h) { return IsHierHeadShadowed(h, sidx, fb); }, resolve_binding);
      found.has_value()) {
    return store_and_return(*found, true);
  }
  return store_and_return({}, false);
}

std::optional<Result<ir::IrExprPtr>> Lowerer::TryLowerHierarchicalXmrExpr(
    const lang::MemberExpr& node, std::optional<size_t> sidx, const LocalFrameBuilder* fb,
    SourceLoc loc) const {
  if (node.base == nullptr) {
    return std::nullopt;
  }
  std::vector<std::string> hsegs;
  bool is_rooted = false;
  if (!CollectHierarchicalPath(*node.base, sidx, hsegs, is_rooted) || hsegs.empty()) {
    return std::nullopt;
  }

  auto resolve_in_base = [&](const ResolvedHierBase& rb) -> std::optional<ir::IrExprPtr> {
    const ScopeContext& tctx = scopes_[rb.scope_idx];
    const std::string key = rb.gen_tail.empty() ? node.member : (rb.gen_tail + "." + node.member);
    if (const auto ait = tctx.inout_aliases.find(key); ait != tctx.inout_aliases.end()) {
      return BuildInoutReadExpr(ait->second, loc);
    }
    if (const auto sid = tctx.FindDirectSignal(key); sid.has_value()) {
      return std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::SignalReadExpr{.signal = *sid}, .loc = loc});
    }
    if (const auto aid = tctx.FindDirectArray(key); aid.has_value()) {
      return std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::ArrayReadExpr{.array = *aid, .indices = {}}, .loc = loc});
    }
    if (const auto cit = tctx.child_scopes.find(key); cit != tctx.child_scopes.end()) {
      const ScopeContext& cctx = scopes_[cit->second];
      if (cctx.elab != nullptr && cctx.elab->is_interface) {
        return std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::ScopeHandleIrExpr{.interface_scope = cctx.scope_id}, .loc = loc});
      }
    }
    if (rb.gen_tail.empty() && tctx.elab != nullptr) {
      if (const auto* pv = tctx.elab->FindParam(node.member); pv != nullptr) {
        if (const auto* lv = std::get_if<Logic4>(pv)) {
          return std::make_unique<ir::IrExpr>(
              ir::IrExpr{.node = ir::ConstExpr{.value = *lv}, .loc = loc});
        }
        if (const auto* sv = std::get_if<std::string>(pv)) {
          return std::make_unique<ir::IrExpr>(
              ir::IrExpr{.node = ir::StringConstExpr{.value = *sv}, .loc = loc});
        }
        if (const auto* rv = std::get_if<double>(pv)) {
          return std::make_unique<ir::IrExpr>(ir::IrExpr{
              .node =
                  ir::ConstExpr{.value = Logic4::FromU64(64u, std::bit_cast<uint64_t>(*rv), false),
                                .is_real = true},
              .loc = loc});
        }
      }
    }
    return std::nullopt;
  };

  const HierCacheEpoch cur_epoch = CurrentHierCacheEpoch();
  if (hier_base_cache_epoch_ != cur_epoch) {
    hier_base_cache_.clear();
    hier_base_cache_epoch_ = cur_epoch;
  }
  const bool can_memoize =
      !current_class_.IsValid() && active_local_imports_ == nullptr &&
      (fb == nullptr || (fb->local_imports.empty() && !fb->slot_by_name.contains(hsegs[0]) &&
                         !fb->static_signals.contains(hsegs[0]) &&
                         !fb->static_arrays.contains(hsegs[0])));
  std::string cache_key;
  if (can_memoize) {
    cache_key =
        MakeHierCacheKey('E', sidx, is_rooted, active_gen_ctx_, current_pkg_ctx_, hsegs, node.member);
    if (const auto cit = hier_base_cache_.find(cache_key); cit != hier_base_cache_.end()) {
      if (!cit->second.has_value()) return std::nullopt;
      if (auto expr = resolve_in_base({cit->second->scope_idx, cit->second->gen_tail})) {
        MarkNonLocalRef(); return std::move(*expr);
      }
    }
  }
  std::optional<CachedHierBase> matched_base;
  auto wrap_expr = [&](const ResolvedHierBase& rb) -> std::optional<ir::IrExprPtr> {
    if (auto expr = resolve_in_base(rb)) {
      matched_base = CachedHierBase{rb.scope_idx, rb.gen_tail}; return expr;
    }
    return std::nullopt;
  };
  if (auto found = SearchHierMember(
          scopes_, root_scope_indices_, active_gen_ctx_, sidx, hsegs, is_rooted, node.member,
          [&](const std::string& h) { return IsHierHeadShadowed(h, sidx, fb); }, wrap_expr)) {
    if (can_memoize) hier_base_cache_.emplace(std::move(cache_key), std::move(matched_base));
    MarkNonLocalRef(); return std::move(*found);
  }
  if (can_memoize) hier_base_cache_.emplace(std::move(cache_key), std::nullopt);
  return std::nullopt;
}

std::optional<Result<ir::IrLvalue>> Lowerer::TryLowerHierarchicalXmrLvalue(
    const lang::MemberExpr& node, std::optional<size_t> sidx, const LocalFrameBuilder* fb,
    SourceLoc loc) const {
  (void)loc;
  if (node.base == nullptr) {
    return std::nullopt;
  }
  std::vector<std::string> hsegs;
  bool is_rooted = false;
  if (!CollectHierarchicalPath(*node.base, sidx, hsegs, is_rooted) || hsegs.empty()) {
    return std::nullopt;
  }

  auto resolve_lval = [&](const ResolvedHierBase& rb) -> std::optional<ir::IrLvalue> {
    const ScopeContext& tctx = scopes_[rb.scope_idx];
    const std::string key = rb.gen_tail.empty() ? node.member : (rb.gen_tail + "." + node.member);
    if (const auto ait = tctx.inout_aliases.find(key);
        ait != tctx.inout_aliases.end() && !ait->second.empty()) {
      if (ait->second.size() == 1u) {
        const InoutSlice& sl = ait->second[0];
        if (sl.phys_sig.IsValid() && sl.phys_sig.Index() < design_.signals.size()) {
          const ir::SimSignal& ps = design_.signals[sl.phys_sig.Index()];
          ir::OptionalBox<ir::BitSliceTarget> slice;
          if (sl.phys_lsb != 0u || sl.width != ps.width) {
            slice = ir::BitSliceTarget{.lsb = sl.phys_lsb, .width = sl.width};
          }
          return ir::IrLvalue{
              .target = ir::SignalLval{.signal = sl.phys_sig, .slice = std::move(slice)},
              .width = sl.width,
              .is_signed = ps.is_signed,
              .four_state = ps.four_state,
              .is_real = ps.is_real,
              .hvl_kind = ps.hvl_kind,
              .class_id = ps.class_id,
              .enum_id = ps.enum_id,
          };
        }
      } else {
        // Sort MSB-first by `child_lsb` descending for `ConcatLval` (matching BuildInoutReadExpr).
        std::vector<InoutSlice> sorted = ait->second;
        std::ranges::sort(sorted, [](const InoutSlice& a, const InoutSlice& b) {
          return a.child_lsb > b.child_lsb;
        });
        ir::ConcatLval cl;
        uint32_t total_w = 0u;
        for (const InoutSlice& sl : sorted) {
          if (!sl.phys_sig.IsValid() || sl.phys_sig.Index() >= design_.signals.size()) {
            return std::nullopt;
          }
          const ir::SimSignal& ps = design_.signals[sl.phys_sig.Index()];
          ir::OptionalBox<ir::BitSliceTarget> slice;
          if (sl.phys_lsb != 0u || sl.width != ps.width) {
            slice = ir::BitSliceTarget{.lsb = sl.phys_lsb, .width = sl.width};
          }
          cl.parts.push_back(ir::IrLvalue{
              .target = ir::SignalLval{.signal = sl.phys_sig, .slice = std::move(slice)},
              .width = sl.width,
              .is_signed = false,
              .four_state = ps.four_state,
          });
          total_w += sl.width;
        }
        return ir::IrLvalue{
            .target = std::move(cl), .width = total_w, .is_signed = false, .four_state = true};
      }
    }
    if (const auto sid = tctx.FindDirectSignal(key); sid.has_value()) {
      const ir::SimSignal& s = design_.signals[sid->Index()];
      return ir::IrLvalue{
          .target = ir::SignalLval{.signal = *sid, .slice = std::nullopt},
          .width = s.width,
          .is_signed = s.is_signed,
          .four_state = s.four_state,
          .is_real = s.is_real,
          .hvl_kind = s.hvl_kind,
          .class_id = s.class_id,
          .enum_id = s.enum_id,
      };
    }
    if (const auto aid = tctx.FindDirectArray(key); aid.has_value()) {
      const ir::SimArray& arr = design_.arrays[aid->Index()];
      return ir::IrLvalue{
          .target = std::make_unique<ir::ArrayLval>(
              ir::ArrayLval{.array = *aid, .indices = {}, .slice = std::nullopt}),
          .width = arr.elem_width,
          .is_signed = arr.elem_signed,
          .four_state = arr.elem_four_state,
      };
    }
    return std::nullopt;
  };

  const HierCacheEpoch cur_epoch = CurrentHierCacheEpoch();
  if (hier_base_cache_epoch_ != cur_epoch) {
    hier_base_cache_.clear();
    hier_base_cache_epoch_ = cur_epoch;
  }
  const bool can_memoize =
      !current_class_.IsValid() && active_local_imports_ == nullptr &&
      (fb == nullptr || (fb->local_imports.empty() && !fb->slot_by_name.contains(hsegs[0]) &&
                         !fb->static_signals.contains(hsegs[0]) &&
                         !fb->static_arrays.contains(hsegs[0])));
  std::string cache_key;
  if (can_memoize) {
    cache_key =
        MakeHierCacheKey('L', sidx, is_rooted, active_gen_ctx_, current_pkg_ctx_, hsegs, node.member);
    if (const auto cit = hier_base_cache_.find(cache_key); cit != hier_base_cache_.end()) {
      if (!cit->second.has_value()) return std::nullopt;
      if (auto lv = resolve_lval({cit->second->scope_idx, cit->second->gen_tail})) {
        MarkNonLocalRef(); return std::move(*lv);
      }
    }
  }
  std::optional<CachedHierBase> matched_base;
  auto wrap_lval = [&](const ResolvedHierBase& rb) -> std::optional<ir::IrLvalue> {
    if (auto lv = resolve_lval(rb)) {
      matched_base = CachedHierBase{rb.scope_idx, rb.gen_tail}; return lv;
    }
    return std::nullopt;
  };
  if (auto found = SearchHierMember(
          scopes_, root_scope_indices_, active_gen_ctx_, sidx, hsegs, is_rooted, node.member,
          [&](const std::string& h) { return IsHierHeadShadowed(h, sidx, fb); }, wrap_lval)) {
    if (can_memoize) hier_base_cache_.emplace(std::move(cache_key), std::move(matched_base));
    MarkNonLocalRef(); return std::move(*found);
  }
  if (can_memoize) hier_base_cache_.emplace(std::move(cache_key), std::nullopt);
  return std::nullopt;
}

size_t Lowerer::ComputeExprUnpackedRank(const lang::Expr& base, std::optional<size_t> sidx,
                                        const LocalFrameBuilder* fb) const {
  auto is_dyn_hvl = [](ir::HvlKind hk) noexcept {
    return hk == ir::HvlKind::kDynArray || hk == ir::HvlKind::kQueue ||
           hk == ir::HvlKind::kAssocArray;
  };
  auto signal_urank = [&](const ir::SimSignal& s) noexcept -> size_t {
    size_t r = (s.fixed_array_size > 0u || is_dyn_hvl(s.hvl_kind)) ? 1u : 0u;
    r += is_dyn_hvl(s.hvl_elem_kind) ? 1u : 0u;
    return r;
  };
  auto class_member_urank = [&](const ir::SimClassDef* cdef,
                                const std::string& mname) -> std::optional<size_t> {
    if (cdef == nullptr) {
      return std::nullopt;
    }
    if (const auto fit = cdef->field_index.find(mname);
        fit != cdef->field_index.end() && fit->second < cdef->fields.size()) {
      const ir::ClassFieldMeta& fm = cdef->fields[fit->second];
      if (!fm.unpacked_dims.empty()) {
        return fm.unpacked_dims.size();
      }
      if (fm.is_array || fm.fixed_array_size > 0u || is_dyn_hvl(fm.hvl_kind)) {
        return 1u + (is_dyn_hvl(fm.hvl_elem_kind) ? 1u : 0u);
      }
      return 0u;
    }
    if (const auto sit = cdef->static_fields.find(mname);
        sit != cdef->static_fields.end() && sit->second.IsValid() &&
        sit->second.Index() < design_.signals.size()) {
      return signal_urank(design_.signals[sit->second.Index()]);
    }
    return std::nullopt;
  };
  auto binding_urank = [&](const ScopeBinding& b) -> std::optional<size_t> {
    if (b.array.has_value()) {
      return design_.arrays[b.array->Index()].dims.size();
    }
    if (b.signal.has_value()) {
      return signal_urank(design_.signals[b.signal->Index()]);
    }
    if (b.type != nullptr) {
      return 0u;
    }
    return std::nullopt;
  };

  if (const auto* bmem = std::get_if<lang::MemberExpr>(&base.node);
      bmem != nullptr && bmem->base != nullptr) {
    const ir::SimClassDef* cdef = ResolveExprClassDef(*bmem->base, sidx, fb);
    if (cdef == nullptr) {
      cdef = InferClassDefOfExpr(*bmem->base, sidx, fb);
    }
    if (const auto r = class_member_urank(cdef, bmem->member); r.has_value()) {
      return *r;
    }
    if (const auto r =
            binding_urank(ResolveHierOrIfaceMemberBinding(*bmem->base, bmem->member, sidx, fb));
        r.has_value()) {
      return *r;
    }
    return 0u;
  }

  if (const auto* bid = std::get_if<lang::IdentExpr>(&base.node);
      bid != nullptr && bid->package_scope.empty() && bid->scope_chain.empty()) {
    if (fb != nullptr) {
      if (const auto lit = fb->slot_by_name.find(bid->name); lit != fb->slot_by_name.end()) {
        const ir::LocalSlotMeta& lm = (*fb->slots)[lit->second];
        size_t r = (lm.fixed_array_size > 0u || is_dyn_hvl(lm.hvl_kind)) ? 1u : 0u;
        r += is_dyn_hvl(lm.hvl_elem_kind) ? 1u : 0u;
        if (const auto dit = fb->slot_unpacked_dims.find(lit->second);
            dit != fb->slot_unpacked_dims.end()) {
          r = std::max<size_t>(r, dit->second);
        }
        return r;
      }
      if (const auto ait = fb->static_arrays.find(bid->name); ait != fb->static_arrays.end()) {
        return design_.arrays[ait->second.Index()].dims.size();
      }
      if (const auto sit = fb->static_signals.find(bid->name); sit != fb->static_signals.end()) {
        const ir::SimSignal& s = design_.signals[sit->second.Index()];
        size_t r = signal_urank(s);
        if (const auto dit = fb->static_sig_unpacked_dims.find(sit->second.raw);
            dit != fb->static_sig_unpacked_dims.end()) {
          r = std::max<size_t>(r, dit->second);
        }
        return r;
      }
    }
    if (current_class_.IsValid() && current_class_.Index() < design_.classes.size()) {
      if (const auto r = class_member_urank(&design_.classes[current_class_.Index()], bid->name);
          r.has_value()) {
        return *r;
      }
    }
    if (sidx.has_value()) {
      if (const auto aid = LookupFrameArray(*sidx, bid->name, fb); aid.has_value()) {
        return design_.arrays[aid->Index()].dims.size();
      }
      if (const auto r = binding_urank(LookupScopeBinding(*sidx, bid->name)); r.has_value()) {
        return *r;
      }
    }
  }
  return 0u;
}

}  // namespace svpp::frontend::detail
