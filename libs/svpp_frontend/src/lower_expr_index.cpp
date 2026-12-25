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
  // 2D packed array indexing inside struct/union (`u.bytes[i]` where `bytes` is
  // `[3:0][7:0]`, `[0:3][15:0]`, or `[5:2][7:0]`).
  if (auto chain = TryResolveStructMemberChain(*node.base, sidx, fb);
      chain.has_value() && chain->leaf_field != nullptr &&
      chain->leaf_field->packed_elem_width > 0u) {
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr root_e,
                          LowerExpr(*chain->root_expr, sidx, fb, nullptr, pkg_ctx));
    if (chain->leaf_field->unpacked_dims.empty()) {
      const OuterPackedDim dim = ResolveOuterPackedDim(*node.base, sidx, fb, pkg_ctx);
      const uint32_t ew = dim.elem_width;
      ir::IrExprPtr field_e = std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::SliceIrExpr{.base = std::move(root_e),
                                  .lsb_expr = MakeConstU32(chain->lsb_offset, expr.loc),
                                  .width = chain->width,
                                  .result_signed = false,
                                  .base_lsb = 0,
                                  .base_descending = true,
                                  .raw_zero_based = true,
                                  .tag_check = std::move(chain->tag_check)},
          .loc = expr.loc,
      });
      const size_t eval_sidx = sidx.value_or(scopes_.size());
      ir::IrExprPtr lsb_e;
      if (auto cidx = EvalStaticI64(*node.index, eval_sidx, fb); cidx.has_value()) {
        lsb_e = MakeConstI64(SafePackedConstBitLsb(*cidx, dim.dim_lsb, dim.dim_descending, ew),
                             expr.loc);
      } else {
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr idx_e,
                              LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx));
        if (IsRealOperand(*idx_e, fb)) {
          return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                             "real index is illegal in a packed select",
                                             node.index->loc));
        }
        lsb_e = BuildPackedBitLsbExpr(std::move(idx_e), dim, 0, expr.loc);
      }
      return std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::SliceIrExpr{.base = std::move(field_e),
                                  .lsb_expr = std::move(lsb_e),
                                  .width = ew,
                                  .result_signed = false,
                                  .base_lsb = dim.dim_lsb,
                                  .base_descending = dim.dim_descending,
                                  .raw_zero_based = true},
          .loc = expr.loc,
      });
    }
    const uint32_t ew = chain->leaf_field->packed_elem_width;
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr idx_e, LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx));
    idx_e = NormalizeFieldIndex(*chain->leaf_field, std::move(idx_e), expr.loc);
    ir::IrExprPtr scaled = std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kMul,
                                 .lhs = std::move(idx_e),
                                 .rhs = MakeConstU32(ew, expr.loc)},
        .loc = expr.loc,
    });
    if (chain->lsb_offset > 0u) {
      scaled = std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kAdd,
                                   .lhs = std::move(scaled),
                                   .rhs = MakeConstU32(chain->lsb_offset, expr.loc)},
          .loc = expr.loc,
      });
    }
    return std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::SliceIrExpr{.base = std::move(root_e),
                                .lsb_expr = std::move(scaled),
                                .width = ew,
                                .result_signed = false,
                                .base_lsb = 0,
                                .base_descending = true,
                                .raw_zero_based = true,
                                .tag_check = std::move(chain->tag_check)},
        .loc = expr.loc,
    });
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
        if (const auto* sl = std::get_if<ir::SignalLval>(&slv->target);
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
    // Local/formal parameter HVL collection read (`q[i]`, `dyn[i]`, `map[k]`, `s[i]`)
    // shadows class static and instance fields (IEEE 1800-2023 §23.9).
    if (fb != nullptr && aid->scope_chain.empty() && aid->package_scope.empty()) {
      if (const auto lit = fb->slot_by_name.find(aid->name); lit != fb->slot_by_name.end()) {
        const ir::LocalSlotMeta& lmeta = (*fb->slots)[lit->second];
        if (is_hvl_coll(lmeta.hvl_kind)) {
          // hvl_elem_kind tracks nested containers for foreach. A single dimension
          // instead selects the base type recorded when the local was bound.
          auto elem_kind = lmeta.hvl_elem_kind;
          if (const auto type = fb->type_by_name.find(aid->name);
              elem_kind == ir::HvlKind::kNone && lmeta.hvl_kind != ir::HvlKind::kString &&
              type != fb->type_by_name.end() &&
              ClassifyHvlKind(type->second, {}, sidx) == ir::HvlKind::kProcess) {
            elem_kind = ir::HvlKind::kProcess;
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
        const ir::HvlKind hk = is_hvl_coll(cdef.fields[fit->second].hvl_kind)
                                   ? cdef.fields[fit->second].hvl_kind
                                   : ir::HvlKind::kDynArray;
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr he, LowerExpr(*node.base, sidx, fb, nullptr, pkg_ctx));
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke, LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx));
        return std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::HvlIndexReadIrExpr{.handle_sig = SignalId::Invalid(),
                                           .local_slot = std::nullopt,
                                           .handle_expr = std::move(he),
                                           .kind = hk,
                                           .elem_kind = cdef.fields[fit->second].hvl_elem_kind,
                                           .key_expr = std::move(ke)},
            .loc = expr.loc,
        });
      }
    }
  }
  // HVL collection read (`q[i]`, `q[$]`, `dyn[i]`, `map[k]`).
  if (const auto* hid = std::get_if<lang::IdentExpr>(&node.base->node); hid != nullptr) {
    if (sidx.has_value() && hid->package_scope.empty() && hid->scope_chain.empty()) {
      if (const auto sit = scopes_[*sidx].signals.find(hid->name);
          sit != scopes_[*sidx].signals.end()) {
        const ir::SimSignal& sig = design_.signals[sit->second.Index()];
        if (is_hvl_coll(sig.hvl_kind)) {
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke,
                                LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx));
          return std::make_unique<ir::IrExpr>(ir::IrExpr{
              .node = ir::HvlIndexReadIrExpr{.handle_sig = sit->second,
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
    if (auto plv = TryLowerPackageVarLval(*hid, sidx, node.base->loc); plv.has_value()) {
      if (const auto* sl = std::get_if<ir::SignalLval>(&plv->target);
          sl != nullptr && is_hvl_coll(design_.signals[sl->signal.Index()].hvl_kind)) {
        const ir::SimSignal& sig = design_.signals[sl->signal.Index()];
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke, LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx));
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
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr cur, LowerExpr(*base, sidx, fb, nullptr, pkg_ctx));
      for (size_t d = 0u; d < n_hvl; ++d) {
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke, LowerExpr(*idxs[d], sidx, fb, nullptr, pkg_ctx));
        const ir::HvlKind next_hk =
            (d + 1u < n_unpacked) ? fm->unpacked_dims[d + 1u].kind : ir::HvlKind::kNone;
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
                                    .raw_zero_based = false},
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
    bool elem_is_real = false;
    auto inspect_class_field = [&](const ir::SimClassDef& cdef, const std::string& nm) {
      if (const auto fit = cdef.field_index.find(nm); fit != cdef.field_index.end()) {
        const auto& fm = cdef.fields[fit->second];
        nested_hk = fm.hvl_elem_kind;
        total_udims = fm.unpacked_dims.size();
        elem_is_real = fm.hvl_elem_is_real;
      }
    };
    if (const auto* outer_id = root_e ? std::get_if<lang::IdentExpr>(&root_e->node) : nullptr;
        outer_id != nullptr && outer_id->scope_chain.empty() && outer_id->package_scope.empty()) {
      if (fb != nullptr) {
        if (const auto lit = fb->slot_by_name.find(outer_id->name); lit != fb->slot_by_name.end()) {
          const auto& lm = (*fb->slots)[lit->second];
          nested_hk = lm.hvl_elem_kind;
          elem_is_real = lm.hvl_elem_is_real;
          if (const auto dit = fb->slot_unpacked_dims.find(lit->second);
              dit != fb->slot_unpacked_dims.end()) {
            total_udims = dit->second;
          }
        } else if (const auto stit = fb->static_signals.find(outer_id->name);
                   stit != fb->static_signals.end()) {
          const auto& sig = design_.signals[stit->second.Index()];
          nested_hk = sig.hvl_elem_kind;
          elem_is_real = sig.hvl_elem_is_real;
          if (const auto dit = fb->static_sig_unpacked_dims.find(stit->second.raw);
              dit != fb->static_sig_unpacked_dims.end()) {
            total_udims = dit->second;
          }
        }
      }
      if (nested_hk == ir::HvlKind::kNone && current_class_.IsValid()) {
        inspect_class_field(design_.classes[current_class_.Index()], outer_id->name);
      }
      if (nested_hk == ir::HvlKind::kNone && sidx.has_value()) {
        if (const auto sit = scopes_[*sidx].signals.find(outer_id->name);
            sit != scopes_[*sidx].signals.end()) {
          const auto& sig = design_.signals[sit->second.Index()];
          nested_hk = sig.hvl_elem_kind;
          elem_is_real = sig.hvl_elem_is_real;
          if (scopes_[*sidx].elab != nullptr) {
            for (const lang::ElaboratedSignal& es : scopes_[*sidx].elab->Signals()) {
              if (es.name == sig.name) {
                total_udims = es.unpacked_dims.size();
                break;
              }
            }
          }
        }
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
    if (nested_hk != ir::HvlKind::kNone && depth_in_bounds) {
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr he, LowerExpr(*node.base, sidx, fb, nullptr, pkg_ctx));
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke, LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx));
      const bool more_nested = (total_udims > idx_depth);
      return std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::HvlIndexReadIrExpr{.handle_sig = SignalId::Invalid(),
                                         .local_slot = std::nullopt,
                                         .handle_expr = std::move(he),
                                         .kind = nested_hk,
                                         .elem_kind = more_nested ? nested_hk : ir::HvlKind::kNone,
                                         .elem_is_real = !more_nested && elem_is_real,
                                         .key_expr = std::move(ke)},
          .loc = expr.loc,
      });
    }
  }
  std::optional<ArrayId> arr_id;
  if (const auto* bid = std::get_if<lang::IdentExpr>(&base->node);
      bid != nullptr && sidx.has_value()) {
    arr_id = LookupFrameArray(*sidx, bid->name, fb);
  } else if (const auto* bmem = std::get_if<lang::MemberExpr>(&base->node); bmem != nullptr) {
    if (auto xmr = TryLowerHierarchicalXmrExpr(*bmem, sidx, fb, base->loc); xmr.has_value()) {
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr xmr_e, std::move(*xmr));
      if (const auto* ar = std::get_if<ir::ArrayReadExpr>(&xmr_e->node);
          ar != nullptr && ar->indices.empty() && ar->array.IsValid() &&
          ar->array.Index() < design_.arrays.size()) {
        arr_id = ar->array;
      }
    }
  }
  if (arr_id.has_value()) {
    const ir::SimArray& arr = design_.arrays[arr_id->Index()];
    const size_t ndims = arr.dims.size();
    if (idxs.size() >= ndims) {
      std::vector<ir::IrExprPtr> ir_idxs;
      for (size_t d = 0; d < ndims; ++d) {
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ie, LowerExpr(*idxs[d], sidx, fb, nullptr, pkg_ctx));
        ir_idxs.push_back(std::move(ie));
      }
      ir::IrExprPtr arr_e = std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::ArrayReadExpr{.array = *arr_id, .indices = std::move(ir_idxs)},
          .loc = expr.loc,
      });
      if (idxs.size() > ndims) {
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr bit_e,
                              LowerExpr(*idxs[ndims], sidx, fb, nullptr, pkg_ctx));
        if (IsRealOperand(*arr_e, fb)) {
          return std::unexpected(
              Error::Make(ErrorCode::kElaboration, "packed select on a real is illegal", expr.loc));
        }
        if (IsRealOperand(*bit_e, fb)) {
          return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                             "real index is illegal in a packed select",
                                             idxs[ndims]->loc));
        }
        arr_e = std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::SliceIrExpr{.base = std::move(arr_e),
                                    .lsb_expr = std::move(bit_e),
                                    .width = 1,
                                    .result_signed = false,
                                    .base_lsb = 0,
                                    .base_descending = true,
                                    .raw_zero_based = true},
            .loc = expr.loc,
        });
      }
      return arr_e;
    }
    if (!idxs.empty()) {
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
  if (auto p2d = TryLower2dPackedOrArrayParamRval(node, sidx, fb, pkg_ctx, expr.loc);
      p2d.has_value()) {
    return std::move(*p2d);
  }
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

}  // namespace svpp::frontend::detail
