/**
 * @file lower_expr_index.cpp
 * @brief Indexed expression lowering for HVL containers, struct packed arrays, unpacked arrays, and
 * bit-selects.
 */
#include <fmt/format.h>

#include <algorithm>

#include "lower_internal.hpp"
#include "lower_pattern.hpp"

namespace svpp::frontend::detail {

Result<ir::IrExprPtr> Lowerer::LowerExprIndex(const lang::Expr& expr, const lang::IndexExpr& node,
                                              std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                              const std::string& pkg_ctx) {
  if (auto arr_h = TryLowerClockingOrArrayExpr(expr, sidx, fb, pkg_ctx); arr_h.has_value()) {
    return std::move(*arr_h);
  }
  auto is_hvl_coll = [](ir::HvlKind hk) {
    return hk == ir::HvlKind::kQueue || hk == ir::HvlKind::kDynArray ||
           hk == ir::HvlKind::kAssocArray || hk == ir::HvlKind::kFixedArrayRef ||
           hk == ir::HvlKind::kString;
  };
  // Index into locator result queue (`arr.min()[0]`, `arr.find(x) with (x>5)[0]`).
  if (std::holds_alternative<lang::CallExpr>(node.base->node) ||
      std::holds_alternative<lang::MemberExpr>(node.base->node)) {
    if (const auto* ce = std::get_if<lang::CallExpr>(&node.base->node); ce != nullptr) {
      if (auto am = TryLowerArrayMethodExpr(*ce, sidx, fb, pkg_ctx, node.base->loc);
          am.has_value()) {
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr he, std::move(*am));
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke, LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx));
        return std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::HvlIndexReadIrExpr{.handle_sig = SignalId::Invalid(),
                                           .local_slot = std::nullopt,
                                           .handle_expr = std::move(he),
                                           .kind = ir::HvlKind::kQueue,
                                           .key_expr = std::move(ke)},
            .loc = expr.loc,
        });
      }
    }
  }
  // Packed 2D or multi-dim unpacked array field indexing inside struct/union (`u.bytes[i]`,
  // `s.present[i][j]`, `obj.topo.present[r][c]`).
  if (auto sf_idx = TryLowerStructFieldIndexRead(expr, sidx, fb, pkg_ctx); sf_idx.has_value()) {
    return std::move(*sf_idx);
  }
  if (auto sc_idx = TryLowerStructContainerIndexRead(expr, node, sidx, fb, pkg_ctx);
      sc_idx.has_value()) {
    return std::move(*sc_idx);
  }
  // Class collection field read (`obj.arr[i]`, `obj.q[i]`, `obj.map[k]`).
  if (const auto* mem = std::get_if<lang::MemberExpr>(&node.base->node); mem != nullptr) {
    const ir::SimClassDef* cdef = ResolveExprClassDef(*mem->base, sidx, fb);
    if (cdef == nullptr) {
      cdef = InferClassDefOfExpr(*mem->base, sidx, fb);
    }
    if (cdef != nullptr) {
      if (const auto fit = cdef->field_index.find(mem->member);
          fit != cdef->field_index.end() &&
          (cdef->fields[fit->second].is_array || is_hvl_coll(cdef->fields[fit->second].hvl_kind))) {
        const ir::ClassFieldMeta& fm = cdef->fields[fit->second];
        const ir::HvlKind hk = is_hvl_coll(fm.hvl_kind) ? fm.hvl_kind : ir::HvlKind::kDynArray;
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr he, LowerExpr(*node.base, sidx, fb, nullptr, pkg_ctx));
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke, LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx));
        return std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::HvlIndexReadIrExpr{.handle_sig = SignalId::Invalid(),
                                           .local_slot = std::nullopt,
                                           .handle_expr = std::move(he),
                                           .kind = hk,
                                           .elem_kind = fm.hvl_elem_kind,
                                           .elem_is_real =
                                               fm.hvl_elem_is_real && fm.unpacked_dims.size() <= 1u,
                                           .key_expr = std::move(ke)},
            .loc = expr.loc,
        });
      }
      if (const auto sfit = cdef->static_fields.find(mem->member);
          sfit != cdef->static_fields.end() && sfit->second.IsValid() &&
          sfit->second.Index() < design_.signals.size() &&
          is_hvl_coll(design_.signals[sfit->second.Index()].hvl_kind)) {
        const ir::SimSignal& sig = design_.signals[sfit->second.Index()];
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke, LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx));
        return std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::HvlIndexReadIrExpr{.handle_sig = sfit->second,
                                           .local_slot = std::nullopt,
                                           .kind = sig.hvl_kind,
                                           .elem_kind = sig.hvl_elem_kind,
                                           .elem_is_real = sig.hvl_elem_is_real,
                                           .key_expr = std::move(ke)},
            .loc = expr.loc,
        });
      }
    }
    if (auto xmr = TryLowerHierarchicalXmrExpr(*mem, sidx, fb, node.base->loc); xmr.has_value()) {
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr xmr_e, std::move(*xmr));
      if (const auto* sr = std::get_if<ir::SignalReadExpr>(&xmr_e->node); sr != nullptr) {
        const ir::SimSignal& sig = design_.signals[sr->signal.Index()];
        if (is_hvl_coll(sig.hvl_kind)) {
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke,
                                LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx));
          return std::make_unique<ir::IrExpr>(ir::IrExpr{
              .node = ir::HvlIndexReadIrExpr{.handle_sig = sr->signal,
                                             .local_slot = std::nullopt,
                                             .kind = sig.hvl_kind,
                                             .elem_kind = sig.hvl_elem_kind,
                                             .elem_is_real = sig.hvl_elem_is_real,
                                             .key_expr = std::move(ke)},
              .loc = expr.loc,
          });
        }
      }
    }
  }
  if (const auto* aid = std::get_if<lang::IdentExpr>(&node.base->node); aid != nullptr) {
    // Class-scoped static collection read (`Class#(T)::m_db[key]`).
    if (!aid->scope_chain.empty() || !aid->package_scope.empty()) {
      SVPP_RETURN_IF_ERROR(CheckClassScope(*aid, sidx, node.base->loc));
      if (auto slv = TryLowerScopedStaticLval(*aid, sidx); slv.has_value()) {
        if (const auto cid = ResolveScopedClassTarget(*aid, sidx, node.base->loc); cid.has_value())
          SVPP_RETURN_IF_ERROR(CheckFieldAccess(design_.classes[cid->Index()], aid->name, expr.loc));
        if (const auto* sl = std::get_if<ir::SignalLval>(&slv->target);
            sl != nullptr && is_hvl_coll(design_.signals[sl->signal.Index()].hvl_kind)) {
          const ir::SimSignal& sig = design_.signals[sl->signal.Index()];
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke, LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx));
          return std::make_unique<ir::IrExpr>(ir::IrExpr{
              .node = ir::HvlIndexReadIrExpr{.handle_sig = sl->signal, .local_slot = std::nullopt,
                                             .kind = sig.hvl_kind, .elem_kind = sig.hvl_elem_kind,
                                             .elem_is_real = sig.hvl_elem_is_real, .key_expr = std::move(ke)},
              .loc = expr.loc});
        }
      }
    }
    // Local/formal parameter HVL collection read (`q[i]`, `dyn[i]`, `map[k]`, `s[i]`)
    // shadows class static and instance fields (IEEE 1800-2023 §23.9).
    if (fb != nullptr && aid->scope_chain.empty() && aid->package_scope.empty()) {
      if (const auto lit = fb->slot_by_name.find(aid->name); lit != fb->slot_by_name.end()) {
        const ir::LocalSlotMeta& lmeta = (*fb->slots)[lit->second];
        if (is_hvl_coll(lmeta.hvl_kind)) {
          // hvl_elem_kind tracks nested containers or scalar handles. Fall back to the local's
          // resolved element type when not already recorded on the slot metadata.
          auto elem_kind = lmeta.hvl_elem_kind;
          if (elem_kind == ir::HvlKind::kNone && lmeta.unpacked_dims.size() >= 2u) {
            elem_kind = lmeta.unpacked_dims[1].kind;
          }
          if (const auto type = fb->type_by_name.find(aid->name);
              elem_kind == ir::HvlKind::kNone && lmeta.hvl_kind != ir::HvlKind::kString &&
              type != fb->type_by_name.end()) {
            const ir::HvlKind leaf_hk = ClassifyHvlKind(type->second, {}, sidx);
            if (IsScalarHandleHvlKind(leaf_hk)) {
              elem_kind = leaf_hk;
            }
          }
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke,
                                LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx));
          return std::make_unique<ir::IrExpr>(ir::IrExpr{
              .node = ir::HvlIndexReadIrExpr{.handle_sig = SignalId::Invalid(),
                                             .local_slot = lit->second,
                                             .kind = lmeta.hvl_kind,
                                             .elem_kind = elem_kind,
                                             .elem_is_real = lmeta.hvl_elem_is_real,
                                             .key_expr = std::move(ke)},
              .loc = expr.loc,
          });
        }
      }
      if (const auto stit = fb->static_signals.find(aid->name);
          stit != fb->static_signals.end() &&
          is_hvl_coll(design_.signals[stit->second.Index()].hvl_kind)) {
        const ir::SimSignal& sig = design_.signals[stit->second.Index()];
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke, LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx));
        return std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::HvlIndexReadIrExpr{.handle_sig = stit->second,
                                           .kind = sig.hvl_kind,
                                           .elem_kind = sig.hvl_elem_kind,
                                           .elem_is_real = sig.hvl_elem_is_real,
                                           .key_expr = std::move(ke)},
            .loc = expr.loc,
        });
      }
      if (const auto lsp = fb->local_str_params.find(aid->name);
          lsp != fb->local_str_params.end()) {
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke, LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx));
        return std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::HvlIndexReadIrExpr{.handle_sig = SignalId::Invalid(),
                                           .local_slot = std::nullopt,
                                           .handle_expr = std::make_unique<ir::IrExpr>(ir::IrExpr{
                                               .node = ir::StringConstExpr{.value = lsp->second},
                                               .loc = node.base->loc}),
                                           .kind = ir::HvlKind::kString,
                                           .key_expr = std::move(ke)},
            .loc = expr.loc,
        });
      }
    }
    if (aid->package_scope.empty() && aid->scope_chain.empty()) {
      if (const auto lsid = LookupLocalImportHvlSignal(aid->name, fb); lsid.has_value()) {
        const ir::SimSignal& sig = design_.signals[lsid->Index()];
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke, LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx));
        return std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::HvlIndexReadIrExpr{.handle_sig = *lsid,
                                           .local_slot = std::nullopt,
                                           .kind = sig.hvl_kind,
                                           .elem_kind = sig.hvl_elem_kind,
                                           .elem_is_real = sig.hvl_elem_is_real,
                                           .key_expr = std::move(ke)},
            .loc = expr.loc,
        });
      }
    }
    if (aid->package_scope.empty() && aid->scope_chain.empty() && current_class_.IsValid()) {
      const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
      if (const auto sfit = cdef.static_fields.find(aid->name);
          sfit != cdef.static_fields.end() &&
          is_hvl_coll(design_.signals[sfit->second.Index()].hvl_kind)) {
        const ir::SimSignal& sig = design_.signals[sfit->second.Index()];
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke, LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx));
        return std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::HvlIndexReadIrExpr{.handle_sig = sfit->second,
                                           .local_slot = std::nullopt,
                                           .kind = sig.hvl_kind,
                                           .elem_kind = sig.hvl_elem_kind,
                                           .elem_is_real = sig.hvl_elem_is_real,
                                           .key_expr = std::move(ke)},
            .loc = expr.loc,
        });
      }
      if (const auto fit = cdef.field_index.find(aid->name);
          fit != cdef.field_index.end() &&
          (cdef.fields[fit->second].is_array || is_hvl_coll(cdef.fields[fit->second].hvl_kind))) {
        const ir::ClassFieldMeta& fm = cdef.fields[fit->second];
        const ir::HvlKind hk = is_hvl_coll(fm.hvl_kind) ? fm.hvl_kind : ir::HvlKind::kDynArray;
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr he, LowerExpr(*node.base, sidx, fb, nullptr, pkg_ctx));
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke, LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx));
        return std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::HvlIndexReadIrExpr{.handle_sig = SignalId::Invalid(),
                                           .local_slot = std::nullopt,
                                           .handle_expr = std::move(he),
                                           .kind = hk,
                                           .elem_kind = fm.hvl_elem_kind,
                                           .elem_is_real =
                                               fm.hvl_elem_is_real && fm.unpacked_dims.size() <= 1u,
                                           .key_expr = std::move(ke)},
            .loc = expr.loc,
        });
      }
    }
  }
  // HVL collection read (`q[i]`, `q[$]`, `dyn[i]`, `map[k]`).
  if (const auto* hid = std::get_if<lang::IdentExpr>(&node.base->node); hid != nullptr) {
    if (sidx.has_value() && hid->package_scope.empty() && hid->scope_chain.empty()) {
      if (const ScopeBinding b = LookupScopeBinding(*sidx, hid->name); b.signal.has_value()) {
        const ir::SimSignal& sig = design_.signals[b.signal->Index()];
        if (is_hvl_coll(sig.hvl_kind)) {
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke,
                                LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx));
          return std::make_unique<ir::IrExpr>(ir::IrExpr{
              .node = ir::HvlIndexReadIrExpr{.handle_sig = *b.signal,
                                             .local_slot = std::nullopt,
                                             .kind = sig.hvl_kind,
                                             .elem_kind = sig.hvl_elem_kind,
                                             .elem_is_real = sig.hvl_elem_is_real,
                                             .key_expr = std::move(ke)},
              .loc = expr.loc,
          });
        }
      }
    }
    if (!HasInnerNonPackageBinding(*hid, sidx, fb)) {
      if (auto plv = TryLowerPackageVarLval(*hid, sidx, node.base->loc); plv.has_value()) {
        if (const auto* sl = std::get_if<ir::SignalLval>(&plv->target);
            sl != nullptr && is_hvl_coll(design_.signals[sl->signal.Index()].hvl_kind)) {
          const ir::SimSignal& sig = design_.signals[sl->signal.Index()];
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke,
                                LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx));
          return std::make_unique<ir::IrExpr>(ir::IrExpr{
              .node = ir::HvlIndexReadIrExpr{.handle_sig = sl->signal,
                                             .local_slot = std::nullopt,
                                             .kind = sig.hvl_kind,
                                             .elem_kind = sig.hvl_elem_kind,
                                             .elem_is_real = sig.hvl_elem_is_real,
                                             .key_expr = std::move(ke)},
              .loc = expr.loc,
          });
        }
      }
    }
    if (auto sv = EvalStaticString(*node.base, sidx.value_or(scopes_.size()), fb); sv.has_value()) {
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke, LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx));
      return std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::HvlIndexReadIrExpr{.handle_sig = SignalId::Invalid(),
                                         .local_slot = std::nullopt,
                                         .handle_expr = std::make_unique<ir::IrExpr>(ir::IrExpr{
                                             .node = ir::StringConstExpr{.value = std::move(*sv)},
                                             .loc = node.base->loc}),
                                         .kind = ir::HvlKind::kString,
                                         .key_expr = std::move(ke)},
          .loc = expr.loc,
      });
    }
  }
  // Collect chained indices (`lane_hold[io][d][l][n]`, `grid[r][c]`, `sib_inst.arr[x][y]`).
  std::vector<const lang::Expr*> idxs;
  const lang::Expr* base = &expr;
  while (const auto* inner = std::get_if<lang::IndexExpr>(&base->node)) {
    idxs.push_back(inner->index.get());
    base = inner->base.get();
  }
  std::ranges::reverse(idxs);
  // Multi-dimensional unpacked class field read (`lane_hold[io][d][l][n]`,
  // `obj.lane_hold[io][d][l][n]`, with optional trailing string/packed-bit select).
  if (idxs.size() >= 2u) {
    const ir::ClassFieldMeta* fm = nullptr;
    if (const auto* bid = std::get_if<lang::IdentExpr>(&base->node);
        bid != nullptr && bid->scope_chain.empty() && bid->package_scope.empty()) {
      const bool shadowed = fb != nullptr && (fb->slot_by_name.contains(bid->name) ||
                                              fb->static_signals.contains(bid->name) ||
                                              fb->static_arrays.contains(bid->name));
      if (!shadowed && current_class_.IsValid() &&
          current_class_.Index() < design_.classes.size()) {
        const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
        if (!cdef.static_fields.contains(bid->name)) {
          if (const auto fit = cdef.field_index.find(bid->name); fit != cdef.field_index.end()) {
            fm = &cdef.fields[fit->second];
          }
        }
      }
    } else if (const auto* bmem = std::get_if<lang::MemberExpr>(&base->node);
               bmem != nullptr && bmem->base != nullptr) {
      const ir::SimClassDef* cdef = ResolveExprClassDef(*bmem->base, sidx, fb);
      if (cdef == nullptr) {
        cdef = InferClassDefOfExpr(*bmem->base, sidx, fb);
      }
      if (cdef != nullptr) {
        if (const auto fit = cdef->field_index.find(bmem->member); fit != cdef->field_index.end()) {
          fm = &cdef->fields[fit->second];
        }
      }
    }
    if (fm != nullptr && fm->unpacked_dims.size() >= 2u) {
      const size_t n_unpacked = fm->unpacked_dims.size();
      const size_t n_hvl = std::min(idxs.size(), n_unpacked);
      ir::HvlKind leaf_elem_hk = ir::HvlKind::kNone;
      if (fm->class_id.IsValid()) {
        leaf_elem_hk = ir::HvlKind::kClassObject;
      } else if (fm->covergroup_id.has_value()) {
        leaf_elem_hk = ir::HvlKind::kCovergroup;
      } else if (fm->owner_class.IsValid() && fm->owner_class.Index() < class_field_types_.size()) {
        if (const auto cfit = class_field_types_[fm->owner_class.Index()].find(fm->name);
            cfit != class_field_types_[fm->owner_class.Index()].end()) {
          const ir::HvlKind lhk = ClassifyHvlKind(cfit->second, {}, sidx);
          if (IsScalarHandleHvlKind(lhk)) {
            leaf_elem_hk = lhk;
          }
        }
      }
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr cur, LowerExpr(*base, sidx, fb, nullptr, pkg_ctx));
      for (size_t d = 0u; d < n_hvl; ++d) {
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke, LowerExpr(*idxs[d], sidx, fb, nullptr, pkg_ctx));
        const ir::HvlKind next_hk =
            (d + 1u < n_unpacked) ? fm->unpacked_dims[d + 1u].kind : leaf_elem_hk;
        cur = std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::HvlIndexReadIrExpr{.handle_sig = SignalId::Invalid(),
                                           .local_slot = std::nullopt,
                                           .handle_expr = std::move(cur),
                                           .kind = fm->unpacked_dims[d].kind,
                                           .elem_kind = next_hk,
                                           .elem_is_real =
                                               (d + 1u == n_unpacked) && fm->hvl_elem_is_real,
                                           .key_expr = std::move(ke)},
            .loc = expr.loc,
        });
      }
      if (idxs.size() > n_unpacked) {
        if (fm->hvl_elem_is_string && idxs.size() == n_unpacked + 1u) {
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke,
                                LowerExpr(*idxs[n_unpacked], sidx, fb, nullptr, pkg_ctx));
          cur = std::make_unique<ir::IrExpr>(ir::IrExpr{
              .node = ir::HvlIndexReadIrExpr{.handle_sig = SignalId::Invalid(),
                                             .local_slot = std::nullopt,
                                             .handle_expr = std::move(cur),
                                             .kind = ir::HvlKind::kString,
                                             .elem_kind = ir::HvlKind::kNone,
                                             .key_expr = std::move(ke)},
              .loc = expr.loc,
          });
        } else {
          if (fm->hvl_elem_is_real || IsRealOperand(*cur, fb)) {
            return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                               "packed select on a real is illegal", expr.loc));
          }
          for (size_t d = n_unpacked; d < idxs.size(); ++d) {
            SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr bit_e,
                                  LowerExpr(*idxs[d], sidx, fb, nullptr, pkg_ctx));
            if (IsRealOperand(*bit_e, fb)) {
              return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                                 "real index is illegal in a packed select",
                                                 idxs[d]->loc));
            }
            cur = std::make_unique<ir::IrExpr>(ir::IrExpr{
                .node =
                    ir::SliceIrExpr{.base = std::move(cur),
                                    .lsb_expr = std::move(bit_e),
                                    .width = 1,
                                    .result_signed = false,
                                    .base_lsb = (d == n_unpacked) ? fm->elem_lsb : 0,
                                    .base_descending =
                                        (d == n_unpacked) ? (fm->elem_msb >= fm->elem_lsb) : true,
                                    .raw_zero_based = false,
                                    .four_state = fm->four_state},
                .loc = expr.loc,
            });
          }
        }
      }
      return cur;
    }
  }
  // Nested HVL collection read (`all[aa_iter][q_iter]`, `q3[i][j][k]`, `obj.m_q[key][i]`).
  if (std::holds_alternative<lang::IndexExpr>(node.base->node)) {
    size_t idx_depth = 1u;
    const lang::Expr* root_e = node.base.get();
    while (const auto* nix = root_e ? std::get_if<lang::IndexExpr>(&root_e->node) : nullptr) {
      if (!nix->base) {
        break;
      }
      ++idx_depth;
      root_e = nix->base.get();
    }
    ir::HvlKind nested_hk = ir::HvlKind::kNone;
    size_t total_udims = 0u;
    auto dim_to_hvl = [](lang::RangeDim::Kind k) noexcept {
      return (k == lang::RangeDim::Kind::kQueue)         ? ir::HvlKind::kQueue
             : (k == lang::RangeDim::Kind::kAssociative) ? ir::HvlKind::kAssocArray
                                                         : ir::HvlKind::kDynArray;
    };
    ir::HvlKind next_hk = nested_hk;
    ir::HvlKind leaf_hk = ir::HvlKind::kNone;
    bool elem_is_real = false;
    auto inspect_class_field = [&](const ir::SimClassDef& cdef, const std::string& nm) {
      if (const auto fit = cdef.field_index.find(nm); fit != cdef.field_index.end()) {
        const auto& fm = cdef.fields[fit->second];
        nested_hk = next_hk = fm.hvl_elem_kind;
        total_udims = fm.unpacked_dims.size();
        elem_is_real = fm.hvl_elem_is_real;
        if (idx_depth <= total_udims)
          nested_hk = fm.unpacked_dims[idx_depth - 1u].kind;
        if (idx_depth < total_udims)
          next_hk = fm.unpacked_dims[idx_depth].kind;
        if (fm.class_id.IsValid())
          leaf_hk = ir::HvlKind::kClassObject;
        else if (fm.covergroup_id.has_value())
          leaf_hk = ir::HvlKind::kCovergroup;
      }
    };
    auto apply_udims = [&](const std::vector<ir::ClassFieldDim>& udims) {
      if (udims.empty()) return;
      total_udims = std::max(total_udims, udims.size());
      if (idx_depth <= udims.size()) nested_hk = udims[idx_depth - 1u].kind;
      if (idx_depth < udims.size()) next_hk = udims[idx_depth].kind;
    };
    auto apply_sig_meta = [&](SignalId sid) {
      const auto& sig = design_.signals[sid.Index()];
      nested_hk = next_hk = sig.hvl_elem_kind, elem_is_real = sig.hvl_elem_is_real;
      if (sig.class_id.IsValid()) leaf_hk = ir::HvlKind::kClassObject;
      else if (sig.covergroup_id.has_value()) leaf_hk = ir::HvlKind::kCovergroup;
      if (const auto dit = sig_unpacked_dim_count_.find(sid.raw); dit != sig_unpacked_dim_count_.end())
        total_udims = std::max<size_t>(total_udims, dit->second);
      if (const auto uit = design_.signal_unpacked_dims.find(sid.raw);
          uit != design_.signal_unpacked_dims.end())
        apply_udims(uit->second);
    };
    if (const auto* outer_id = root_e ? std::get_if<lang::IdentExpr>(&root_e->node) : nullptr;
        outer_id != nullptr) {
      const bool unqual = outer_id->scope_chain.empty() && outer_id->package_scope.empty();
      if (unqual && fb != nullptr) {
        if (const auto lit = fb->slot_by_name.find(outer_id->name); lit != fb->slot_by_name.end()) {
          const auto& lm = (*fb->slots)[lit->second];
          nested_hk = next_hk = lm.hvl_elem_kind, elem_is_real = lm.hvl_elem_is_real;
          if (lm.class_id.IsValid()) leaf_hk = ir::HvlKind::kClassObject;
          else if (lm.covergroup_id.has_value()) leaf_hk = ir::HvlKind::kCovergroup;
          if (const auto dit = fb->slot_unpacked_dims.find(lit->second);
              dit != fb->slot_unpacked_dims.end())
            total_udims = dit->second;
          apply_udims(lm.unpacked_dims);
          if (nested_hk == ir::HvlKind::kNone && total_udims >= 2u &&
              (lm.hvl_kind == ir::HvlKind::kDynArray ||
               lm.hvl_kind == ir::HvlKind::kFixedArrayRef)) {
            nested_hk = next_hk = ir::HvlKind::kDynArray;
          }
        } else if (const auto stit = fb->static_signals.find(outer_id->name);
                   stit != fb->static_signals.end()) {
          if (const auto dit = fb->static_sig_unpacked_dims.find(stit->second.raw);
              dit != fb->static_sig_unpacked_dims.end())
            total_udims = dit->second;
          apply_sig_meta(stit->second);
        }
      }
      if (unqual && nested_hk == ir::HvlKind::kNone && current_class_.IsValid()) {
        const auto& cdef = design_.classes[current_class_.Index()];
        inspect_class_field(cdef, outer_id->name);
        if (nested_hk == ir::HvlKind::kNone) {
          if (const auto sfit = cdef.static_fields.find(outer_id->name);
              sfit != cdef.static_fields.end())
            apply_sig_meta(sfit->second);
        }
      }
      if (!unqual && nested_hk == ir::HvlKind::kNone) {
        if (const auto ssid = LookupScopedStaticHvlSignal(*outer_id, sidx); ssid.has_value())
          apply_sig_meta(*ssid);
      }
      if (unqual && nested_hk == ir::HvlKind::kNone && sidx.has_value()) {
        if (const auto sid = LookupScopeSignal(*sidx, outer_id->name); sid.has_value()) {
          const auto& sig = design_.signals[sid->Index()];
          apply_sig_meta(*sid);
          if (leaf_hk == ir::HvlKind::kNone) {
            if (const auto* st = LookupScopeSignalType(*sidx, sig.name); st != nullptr)
              leaf_hk = ClassifyHvlKind(*st, {}, sidx);
          }
          if (scopes_[*sidx].elab != nullptr && !design_.signal_unpacked_dims.contains(sid->raw)) {
            for (const lang::ElaboratedSignal& es : scopes_[*sidx].elab->Signals()) {
              if (es.name == sig.name) {
                const size_t n1 = es.unpacked_dims.size(), n2 = es.type.unpacked_dims.size();
                total_udims = std::max(total_udims, n1 + n2);
                auto dk = [&](size_t i) {
                  return dim_to_hvl(i < n1 ? es.unpacked_dims[i].kind
                                           : es.type.unpacked_dims[i - n1].kind);
                };
                if (idx_depth <= n1 + n2) nested_hk = dk(idx_depth - 1u);
                if (idx_depth < n1 + n2) next_hk = dk(idx_depth);
                break;
              }
            }
          }
        }
      }
      if (nested_hk == ir::HvlKind::kNone && !HasInnerNonPackageBinding(*outer_id, sidx, fb)) {
        if (const auto psid = LookupPackageGlobalSignal(*outer_id, sidx, fb, root_e->loc);
            psid.has_value())
          apply_sig_meta(*psid);
      }
    } else if (const auto* omem = root_e ? std::get_if<lang::MemberExpr>(&root_e->node) : nullptr;
               omem != nullptr && omem->base != nullptr) {
      if (const ir::SimClassDef* cdef = InferClassDefOfExpr(*omem->base, sidx, fb);
          cdef != nullptr) {
        inspect_class_field(*cdef, omem->member);
      }
    }
    const bool depth_in_bounds =
        (total_udims > 0u) ? (idx_depth <= total_udims) : (idx_depth == 2u);
    if (IsContainerHvlKind(nested_hk) && depth_in_bounds) {
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr he, LowerExpr(*node.base, sidx, fb, nullptr, pkg_ctx));
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke, LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx));
      const bool more_nested = (total_udims > idx_depth);
      const ir::HvlKind out_ek =
          more_nested ? next_hk : (IsScalarHandleHvlKind(leaf_hk) ? leaf_hk : ir::HvlKind::kNone);
      return std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::HvlIndexReadIrExpr{.handle_sig = SignalId::Invalid(),
                                         .local_slot = std::nullopt,
                                         .handle_expr = std::move(he),
                                         .kind = nested_hk,
                                         .elem_kind = out_ek,
                                         .elem_is_real = !more_nested && elem_is_real,
                                         .key_expr = std::move(ke)},
          .loc = expr.loc,
      });
    }
  }
  std::optional<ArrayId> arr_id;
  if (const auto* bid = std::get_if<lang::IdentExpr>(&base->node); bid != nullptr) {
    if (sidx.has_value() && bid->package_scope.empty() && bid->scope_chain.empty()) {
      arr_id = LookupFrameArray(*sidx, bid->name, fb);
    }
    if (!arr_id.has_value() && !HasInnerNonPackageBinding(*bid, sidx, fb)) {
      arr_id = LookupPackageArray(*bid, sidx, fb);
    }
  } else if (const auto* bmem = std::get_if<lang::MemberExpr>(&base->node); bmem != nullptr) {
    if (auto xmr = TryLowerHierarchicalXmrExpr(*bmem, sidx, fb, base->loc); xmr.has_value()) {
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr xmr_e, std::move(*xmr));
      if (const auto* ar = std::get_if<ir::ArrayReadExpr>(&xmr_e->node);
          ar != nullptr && ar->indices.empty() && ar->array.IsValid() &&
          ar->array.Index() < design_.arrays.size())
        arr_id = ar->array;
    }
    if (!arr_id.has_value()) {
      if (auto if_arr = TryLowerIfaceMemberArrayIndexExpr(*bmem, idxs, sidx, fb, pkg_ctx, expr.loc))
        return std::move(*if_arr);
    }
  }
  if (arr_id.has_value()) {
    const ir::SimArray& arr = design_.arrays[arr_id->Index()];
    const size_t ndims = arr.dims.size();
    if (idxs.size() == ndims) {
      std::vector<ir::IrExprPtr> ir_idxs;
      for (size_t d = 0; d < ndims; ++d) {
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ie, LowerExpr(*idxs[d], sidx, fb, nullptr, pkg_ctx));
        ir_idxs.push_back(std::move(ie));
      }
      return std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::ArrayReadExpr{.array = *arr_id, .indices = std::move(ir_idxs)},
          .loc = expr.loc,
      });
    }
    if (!idxs.empty() && idxs.size() < ndims) {
      std::vector<ir::IrExprPtr> ir_idxs;
      ir_idxs.reserve(idxs.size());
      for (const lang::Expr* ix : idxs) {
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ie, LowerExpr(*ix, sidx, fb, nullptr, pkg_ctx));
        ir_idxs.push_back(std::move(ie));
      }
      return std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::ArrayReadExpr{.array = *arr_id, .indices = std::move(ir_idxs)},
          .loc = expr.loc,
      });
    }
  }
  if (auto ca_r = TryLowerSingleEvalConstArrayIndex(node, sidx, fb, pkg_ctx, expr.loc))
    return std::move(*ca_r);
  if (auto p2d = TryLower2dPackedOrArrayParamRval(node, sidx, fb, pkg_ctx, expr.loc))
    return std::move(*p2d);
  // Bit-select on a packed vector (`target[i]`, `r[0]`, `gnt[0]`).
  return LowerPackedBitSelect(node, sidx, fb, pkg_ctx, expr.loc);
}

ir::IrExprPtr Lowerer::BuildPackedBitLsbExpr(ir::IrExprPtr base_idx, const OuterPackedDim& dim,
                                             int64_t elem_off, SourceLoc loc) const {
  ir::IrExprPtr phys = std::make_unique<ir::IrExpr>(ir::IrExpr{
      .node = ir::CastIrExpr{.target_width = 64u,
                             .target_signed = true,
                             .self_determined_operand = true,
                             .operand = std::move(base_idx)},
      .loc = loc,
  });
  if (dim.dim_descending) {
    const int64_t net_off = elem_off - static_cast<int64_t>(dim.dim_lsb);
    if (net_off != 0) {
      phys = std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kAdd,
                                   .lhs = std::move(phys),
                                   .rhs = MakeConstI64(net_off, loc)},
          .loc = loc,
      });
    }
  } else {
    const int64_t anchor = static_cast<int64_t>(dim.dim_lsb) - elem_off;
    phys = std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kSub,
                                 .lhs = MakeConstI64(anchor, loc),
                                 .rhs = std::move(phys)},
        .loc = loc,
    });
  }
  if (dim.elem_width > 1u) {
    phys = std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kMul,
                                 .lhs = std::move(phys),
                                 .rhs = MakeConstI64(static_cast<int64_t>(dim.elem_width), loc)},
        .loc = loc,
    });
  }
  return phys;
}

const ir::SimClassDef* Lowerer::ResolveIndexExprClassDef(const lang::IndexExpr& idx,
                                                         std::optional<size_t> sidx,
                                                         const LocalFrameBuilder* fb) const {
  auto cls_by_id = [&](ClassId cid) -> const ir::SimClassDef* {
    return (cid.IsValid() && cid.Index() < design_.classes.size()) ? &design_.classes[cid.Index()]
                                                                   : nullptr;
  };
  auto resolve_elem = [&](ir::HvlKind hk, ClassId cid) -> const ir::SimClassDef* {
    return (hk == ir::HvlKind::kQueue || hk == ir::HvlKind::kDynArray ||
            hk == ir::HvlKind::kAssocArray)
               ? cls_by_id(cid)
               : nullptr;
  };
  auto resolve_sim_arr = [&](ArrayId aid, size_t depth) -> const ir::SimClassDef* {
    if (!aid.IsValid() || aid.Index() >= design_.arrays.size()) {
      return nullptr;
    }
    const ir::SimArray& arr = design_.arrays[aid.Index()];
    if (depth != arr.dims.size() || arr.hvl_elem_kind != ir::HvlKind::kClassObject) {
      return nullptr;
    }
    const lang::ResolvedType* elem = FindArrayElemType(aid);
    if (elem == nullptr) {
      if (const auto pit = pkg_array_elem_types_.find(aid.raw);
          pit != pkg_array_elem_types_.end()) {
        elem = pit->second;
      }
    }
    if (const auto cit = ResolveArrayElemClassId(aid, elem, sidx); cit.has_value()) {
      return cls_by_id(*cit);
    }
    return nullptr;
  };

  size_t depth = 1u;
  const lang::Expr* base = idx.base.get();
  while (const auto* inner = base ? std::get_if<lang::IndexExpr>(&base->node) : nullptr) {
    if (!inner->base) {
      break;
    }
    ++depth;
    base = inner->base.get();
  }
  if (base == nullptr) {
    return nullptr;
  }

  auto sig_dim_count = [&](SignalId sid, const ir::SimSignal& s) -> size_t {
    if (const auto it = sig_unpacked_dim_count_.find(sid.raw);
        it != sig_unpacked_dim_count_.end() && it->second > 0u) {
      return it->second;
    }
    return IsContainerHvlKind(s.hvl_elem_kind) ? 2u : 1u;
  };
  if (const auto* id = std::get_if<lang::IdentExpr>(&base->node); id != nullptr) {
    const bool unqual = id->scope_chain.empty() && id->package_scope.empty();
    if (unqual && fb != nullptr) {
      if (const auto it = fb->slot_by_name.find(id->name); it != fb->slot_by_name.end()) {
        const auto& lm = (*fb->slots)[it->second];
        const auto dit = fb->slot_unpacked_dims.find(it->second);
        const size_t nd =
            (dit != fb->slot_unpacked_dims.end() && dit->second > 0u) ? dit->second : 1u;
        return (depth == nd) ? resolve_elem(lm.hvl_kind, lm.class_id) : nullptr;
      }
      if (const auto stit = fb->static_signals.find(id->name); stit != fb->static_signals.end()) {
        const ir::SimSignal& s = design_.signals[stit->second.Index()];
        return (depth == sig_dim_count(stit->second, s)) ? resolve_elem(s.hvl_kind, s.class_id)
                                                         : nullptr;
      }
      if (const auto sait = fb->static_arrays.find(id->name); sait != fb->static_arrays.end()) {
        return resolve_sim_arr(sait->second, depth);
      }
    }
    if (unqual && current_class_.IsValid()) {
      const ir::SimClassDef& cur = design_.classes[current_class_.Index()];
      if (const auto fit = cur.field_index.find(id->name); fit != cur.field_index.end()) {
        const auto& fm = cur.fields[fit->second];
        const size_t nd = fm.unpacked_dims.empty() ? 1u : fm.unpacked_dims.size();
        return (depth == nd) ? resolve_elem(fm.hvl_kind, fm.class_id) : nullptr;
      }
      if (const auto sfit = cur.static_fields.find(id->name); sfit != cur.static_fields.end()) {
        const ir::SimSignal& s = design_.signals[sfit->second.Index()];
        return (depth == sig_dim_count(sfit->second, s)) ? resolve_elem(s.hvl_kind, s.class_id)
                                                         : nullptr;
      }
    }
    if (unqual && sidx.has_value()) {
      if (const auto aid = LookupFrameArray(*sidx, id->name, fb); aid.has_value()) {
        return resolve_sim_arr(*aid, depth);
      }
      if (const auto sid = LookupScopeSignal(*sidx, id->name); sid.has_value()) {
        const ir::SimSignal& s = design_.signals[sid->Index()];
        return (depth == sig_dim_count(*sid, s)) ? resolve_elem(s.hvl_kind, s.class_id) : nullptr;
      }
    }
    if (!HasInnerNonPackageBinding(*id, sidx, fb)) {
      if (const auto paid = LookupPackageArray(*id, sidx, fb); paid.has_value()) {
        return resolve_sim_arr(*paid, depth);
      }
      if (const auto psid = LookupPackageGlobalSignal(*id, sidx, fb, base->loc); psid.has_value()) {
        const ir::SimSignal& s = design_.signals[psid->Index()];
        return (depth == sig_dim_count(*psid, s)) ? resolve_elem(s.hvl_kind, s.class_id) : nullptr;
      }
    }
  } else if (const auto* mem = std::get_if<lang::MemberExpr>(&base->node);
             mem != nullptr && mem->base != nullptr) {
    if (const ir::SimClassDef* base_cls = ResolveExprClassDef(*mem->base, sidx, fb);
        base_cls != nullptr) {
      if (const auto fit = base_cls->field_index.find(mem->member);
          fit != base_cls->field_index.end()) {
        const auto& fm = base_cls->fields[fit->second];
        const size_t nd = fm.unpacked_dims.empty() ? 1u : fm.unpacked_dims.size();
        if (depth == nd) {
          if (const auto* c = resolve_elem(fm.hvl_kind, fm.class_id)) return c;
        }
      }
    }
    if (auto chain = TryResolveStructMemberChain(*base, sidx, fb);
        chain.has_value() && chain->leaf_field != nullptr &&
        !chain->leaf_field->unpacked_dims.empty() &&
        depth == chain->leaf_field->unpacked_dims.size()) {
      StructArrayIndexHop hop{.field = chain->leaf_field};
      hop.indices.resize(depth, nullptr);
      chain->index_hops.push_back(std::move(hop));
      chain->width = chain->leaf_field->packed_elem_width;
      if (const StructLeafHandleInfo lh = ResolveStructChainLeafHandle(*base, *chain, sidx, fb);
          lh.hvl_kind == ir::HvlKind::kClassObject && lh.class_id.IsValid()) {
        return cls_by_id(lh.class_id);
      }
    }
  }
  return nullptr;
}

}  // namespace svpp::frontend::detail
