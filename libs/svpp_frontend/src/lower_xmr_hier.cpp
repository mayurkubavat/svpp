/**
 * @file lower_xmr_hier.cpp
 * @brief Cross-module hierarchical reference (XMR) path resolution and expression/lvalue lowering.
 */
#include <fmt/format.h>

#include <algorithm>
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
      if (scopes[cur_s].signals.contains(qname) || scopes[cur_s].arrays.contains(qname) ||
          scopes[cur_s].inout_aliases.contains(qname) ||
          scopes[cur_s].child_scopes.contains(qname)) {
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

}  // namespace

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
    if (const auto sit = tctx.signals.find(key); sit != tctx.signals.end()) {
      return std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::SignalReadExpr{.signal = sit->second}, .loc = loc});
    }
    if (const auto arit = tctx.arrays.find(key); arit != tctx.arrays.end()) {
      return std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::ArrayReadExpr{.array = arit->second, .indices = {}}, .loc = loc});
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

  if (is_rooted) {
    for (const size_t r : root_scope_indices_) {
      if (scopes_[r].elab != nullptr && MatchesScopeName(*scopes_[r].elab, hsegs[0])) {
        if (const auto rb = WalkDownHierarchical(scopes_, r, hsegs, 1u, node.member);
            rb.has_value()) {
          if (auto found = resolve_in_base(*rb); found.has_value()) {
            return std::move(*found);
          }
        }
      }
    }
    return std::nullopt;
  }

  const bool has_scope = sidx.has_value() && *sidx < scopes_.size();

  // 1. Direct downward lookup from current scope (honoring active generate block prefix).
  if (has_scope) {
    const std::string_view active_pfx = (active_gen_ctx_ != nullptr)
                                            ? std::string_view(active_gen_ctx_->prefix)
                                            : std::string_view{};
    if (auto found =
            TryWalkFromGenPrefix(scopes_, *sidx, active_pfx, hsegs, node.member, resolve_in_base);
        found.has_value()) {
      return std::move(*found);
    }
  }

  // Avoid hijacking local/signal/class-field/package-var object member reads (`obj.field`,
  // `vif.sig`).
  const std::string& head = hsegs[0];
  auto head_shadowed = [&]() -> bool {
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
    if (has_scope &&
        (scopes_[*sidx].signals.contains(head) || scopes_[*sidx].arrays.contains(head) ||
         scopes_[*sidx].inout_aliases.contains(head) ||
         LookupScopeSignal(*sidx, head).has_value() || LookupScopeArray(*sidx, head).has_value())) {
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
      if (const auto pkgit = elab_.packages.find(eff_pkg);
          pkgit != elab_.packages.end() && pkgit->second != nullptr) {
        for (const lang::ModuleItem& item : pkgit->second->items) {
          if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node);
              imp != nullptr && (imp->symbol_name == "*" || imp->symbol_name == head) &&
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
  };
  if (head_shadowed()) {
    return std::nullopt;
  }

  // 2. IEEE 1800-2023 §23.8 upward hierarchical search through enclosing scopes.
  if (has_scope) {
    std::optional<size_t> walk = sidx;
    std::string_view prev_gen_pfx;
    for (uint32_t guard = 0u; guard < 128u && walk.has_value(); ++guard) {
      const ScopeContext& sc = scopes_[*walk];
      if (sc.elab != nullptr && MatchesScopeName(*sc.elab, head)) {
        if (const auto rb = WalkDownHierarchical(scopes_, *walk, hsegs, 1u, node.member);
            rb.has_value()) {
          if (auto found = resolve_in_base(*rb); found.has_value()) {
            return std::move(*found);
          }
        }
      }
      if (*walk != *sidx) {
        if (auto found = TryWalkFromGenPrefix(scopes_, *walk, prev_gen_pfx, hsegs, node.member,
                                              resolve_in_base);
            found.has_value()) {
          return std::move(*found);
        }
      }
      prev_gen_pfx =
          (sc.elab != nullptr) ? GenPrefixOfInstName(sc.elab->inst_name) : std::string_view{};
      walk = sc.parent_ctx_idx;
    }
  }

  // 3. IEEE 1800-2023 §23.6 rooted top-level module/instance lookup.
  for (const size_t r : root_scope_indices_) {
    if (scopes_[r].elab != nullptr && MatchesScopeName(*scopes_[r].elab, head)) {
      if (const auto rb = WalkDownHierarchical(scopes_, r, hsegs, 1u, node.member);
          rb.has_value()) {
        if (auto found = resolve_in_base(*rb); found.has_value()) {
          return std::move(*found);
        }
      }
    }
  }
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
          std::optional<ir::BitSliceTarget> slice;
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
          std::optional<ir::BitSliceTarget> slice;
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
    if (const auto sit = tctx.signals.find(key); sit != tctx.signals.end()) {
      const ir::SimSignal& s = design_.signals[sit->second.Index()];
      return ir::IrLvalue{
          .target = ir::SignalLval{.signal = sit->second, .slice = std::nullopt},
          .width = s.width,
          .is_signed = s.is_signed,
          .four_state = s.four_state,
          .is_real = s.is_real,
          .hvl_kind = s.hvl_kind,
          .class_id = s.class_id,
          .enum_id = s.enum_id,
      };
    }
    if (const auto arit = tctx.arrays.find(key); arit != tctx.arrays.end()) {
      const ir::SimArray& arr = design_.arrays[arit->second.Index()];
      return ir::IrLvalue{
          .target = ir::ArrayLval{.array = arit->second, .indices = {}, .slice = std::nullopt},
          .width = arr.elem_width,
          .is_signed = arr.elem_signed,
          .four_state = arr.elem_four_state,
      };
    }
    return std::nullopt;
  };

  if (is_rooted) {
    for (const size_t r : root_scope_indices_) {
      if (scopes_[r].elab != nullptr && MatchesScopeName(*scopes_[r].elab, hsegs[0])) {
        if (const auto rb = WalkDownHierarchical(scopes_, r, hsegs, 1u, node.member);
            rb.has_value()) {
          if (auto found = resolve_lval(*rb); found.has_value()) {
            return std::move(*found);
          }
        }
      }
    }
    return std::nullopt;
  }

  const bool has_scope = sidx.has_value() && *sidx < scopes_.size();

  if (has_scope) {
    const std::string_view active_pfx = (active_gen_ctx_ != nullptr)
                                            ? std::string_view(active_gen_ctx_->prefix)
                                            : std::string_view{};
    if (auto found =
            TryWalkFromGenPrefix(scopes_, *sidx, active_pfx, hsegs, node.member, resolve_lval);
        found.has_value()) {
      return std::move(*found);
    }
  }

  const std::string& head = hsegs[0];
  auto head_shadowed = [&]() -> bool {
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
    if (has_scope &&
        (scopes_[*sidx].signals.contains(head) || scopes_[*sidx].arrays.contains(head) ||
         scopes_[*sidx].inout_aliases.contains(head) ||
         LookupScopeSignal(*sidx, head).has_value() || LookupScopeArray(*sidx, head).has_value())) {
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
      if (const auto pkgit = elab_.packages.find(eff_pkg);
          pkgit != elab_.packages.end() && pkgit->second != nullptr) {
        for (const lang::ModuleItem& item : pkgit->second->items) {
          if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node);
              imp != nullptr && (imp->symbol_name == "*" || imp->symbol_name == head) &&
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
  };
  if (head_shadowed()) {
    return std::nullopt;
  }

  if (has_scope) {
    std::optional<size_t> walk = sidx;
    std::string_view prev_gen_pfx;
    for (uint32_t guard = 0u; guard < 128u && walk.has_value(); ++guard) {
      const ScopeContext& sc = scopes_[*walk];
      if (sc.elab != nullptr && MatchesScopeName(*sc.elab, head)) {
        if (const auto rb = WalkDownHierarchical(scopes_, *walk, hsegs, 1u, node.member);
            rb.has_value()) {
          if (auto found = resolve_lval(*rb); found.has_value()) {
            return std::move(*found);
          }
        }
      }
      if (*walk != *sidx) {
        if (auto found = TryWalkFromGenPrefix(scopes_, *walk, prev_gen_pfx, hsegs, node.member,
                                              resolve_lval);
            found.has_value()) {
          return std::move(*found);
        }
      }
      prev_gen_pfx =
          (sc.elab != nullptr) ? GenPrefixOfInstName(sc.elab->inst_name) : std::string_view{};
      walk = sc.parent_ctx_idx;
    }
  }

  for (const size_t r : root_scope_indices_) {
    if (scopes_[r].elab != nullptr && MatchesScopeName(*scopes_[r].elab, head)) {
      if (const auto rb = WalkDownHierarchical(scopes_, r, hsegs, 1u, node.member);
          rb.has_value()) {
        if (auto found = resolve_lval(*rb); found.has_value()) {
          return std::move(*found);
        }
      }
    }
  }
  return std::nullopt;
}

}  // namespace svpp::frontend::detail
