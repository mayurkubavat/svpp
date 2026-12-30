/**
 * @file lower_lvalue.cpp
 * @brief Assignment target (`IrLvalue`) lowering and slice composition (`Lowerer::LowerLvalue`).
 */
#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <unordered_set>

#include "lower_internal.hpp"
#include "lower_pattern.hpp"
#include "sv/sema/type_format.hpp"

namespace svpp::frontend::detail {

Result<ir::IrLvalue> Lowerer::LowerLvalue(const lang::Expr& expr, std::optional<size_t> sidx,
                                          LocalFrameBuilder* fb, bool allow_const_ref) {
  if (!allow_const_ref) {
    SVPP_RETURN_IF_ERROR(CheckNotConstRefWrite(expr, fb, expr.loc));
  }

  // 0. Streaming unpack LHS `{>>{...}}` / `{<<8{...}}` (IEEE 1800-2023 §11.4.14).
  if (const auto* se = std::get_if<lang::StreamExpr>(&expr.node); se != nullptr) {
    return LowerStreamLvalue(*se, sidx, fb, expr.loc);
  }

  // 1. Concatenation LHS `{a, b}`
  if (const auto* cat = std::get_if<lang::ConcatExpr>(&expr.node); cat != nullptr) {
    ir::ConcatLval cl;
    uint32_t total_w = 0;
    for (const lang::ExprPtr& el : cat->elements) {
      SVPP_ASSIGN_OR_RETURN(ir::IrLvalue part, LowerLvalue(*el, sidx, fb, allow_const_ref));
      total_w += part.width;
      cl.parts.push_back(std::move(part));
    }
    return ir::IrLvalue{
        .target = std::move(cl), .width = total_w, .is_signed = false, .four_state = true};
  }

  const auto apply_phys_bit_lsb = [&](ir::IrLvalue& base, int64_t phys_bit_lsb, uint32_t width) {
    if (phys_bit_lsb < 0 || phys_bit_lsb >= static_cast<int64_t>(base.width)) {
      // Keep signed offset untouched for negative or positive out-of-range writes.
      ComposeSliceOntoLval(base, 0, width, MakeConstI64(phys_bit_lsb, expr.loc));
    } else {
      ComposeSliceOntoLval(base, static_cast<uint32_t>(phys_bit_lsb), width, nullptr);
    }
  };

  // 2. Slice or bit-select on packed struct field or signal/local/array!
  const size_t eval_sidx = sidx.value_or(scopes_.size());
  if (const auto* sl = std::get_if<lang::SliceExpr>(&expr.node); sl != nullptr) {
    const OuterPackedDim dim = ResolveOuterPackedDim(*sl->base, sidx, fb, current_pkg_ctx_);
    SVPP_ASSIGN_OR_RETURN(ir::IrLvalue base_lv, LowerLvalue(*sl->base, sidx, fb, allow_const_ref));
    if (base_lv.is_real) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration, "packed select on a real is illegal", expr.loc));
    }
    if (sl->kind == lang::SliceKind::kConstRange) {
      SVPP_ASSIGN_OR_RETURN(const int64_t b, EvalStaticI64(*sl->rhs, eval_sidx, fb));
      SVPP_ASSIGN_OR_RETURN(const int64_t a, EvalStaticI64(*sl->lhs, eval_sidx, fb));
      const uint64_t diff = (a >= b) ? (static_cast<uint64_t>(a) - static_cast<uint64_t>(b))
                                     : (static_cast<uint64_t>(b) - static_cast<uint64_t>(a));
      const uint64_t span = diff + 1u;
      if (diff == std::numeric_limits<uint64_t>::max() ||
          span > (std::numeric_limits<uint32_t>::max() / dim.elem_width)) {
        return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                           "packed part-select width exceeds 32 bits", expr.loc));
      }
      const auto total_w = static_cast<uint32_t>(span * dim.elem_width);
      const int64_t phys_bit_lsb =
          SafePackedConstBitLsb(dim.dim_descending ? std::min(a, b) : std::max(a, b), dim.dim_lsb,
                                dim.dim_descending, dim.elem_width);
      apply_phys_bit_lsb(base_lv, phys_bit_lsb, total_w);
      return base_lv;
    }
    SVPP_ASSIGN_OR_RETURN(const uint32_t span, IndexedPartWidth(*sl->rhs, eval_sidx, fb));
    if (static_cast<uint64_t>(span) > (std::numeric_limits<uint32_t>::max() / dim.elem_width)) {
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration, "indexed part-select width exceeds 32 bits", sl->rhs->loc));
    }
    const auto total_w = static_cast<uint32_t>(static_cast<uint64_t>(span) * dim.elem_width);
    int64_t elem_off = 0;
    if (dim.dim_descending && sl->kind == lang::SliceKind::kIndexedMinus) {
      elem_off = -static_cast<int64_t>(span - 1u);
    } else if (!dim.dim_descending && sl->kind == lang::SliceKind::kIndexedPlus) {
      elem_off = static_cast<int64_t>(span - 1u);
    }
    if (auto a = EvalStaticI64(*sl->lhs, eval_sidx, fb); a.has_value()) {
      const int64_t phys_bit_lsb =
          SafePackedConstBitLsb(*a, dim.dim_lsb, dim.dim_descending, dim.elem_width, elem_off);
      apply_phys_bit_lsb(base_lv, phys_bit_lsb, total_w);
      return base_lv;
    }
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr base_idx,
                          LowerExpr(*sl->lhs, sidx, fb, nullptr, current_pkg_ctx_));
    if (IsRealOperand(*base_idx, fb)) {
      return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                         "real index is illegal in a packed select", sl->lhs->loc));
    }
    if (dim.elem_width > 1u || dim.dim_lsb != 0 || !dim.dim_descending || elem_off != 0) {
      base_idx = BuildPackedBitLsbExpr(std::move(base_idx), dim, elem_off, expr.loc);
    }
    ComposeSliceOntoLval(base_lv, 0, total_w, std::move(base_idx));
    return base_lv;
  }

  // 3. Packed/unpacked struct member access `p1.u8` / `o2.inner.tag` / `s.attr[i][j].x`!
  if (const auto chain = TryResolveStructMemberChain(expr, sidx, fb); chain.has_value()) {
    return LowerStructMemberChainLval(*chain, sidx, fb, expr.loc, allow_const_ref, &expr);
  }

  // 3b. Interface / virtual-interface / clocking / class object field lvalue (`this.x`, `obj.x`,
  // `vif.data`, `u_if.data`, `cb.data`, `ifs[i].data`)!
  if (const auto* mem = std::get_if<lang::MemberExpr>(&expr.node); mem != nullptr) {
    if (auto cb_or_arr = TryLowerClockingOrArrayLvalue(expr, sidx, fb); cb_or_arr.has_value()) {
      return std::move(*cb_or_arr);
    }
    // Hierarchical / interface signal lvalue (downward, upward §23.8, `$root`, generate `[i]`).
    if (auto xmr_lv = TryLowerHierarchicalXmrLvalue(*mem, sidx, fb, expr.loc); xmr_lv.has_value()) {
      return std::move(*xmr_lv);
    }
    if (auto hier_lv = TryLowerHierarchicalSignalLvalue(*mem, sidx, fb); hier_lv.has_value()) {
      return std::move(*hier_lv);
    }
    const std::string eff_pkg =
        !current_pkg_ctx_.empty()
            ? current_pkg_ctx_
            : (current_class_.IsValid() && current_class_.Index() < class_pkg_by_id_.size()
                   ? class_pkg_by_id_[current_class_.Index()]
                   : std::string{});
    if (current_class_.IsValid()) {
      if (const auto* mid = std::get_if<lang::IdentExpr>(&mem->base->node);
          mid != nullptr && mid->scope_chain.empty() && mid->package_scope.empty()) {
        const std::string key = mid->name + "." + mem->member;
        ClassId walk = current_class_;
        for (uint32_t g = 0; g < 32u && walk.IsValid(); ++g) {
          const ir::SimClassDef& wc = design_.classes[walk.Index()];
          if (const auto sfit = wc.static_fields.find(key); sfit != wc.static_fields.end()) {
            MarkNonLocalRef();
            const ir::SimSignal& s = design_.signals[sfit->second.Index()];
            return ir::IrLvalue{
                .target = ir::SignalLval{.signal = sfit->second, .slice = std::nullopt},
                .width = s.width,
                .is_signed = s.is_signed,
                .four_state = s.four_state,
                .is_real = s.is_real,
                .hvl_kind = s.hvl_kind,
                .class_id = s.class_id,
                .enum_id = s.enum_id,
            };
          }
          walk = wc.base_class;
        }
      }
    }
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr obj_e, LowerExpr(*mem->base, sidx, fb, nullptr, eff_pkg));
    uint32_t fw = 64u;
    bool fsg = true;
    bool f4 = false;
    bool fis_real = false;
    ir::HvlKind fhk = ir::HvlKind::kNone;
    ClassId fcid = ClassId::Invalid();
    std::optional<uint32_t> fcgid;
    if (const ir::SimClassDef* cdef = ResolveExprClassDef(*mem->base, sidx, fb); cdef != nullptr) {
      const bool via_this = std::holds_alternative<lang::ThisExpr>(mem->base->node);
      SVPP_RETURN_IF_ERROR(CheckFieldWriteAccess(*cdef, mem->member, via_this, fb, expr.loc));
      // IEEE 1800-2023 §8.9: Static property written via an object handle (`obj.static_prop = v`).
      if (const auto sfit = cdef->static_fields.find(mem->member);
          sfit != cdef->static_fields.end()) {
        MarkNonLocalRef();
        const ir::SimSignal& s = design_.signals[sfit->second.Index()];
        return ir::IrLvalue{
            .target = ir::SignalLval{.signal = sfit->second, .slice = std::nullopt},
            .width = s.width,
            .is_signed = s.is_signed,
            .four_state = s.four_state,
            .is_real = s.is_real,
            .hvl_kind = s.hvl_kind,
            .class_id = s.class_id,
            .enum_id = s.enum_id,
        };
      }
      if (const auto fit = cdef->field_index.find(mem->member); fit != cdef->field_index.end()) {
        const ir::ClassFieldMeta& fm = cdef->fields[fit->second];
        fw = fm.width;
        fsg = fm.is_signed;
        f4 = fm.four_state;
        fis_real = fm.is_real;
        fhk = fm.hvl_kind;
        fcid = fm.class_id;
        fcgid = fm.covergroup_id;
      }
    } else if (const auto if_sidx = FindInterfaceScopeForExpr(*mem->base, sidx, fb);
               if_sidx.has_value()) {
      // Preserve full signal width (including >64-bit packed structs) on virtual-interface writes.
      if (const auto sid = scopes_[*if_sidx].FindDirectSignal(mem->member); sid.has_value()) {
        const ir::SimSignal& s = design_.signals[sid->Index()];
        fw = s.width;
        fsg = s.is_signed;
        f4 = s.four_state;
        fis_real = s.is_real;
        fhk = s.hvl_kind;
        fcid = s.class_id;
      }
    }
    if (!fis_real) {
      if (const ir::SimClassDef* cdef = InferClassDefOfExpr(*mem->base, sidx, fb);
          cdef != nullptr) {
        if (const auto fit = cdef->field_index.find(mem->member); fit != cdef->field_index.end()) {
          fis_real = cdef->fields[fit->second].is_real;
        }
      }
    }
    return ir::IrLvalue{
        .target = std::make_unique<ir::ObjFieldLval>(ir::ObjFieldLval{
            .obj_expr = std::move(obj_e), .field_name = mem->member, .clocking_skew = 0}),
        .width = fw,
        .is_signed = fsg,
        .four_state = f4,
        .is_real = fis_real,
        .hvl_kind = fhk,
        .class_id = fcid,
        .covergroup_id = fcgid,
    };
  }

  // 4. Index expression: unpacked array `arr[i]`, HVL collection `q[i]`/`dyn[i]`/`map[k]`,
  // class array field `obj.arr[i]`, OR vector bit-select `p1.u8[7]`!
  if (const auto* ix = std::get_if<lang::IndexExpr>(&expr.node); ix != nullptr) {
    auto is_hvl_coll = [](ir::HvlKind hk) {
      return hk == ir::HvlKind::kQueue || hk == ir::HvlKind::kDynArray ||
             hk == ir::HvlKind::kAssocArray || hk == ir::HvlKind::kFixedArrayRef ||
             hk == ir::HvlKind::kString;
    };
    // 2D packed or multi-dim unpacked array field lvalue (`u.bytes[i] = ...`, `s.present[i][j] =
    // ...`, `obj.topo.present[r][c] = ...`).
    if (auto sf_lv = TryLowerStructFieldIndexLval(expr, sidx, fb, expr.loc, allow_const_ref);
        sf_lv.has_value()) {
      return std::move(*sf_lv);
    }
    auto make_idx_lv = [](ir::HvlIndexLval tgt, uint32_t ew, bool esg, bool e4, bool estr,
                          ClassId cid, ir::HvlKind inner_hk, bool ereal,
                          std::optional<uint32_t> cgid) -> ir::IrLvalue {
      const bool is_str = (tgt.kind == ir::HvlKind::kString);
      const bool has_nested = !is_str && IsContainerHvlKind(inner_hk);
      const bool is_scalar_h = !is_str && !has_nested && IsScalarHandleHvlKind(inner_hk);
      const bool is_cls =
          !is_str && !has_nested && (cid.IsValid() || inner_hk == ir::HvlKind::kClassObject);
      const bool is_hdl = has_nested || is_scalar_h || cid.IsValid();
      tgt.elem_is_real = !is_str && !has_nested && !is_scalar_h && ereal;
      const ir::HvlKind out_hk =
          is_str ? ir::HvlKind::kNone
                 : (has_nested
                        ? inner_hk
                        : (estr ? ir::HvlKind::kString
                                : (is_scalar_h ? inner_hk
                                               : (cid.IsValid() ? ir::HvlKind::kClassObject
                                                                : ir::HvlKind::kNone))));
      return ir::IrLvalue{
          .target = std::make_unique<ir::HvlIndexLval>(std::move(tgt)),
          .width = is_str ? 8u : (is_hdl ? 64u : ew),
          .is_signed = is_str ? false : (is_hdl ? false : esg),
          .four_state = is_str ? false : (is_hdl ? false : e4),
          .is_real = !is_str && !has_nested && !is_scalar_h && ereal,
          .hvl_kind = out_hk,
          .class_id = is_cls ? cid : ClassId::Invalid(),
          .covergroup_id =
              (!is_str && !has_nested && inner_hk == ir::HvlKind::kCovergroup) ? cgid
                                                                               : std::nullopt,
      };
    };
    // Check for class collection field `obj.arr[i]` / `obj.q[i]` / `obj.map[k]` or XMR HVL signal.
    if (const auto* mem = std::get_if<lang::MemberExpr>(&ix->base->node); mem != nullptr) {
      const ir::SimClassDef* cdef = ResolveExprClassDef(*mem->base, sidx, fb);
      if (cdef == nullptr) {
        cdef = InferClassDefOfExpr(*mem->base, sidx, fb);
      }
      if (cdef != nullptr) {
        if (const auto fit = cdef->field_index.find(mem->member);
            fit != cdef->field_index.end() && (cdef->fields[fit->second].is_array ||
                                               is_hvl_coll(cdef->fields[fit->second].hvl_kind))) {
          const ir::ClassFieldMeta& fm = cdef->fields[fit->second];
          const ir::HvlKind hk = is_hvl_coll(fm.hvl_kind) ? fm.hvl_kind : ir::HvlKind::kDynArray;
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr he,
                                LowerExpr(*ix->base, sidx, fb, nullptr, current_pkg_ctx_));
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke,
                                LowerExpr(*ix->index, sidx, fb, nullptr, current_pkg_ctx_));
          return make_idx_lv(
              ir::HvlIndexLval{.handle_expr = std::move(he), .kind = hk, .key_expr = std::move(ke)},
              fm.elem_width, fm.elem_signed, fm.four_state, fm.hvl_elem_is_string, fm.class_id,
              fm.hvl_elem_kind, fm.hvl_elem_is_real, fm.covergroup_id);
        }
        if (const auto sfit = cdef->static_fields.find(mem->member);
            sfit != cdef->static_fields.end() && sfit->second.IsValid() &&
            sfit->second.Index() < design_.signals.size() &&
            is_hvl_coll(design_.signals[sfit->second.Index()].hvl_kind)) {
          const ir::SimSignal& sig = design_.signals[sfit->second.Index()];
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke,
                                LowerExpr(*ix->index, sidx, fb, nullptr, current_pkg_ctx_));
          return make_idx_lv(
              ir::HvlIndexLval{
                  .handle_sig = sfit->second, .kind = sig.hvl_kind, .key_expr = std::move(ke)},
              sig.hvl_elem_width, sig.hvl_elem_signed, false, sig.hvl_elem_is_string, sig.class_id,
              sig.hvl_elem_kind, sig.hvl_elem_is_real, sig.covergroup_id);
        }
      }
      if (auto xmr_lv = TryLowerHierarchicalXmrLvalue(*mem, sidx, fb, ix->base->loc);
          xmr_lv.has_value()) {
        SVPP_ASSIGN_OR_RETURN(ir::IrLvalue xlv, std::move(*xmr_lv));
        if (const auto* sl = std::get_if<ir::SignalLval>(&xlv.target);
            sl != nullptr && is_hvl_coll(design_.signals[sl->signal.Index()].hvl_kind)) {
          const ir::SimSignal& sig = design_.signals[sl->signal.Index()];
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke,
                                LowerExpr(*ix->index, sidx, fb, nullptr, current_pkg_ctx_));
          return make_idx_lv(
              ir::HvlIndexLval{
                  .handle_sig = sl->signal, .kind = sig.hvl_kind, .key_expr = std::move(ke)},
              sig.hvl_elem_width, sig.hvl_elem_signed, false, sig.hvl_elem_is_string, sig.class_id,
              sig.hvl_elem_kind, sig.hvl_elem_is_real, sig.covergroup_id);
        }
      }
    }
    // Check for HVL collection index lvalue (`q[i] = v`, `dyn[i] = v`, `map[k] = v`, static/field).
    if (const auto* hid = std::get_if<lang::IdentExpr>(&ix->base->node); hid != nullptr) {
      if (!hid->scope_chain.empty() || !hid->package_scope.empty()) {
        SVPP_RETURN_IF_ERROR(CheckClassScope(*hid, sidx, ix->base->loc));
        if (auto slv = TryLowerScopedStaticLval(*hid, sidx, ix->base->loc); slv.has_value()) {
          if (const auto* sl = std::get_if<ir::SignalLval>(&slv->target);
              sl != nullptr && is_hvl_coll(design_.signals[sl->signal.Index()].hvl_kind)) {
            const ir::SimSignal& sig = design_.signals[sl->signal.Index()];
            SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke,
                                  LowerExpr(*ix->index, sidx, fb, nullptr, current_pkg_ctx_));
            return make_idx_lv(
                ir::HvlIndexLval{
                    .handle_sig = sl->signal, .kind = sig.hvl_kind, .key_expr = std::move(ke)},
                sig.hvl_elem_width, sig.hvl_elem_signed, false, sig.hvl_elem_is_string,
                sig.class_id, sig.hvl_elem_kind, sig.hvl_elem_is_real, sig.covergroup_id);
          }
        }
      }
      const bool unqualified = hid->scope_chain.empty() && hid->package_scope.empty();
      if (unqualified && fb != nullptr) {
        if (const auto lit = fb->slot_by_name.find(hid->name); lit != fb->slot_by_name.end()) {
          const ir::LocalSlotMeta& lm = (*fb->slots)[lit->second];
          if (is_hvl_coll(lm.hvl_kind)) {
            SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke, LowerExpr(*ix->index, sidx, fb, nullptr, ""));
            return make_idx_lv(
                ir::HvlIndexLval{
                    .local_slot = lit->second, .kind = lm.hvl_kind, .key_expr = std::move(ke)},
                lm.hvl_elem_width, lm.hvl_elem_signed, lm.hvl_elem_four_state,
                lm.hvl_elem_is_string, lm.class_id, lm.hvl_elem_kind, lm.hvl_elem_is_real,
                lm.covergroup_id);
          }
        }
        if (const auto stit = fb->static_signals.find(hid->name);
            stit != fb->static_signals.end() &&
            is_hvl_coll(design_.signals[stit->second.Index()].hvl_kind)) {
          const ir::SimSignal& sig = design_.signals[stit->second.Index()];
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke, LowerExpr(*ix->index, sidx, fb, nullptr, ""));
          return make_idx_lv(
              ir::HvlIndexLval{
                  .handle_sig = stit->second, .kind = sig.hvl_kind, .key_expr = std::move(ke)},
              sig.hvl_elem_width, sig.hvl_elem_signed, false, sig.hvl_elem_is_string, sig.class_id,
              sig.hvl_elem_kind, sig.hvl_elem_is_real, sig.covergroup_id);
        }
      }
      if (unqualified) {
        if (const auto lsid = LookupLocalImportHvlSignal(hid->name, fb); lsid.has_value()) {
          const ir::SimSignal& sig = design_.signals[lsid->Index()];
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke, LowerExpr(*ix->index, sidx, fb, nullptr, ""));
          return make_idx_lv(
              ir::HvlIndexLval{
                  .handle_sig = *lsid, .kind = sig.hvl_kind, .key_expr = std::move(ke)},
              sig.hvl_elem_width, sig.hvl_elem_signed, false, sig.hvl_elem_is_string, sig.class_id,
              sig.hvl_elem_kind, sig.hvl_elem_is_real, sig.covergroup_id);
        }
      }
      if (unqualified && current_class_.IsValid()) {
        const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
        if (const auto sfit = cdef.static_fields.find(hid->name);
            sfit != cdef.static_fields.end() &&
            is_hvl_coll(design_.signals[sfit->second.Index()].hvl_kind)) {
          const ir::SimSignal& sig = design_.signals[sfit->second.Index()];
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke, LowerExpr(*ix->index, sidx, fb, nullptr, ""));
          return make_idx_lv(
              ir::HvlIndexLval{
                  .handle_sig = sfit->second, .kind = sig.hvl_kind, .key_expr = std::move(ke)},
              sig.hvl_elem_width, sig.hvl_elem_signed, false, sig.hvl_elem_is_string, sig.class_id,
              sig.hvl_elem_kind, sig.hvl_elem_is_real, sig.covergroup_id);
        }
        if (const auto fit = cdef.field_index.find(hid->name);
            fit != cdef.field_index.end() &&
            (cdef.fields[fit->second].is_array || is_hvl_coll(cdef.fields[fit->second].hvl_kind))) {
          const ir::ClassFieldMeta& fm = cdef.fields[fit->second];
          const ir::HvlKind hk = is_hvl_coll(fm.hvl_kind) ? fm.hvl_kind : ir::HvlKind::kDynArray;
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr he, LowerExpr(*ix->base, sidx, fb, nullptr, ""));
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke, LowerExpr(*ix->index, sidx, fb, nullptr, ""));
          return make_idx_lv(
              ir::HvlIndexLval{.handle_expr = std::move(he), .kind = hk, .key_expr = std::move(ke)},
              fm.elem_width, fm.elem_signed, fm.four_state, fm.hvl_elem_is_string, fm.class_id,
              fm.hvl_elem_kind, fm.hvl_elem_is_real, fm.covergroup_id);
        }
      }
      if (unqualified && sidx.has_value()) {
        if (const ScopeBinding b = LookupScopeBinding(*sidx, hid->name); b.signal.has_value()) {
          const ir::SimSignal& sig = design_.signals[b.signal->Index()];
          if (is_hvl_coll(sig.hvl_kind)) {
            SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke, LowerExpr(*ix->index, sidx, fb, nullptr, ""));
            return make_idx_lv(
                ir::HvlIndexLval{
                    .handle_sig = *b.signal, .kind = sig.hvl_kind, .key_expr = std::move(ke)},
                sig.hvl_elem_width, sig.hvl_elem_signed, false, sig.hvl_elem_is_string,
                sig.class_id, sig.hvl_elem_kind, sig.hvl_elem_is_real, sig.covergroup_id);
          }
        }
      }
      if (!HasInnerNonPackageBinding(*hid, sidx, fb)) {
        if (auto plv = TryLowerPackageVarLval(*hid, sidx, ix->base->loc); plv.has_value()) {
          if (const auto* sl = std::get_if<ir::SignalLval>(&plv->target);
              sl != nullptr && is_hvl_coll(design_.signals[sl->signal.Index()].hvl_kind)) {
            const ir::SimSignal& sig = design_.signals[sl->signal.Index()];
            SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke, LowerExpr(*ix->index, sidx, fb, nullptr, ""));
            return make_idx_lv(
                ir::HvlIndexLval{
                    .handle_sig = sl->signal, .kind = sig.hvl_kind, .key_expr = std::move(ke)},
                sig.hvl_elem_width, sig.hvl_elem_signed, false, sig.hvl_elem_is_string,
                sig.class_id, sig.hvl_elem_kind, sig.hvl_elem_is_real, sig.covergroup_id);
          }
        }
      }
    }
    if (auto nhvl = TryLowerNestedHvlIndexLval(*ix, sidx, fb, expr.loc); nhvl.has_value()) {
      return std::move(*nhvl);
    }
    // Collect chained indices (`lane_hold[io][d][l][n]`, `grid[r][c]`, `sib_inst.rd_valid0[x]`).
    std::vector<const lang::Expr*> idx_exprs;
    const lang::Expr* base = &expr;
    while (const auto* inner = std::get_if<lang::IndexExpr>(&base->node)) {
      idx_exprs.push_back(inner->index.get());
      base = inner->base.get();
    }
    std::ranges::reverse(idx_exprs);

    // Multi-dimensional unpacked class field lvalue (`lane_hold[io][d][l][n] = v`,
    // `obj.lane_hold[io][d][l][n] = v`, with optional trailing packed bit-select).
    if (idx_exprs.size() >= 2u) {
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
          if (const auto fit = cdef->field_index.find(bmem->member);
              fit != cdef->field_index.end()) {
            fm = &cdef->fields[fit->second];
          }
        }
      }
      if (fm != nullptr && fm->unpacked_dims.size() >= 2u) {
        const size_t n_unpacked = fm->unpacked_dims.size();
        const size_t n_hvl = std::min(idx_exprs.size(), n_unpacked);
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr cur,
                              LowerExpr(*base, sidx, fb, nullptr, current_pkg_ctx_));
        for (size_t d = 0u; d + 1u < n_hvl; ++d) {
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke,
                                LowerExpr(*idx_exprs[d], sidx, fb, nullptr, current_pkg_ctx_));
          cur = std::make_unique<ir::IrExpr>(ir::IrExpr{
              .node = ir::HvlIndexReadIrExpr{.handle_expr = std::move(cur),
                                             .kind = fm->unpacked_dims[d].kind,
                                             .elem_kind = fm->unpacked_dims[d + 1u].kind,
                                             .key_expr = std::move(ke)},
              .loc = expr.loc,
          });
        }
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr last_ke, LowerExpr(*idx_exprs[n_hvl - 1u], sidx, fb,
                                                               nullptr, current_pkg_ctx_));
        const bool is_leaf = (n_hvl == n_unpacked);
        const bool is_cls = is_leaf && fm->class_id.IsValid();
        const bool is_str = is_leaf && fm->hvl_elem_is_string;
        ir::HvlKind leaf_hk = is_str ? ir::HvlKind::kString
                                     : (is_cls ? ir::HvlKind::kClassObject : ir::HvlKind::kNone);
        if (is_leaf && leaf_hk == ir::HvlKind::kNone && fm->owner_class.IsValid() &&
            fm->owner_class.Index() < class_field_types_.size()) {
          if (const auto cfit = class_field_types_[fm->owner_class.Index()].find(fm->name);
              cfit != class_field_types_[fm->owner_class.Index()].end()) {
            const ir::HvlKind chk = ClassifyHvlKind(cfit->second, {}, sidx);
            if (IsScalarHandleHvlKind(chk))
              leaf_hk = chk;
          }
        }
        const bool is_hdl = !is_leaf || is_cls || is_str || fm->hvl_elem_is_handle ||
                            IsScalarHandleHvlKind(leaf_hk);
        ir::IrLvalue lv{
            .target = std::make_unique<ir::HvlIndexLval>(
                ir::HvlIndexLval{.handle_expr = std::move(cur),
                                 .kind = fm->unpacked_dims[n_hvl - 1u].kind,
                                 .elem_is_real = is_leaf && fm->hvl_elem_is_real,
                                 .key_expr = std::move(last_ke)}),
            .width = is_hdl ? 64u : fm->elem_width,
            .is_signed = is_hdl ? false : fm->elem_signed,
            .four_state = is_hdl ? false : fm->four_state,
            .is_real = is_leaf && fm->hvl_elem_is_real,
            .hvl_kind = !is_leaf ? fm->unpacked_dims[n_hvl].kind : leaf_hk,
            .class_id = is_cls ? fm->class_id : ClassId::Invalid(),
            .covergroup_id = (is_leaf && leaf_hk == ir::HvlKind::kCovergroup) ? fm->covergroup_id
                                                                              : std::nullopt,
        };
        if (idx_exprs.size() > n_unpacked) {
          if (lv.is_real) {
            return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                               "packed select on a real is illegal", expr.loc));
          }
          const OuterPackedDim pdim{.elem_width = 1u,
                                    .dim_lsb = fm->elem_lsb,
                                    .dim_descending = (fm->elem_msb >= fm->elem_lsb)};
          if (auto cidx = EvalStaticI64(*idx_exprs[n_unpacked], eval_sidx, fb); cidx.has_value()) {
            apply_phys_bit_lsb(
                lv, SafePackedConstBitLsb(*cidx, pdim.dim_lsb, pdim.dim_descending, 1u), 1u);
          } else {
            SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr bit_e, LowerExpr(*idx_exprs[n_unpacked], sidx, fb,
                                                                 nullptr, current_pkg_ctx_));
            if (IsRealOperand(*bit_e, fb)) {
              return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                                 "real index is illegal in a packed select",
                                                 idx_exprs[n_unpacked]->loc));
            }
            if (pdim.dim_lsb != 0 || !pdim.dim_descending) {
              bit_e = BuildPackedBitLsbExpr(std::move(bit_e), pdim, 0, expr.loc);
            }
            ComposeSliceOntoLval(lv, 0, 1u, std::move(bit_e));
          }
        }
        return lv;
      }
    }

    // Check if `base` is an unpacked array (local/scope, package, or hierarchical XMR).
    std::optional<ArrayId> arr_id;
    if (const auto* bid = std::get_if<lang::IdentExpr>(&base->node); bid != nullptr) {
      if (sidx.has_value() && bid->package_scope.empty() && bid->scope_chain.empty()) {
        arr_id = LookupFrameArray(*sidx, bid->name, fb);
      }
      if (!arr_id.has_value() && !HasInnerNonPackageBinding(*bid, sidx, fb)) {
        arr_id = LookupPackageArray(*bid, sidx, fb);
      }
    } else if (const auto* bmem = std::get_if<lang::MemberExpr>(&base->node); bmem != nullptr) {
      if (auto xmr_lv = TryLowerHierarchicalXmrLvalue(*bmem, sidx, fb, base->loc);
          xmr_lv.has_value()) {
        SVPP_ASSIGN_OR_RETURN(ir::IrLvalue xlv, std::move(*xmr_lv));
        if (const auto* al = ir::GetBoxedIf<ir::ArrayLval>(xlv.target);
            al != nullptr && al->indices.empty() && al->array.IsValid() &&
            al->array.Index() < design_.arrays.size()) {
          arr_id = al->array;
        }
      }
    }
    if (arr_id.has_value()) {
      const ir::SimArray& arr = design_.arrays[arr_id->Index()];
      const size_t ndims = arr.dims.size();
      if (idx_exprs.size() <= ndims) {
        std::vector<ir::IrExprPtr> ir_indices;
        ir_indices.reserve(idx_exprs.size());
        for (size_t d = 0; d < idx_exprs.size(); ++d) {
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ie,
                                LowerExpr(*idx_exprs[d], sidx, fb, nullptr, current_pkg_ctx_));
          ir_indices.push_back(std::move(ie));
        }
        const lang::ResolvedType* elem = FindArrayElemType(*arr_id);
        if (elem == nullptr) {
          if (const auto pit = pkg_array_elem_types_.find(arr_id->raw);
              pit != pkg_array_elem_types_.end()) {
            elem = pit->second;
          }
        }
        const bool is_leaf = (idx_exprs.size() == ndims);
        const ir::HvlKind elem_hk = is_leaf ? arr.hvl_elem_kind : ir::HvlKind::kNone;
        ClassId elem_cid = ClassId::Invalid();
        std::optional<uint32_t> elem_cgid;
        if (elem_hk == ir::HvlKind::kClassObject && elem != nullptr) {
          if (const auto cit = ResolveArrayElemClassId(*arr_id, elem, sidx); cit.has_value()) {
            elem_cid = *cit;
          }
        } else if (elem_hk == ir::HvlKind::kCovergroup && elem != nullptr) {
          if (arr.scope.IsValid() && arr.scope.Index() < scopes_.size()) {
            elem_cgid = LookupCovergroupByName(elem->type_name, arr.scope.Index());
          } else if (const auto git = design_.covergroup_by_name.find(elem->type_name);
                     git != design_.covergroup_by_name.end()) {
            elem_cgid = git->second;
          }
        }
        return ir::IrLvalue{
            .target = std::make_unique<ir::ArrayLval>(ir::ArrayLval{
                .array = *arr_id, .indices = std::move(ir_indices), .slice = std::nullopt}),
            .width = arr.elem_width,
            .is_signed = arr.elem_signed,
            .four_state = arr.elem_four_state,
            .is_real = is_leaf && elem != nullptr && elem->kind == lang::BaseTypeKind::kReal,
            .hvl_kind = elem_hk,
            .class_id = elem_cid,
            .covergroup_id = elem_cgid,
        };
      }
    }

    // 2D packed array signal/port/local lvalue (`mem_n[wr_ptr] = data_i`, `index_lut[j] = ...`).
    if (auto p2d = TryLower2dPackedIndexLval(*ix, sidx, fb, expr.loc, allow_const_ref);
        p2d.has_value()) {
      return std::move(*p2d);
    }

    // Otherwise it is a single-bit select on a vector/struct field (`p1.u8[7]`, `out_v[2]`,
    // `nz2d[0][4]`, `asc2d[0][k]`).
    const OuterPackedDim dim = ResolveOuterPackedDim(*ix->base, sidx, fb, current_pkg_ctx_);
    SVPP_ASSIGN_OR_RETURN(ir::IrLvalue base_lv, LowerLvalue(*ix->base, sidx, fb, allow_const_ref));
    if (base_lv.is_real) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration, "packed select on a real is illegal", expr.loc));
    }
    if (auto cidx = EvalStaticI64(*ix->index, eval_sidx, fb); cidx.has_value()) {
      apply_phys_bit_lsb(
          base_lv, SafePackedConstBitLsb(*cidx, dim.dim_lsb, dim.dim_descending, dim.elem_width),
          dim.elem_width);
    } else {
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr dyn_idx,
                            LowerExpr(*ix->index, sidx, fb, nullptr, current_pkg_ctx_));
      if (IsRealOperand(*dyn_idx, fb)) {
        return std::unexpected(Error::Make(
            ErrorCode::kElaboration, "real index is illegal in a packed select", ix->index->loc));
      }
      if (dim.elem_width > 1u || dim.dim_lsb != 0 || !dim.dim_descending) {
        dyn_idx = BuildPackedBitLsbExpr(std::move(dyn_idx), dim, 0, expr.loc);
      }
      ComposeSliceOntoLval(base_lv, 0, dim.elem_width, std::move(dyn_idx));
    }
    base_lv.is_signed = dim.elem_signed;
    return base_lv;
  }

  // 5. Simple identifier (scoped static field, local slot, static local, scope signal, or class
  // field).
  if (const auto* id = std::get_if<lang::IdentExpr>(&expr.node); id != nullptr) {
    auto make_sig_lv = [&](SignalId ssid) {
      const ir::SimSignal& s = design_.signals[ssid.Index()];
      return ir::IrLvalue{.target = ir::SignalLval{.signal = ssid, .slice = std::nullopt},
                          .width = s.width,
                          .is_signed = s.is_signed,
                          .four_state = s.four_state,
                          .is_real = s.is_real,
                          .hvl_kind = s.hvl_kind,
                          .class_id = s.class_id,
                          .enum_id = s.enum_id};
    };
    if (!id->scope_chain.empty() || !id->package_scope.empty()) {
      SVPP_RETURN_IF_ERROR(CheckClassScope(*id, sidx, expr.loc));
      if (auto slv = TryLowerScopedStaticLval(*id, sidx, expr.loc); slv.has_value()) {
        if (const auto cid = ResolveScopedClassTarget(*id, sidx, expr.loc); cid.has_value()) {
          SVPP_RETURN_IF_ERROR(
              CheckFieldWriteAccess(design_.classes[cid->Index()], id->name, false, fb, expr.loc));
        }
        return std::move(*slv);
      }
    }
    if (fb != nullptr) {
      if (const auto lit = fb->slot_by_name.find(id->name); lit != fb->slot_by_name.end()) {
        const ir::LocalSlotMeta& meta = (*fb->slots)[lit->second];
        return ir::IrLvalue{
            .target = ir::LocalLval{.slot = lit->second,
                                    .width = meta.width,
                                    .is_signed = meta.is_signed,
                                    .four_state = meta.four_state,
                                    .slice = std::nullopt},
            .width = meta.width,
            .is_signed = meta.is_signed,
            .four_state = meta.four_state,
            .is_real = meta.is_real,
            .hvl_kind = meta.hvl_kind,
            .class_id = meta.class_id,
            .enum_id = meta.enum_id,
        };
      }
      if (const auto stit = fb->static_signals.find(id->name); stit != fb->static_signals.end()) {
        MarkNonLocalRef();
        return make_sig_lv(stit->second);
      }
    }
    if (id->package_scope.empty() && id->scope_chain.empty()) {
      std::optional<ir::IrLvalue> local_plv;
      if (ForEachLocalImportPkg(
              id->name,
              [&](const std::string& p) {
                local_plv = TryLowerPackageVarLval(
                    lang::IdentExpr{.package_scope = lang::CompactString(p), .name = id->name},
                    sidx, expr.loc);
                return local_plv.has_value();
              },
              fb)) {
        return std::move(*local_plv);
      }
    }
    // Bare static field or instance field inside a class method (`x = 5;` -> `this.x = 5;`).
    // IEEE 1800-2023 §8.14 / §23.9: Class properties shadow enclosing module/interface signals.
    if (current_class_.IsValid() && id->package_scope.empty() && id->scope_chain.empty()) {
      const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
      if (const auto sfit = cdef.static_fields.find(id->name); sfit != cdef.static_fields.end()) {
        SVPP_RETURN_IF_ERROR(CheckFieldWriteAccess(cdef, id->name, true, fb, expr.loc));
        MarkNonLocalRef();
        return make_sig_lv(sfit->second);
      }
      if (const auto fit = cdef.field_index.find(id->name); fit != cdef.field_index.end()) {
        SVPP_RETURN_IF_ERROR(CheckFieldWriteAccess(cdef, id->name, true, fb, expr.loc));
        const ir::ClassFieldMeta& fm = cdef.fields[fit->second];
        return ir::IrLvalue{
            .target = std::make_unique<ir::ObjFieldLval>(
                ir::ObjFieldLval{.obj_expr = std::make_unique<ir::IrExpr>(
                                     ir::IrExpr{.node = ir::ThisIrExpr{}, .loc = expr.loc}),
                                 .field_name = id->name,
                                 .clocking_skew = 0}),
            .width = fm.width,
            .is_signed = fm.is_signed,
            .four_state = fm.four_state,
            .is_real = fm.is_real,
            .hvl_kind = fm.hvl_kind,
            .class_id = fm.class_id,
            .covergroup_id = fm.covergroup_id,
        };
      }
      if (const auto enc_sf = LookupEnclosingStaticField(current_class_, id->name);
          enc_sf.has_value()) {
        SVPP_RETURN_IF_ERROR(CheckFieldWriteAccess(design_.classes[enc_sf->first.Index()], id->name,
                                                   false, fb, expr.loc));
        MarkNonLocalRef();
        return make_sig_lv(enc_sf->second);
      }
    }
    if (sidx.has_value()) {
      if (const auto sig = LookupScopeSignal(*sidx, id->name);
          sig.has_value() && (!fb || !fb->static_arrays.contains(id->name))) {
        return make_sig_lv(*sig);
      }
      // Whole unpacked array lvalue (e.g., whole-array assign or DPI-C open array actual).
      if (const auto aid = LookupFrameArray(*sidx, id->name, fb); aid.has_value()) {
        const ir::SimArray& arr = design_.arrays[aid->Index()];
        return ir::IrLvalue{
            .target = std::make_unique<ir::ArrayLval>(ir::ArrayLval{.array = *aid, .indices = {}}),
            .width = arr.elem_width,
            .is_signed = arr.elem_signed,
            .four_state = arr.elem_four_state,
        };
      }
    }
    if (!HasInnerNonPackageBinding(*id, sidx, fb)) {
      if (const auto paid = LookupPackageArray(*id, sidx, fb); paid.has_value()) {
        const ir::SimArray& arr = design_.arrays[paid->Index()];
        return ir::IrLvalue{
            .target = std::make_unique<ir::ArrayLval>(ir::ArrayLval{.array = *paid, .indices = {}}),
            .width = arr.elem_width,
            .is_signed = arr.elem_signed,
            .four_state = arr.elem_four_state,
        };
      }
      if (auto plv = TryLowerPackageVarLval(*id, sidx, expr.loc); plv.has_value()) {
        return std::move(*plv);
      }
    }
    return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                       fmt::format("unknown lvalue identifier '{}'", id->name),
                                       expr.loc)
                               .WithSuggestions(SuggestIdentifier(id->name, sidx, fb)));
  }

  return std::unexpected(
      Error::Make(ErrorCode::kElaboration, "unsupported assignment target", expr.loc));
}

Result<ir::IrLvalue> Lowerer::LowerStructContainerIndexLval(
    const StructFieldChain& chain, const std::vector<const lang::Expr*>& idxs,
    std::optional<size_t> sidx, LocalFrameBuilder* fb, SourceLoc loc) {
  const lang::ResolvedStructField& lf = *chain.leaf_field;
  auto dim_hk = [&](size_t d) -> ir::HvlKind {
    if (d >= lf.unpacked_dims.size()) {
      return lf.is_string ? ir::HvlKind::kString : ir::HvlKind::kNone;
    }
    const auto k = lf.unpacked_dims[d].kind;
    return (k == lang::RangeDim::Kind::kQueue)         ? ir::HvlKind::kQueue
           : (k == lang::RangeDim::Kind::kDynamic)     ? ir::HvlKind::kDynArray
           : (k == lang::RangeDim::Kind::kAssociative) ? ir::HvlKind::kAssocArray
                                                       : ir::HvlKind::kDynArray;
  };
  StructFieldChain copy{
      .root_expr = chain.root_expr,
      .lsb_offset = chain.lsb_offset,
      .width = chain.width,
      .is_signed = chain.is_signed,
      .four_state = chain.four_state,
      .static_oob = chain.static_oob,
      .index_hops = chain.index_hops,
      .leaf_field = chain.leaf_field,
  };
  SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr cur, LowerStructMemberChainRead(std::move(copy), sidx, fb,
                                                                      current_pkg_ctx_, loc));
  const size_t n = std::min(idxs.size(), lf.unpacked_dims.size());
  for (size_t d = 0u; d + 1u < n; ++d) {
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke,
                          LowerExpr(*idxs[d], sidx, fb, nullptr, current_pkg_ctx_));
    cur = std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::HvlIndexReadIrExpr{.handle_expr = std::move(cur),
                                       .kind = dim_hk(d),
                                       .elem_kind = dim_hk(d + 1u),
                                       .elem_is_real = false,
                                       .key_expr = std::move(ke)},
        .loc = loc,
    });
  }
  SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr last_ke,
                        LowerExpr(*idxs[n - 1u], sidx, fb, nullptr, current_pkg_ctx_));
  const ir::HvlKind elem_hk = dim_hk(n);
  const bool is_leaf = (n == lf.unpacked_dims.size());
  const uint32_t elem_w = (lf.packed_elem_width > 0u) ? lf.packed_elem_width : lf.width;
  return ir::IrLvalue{
      .target = std::make_unique<ir::HvlIndexLval>(ir::HvlIndexLval{
          .handle_expr = std::move(cur), .kind = dim_hk(n - 1u), .key_expr = std::move(last_ke)}),
      .width = (elem_hk != ir::HvlKind::kNone) ? 64u : elem_w,
      .is_signed = (elem_hk != ir::HvlKind::kNone) ? false : lf.is_signed,
      .four_state = (elem_hk != ir::HvlKind::kNone) ? false : lf.four_state,
      .is_real = is_leaf && lf.is_real,
      .hvl_kind = elem_hk,
  };
}

}  // namespace svpp::frontend::detail
