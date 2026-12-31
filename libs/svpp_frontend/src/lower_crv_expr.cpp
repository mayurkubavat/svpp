/**
 * @file lower_crv_expr.cpp
 * @brief Constrained-random expression lowering (`Lowerer::LowerConstraintExpr`) and nested field
 * resolution.
 */
#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <unordered_set>

#include "elab_bind_gen.hpp"
#include "lower_crv_assoc.hpp"
#include "lower_crv_util.hpp"
#include "lower_internal.hpp"

namespace svpp::frontend::detail {

Result<lang::Expr> CloneWithoutLocalPrefix(const lang::Expr& expr);
bool ExprReferencesConstraintTarget(
    const lang::Expr& expr, const ir::SimClassDef* target_cls,
    const std::vector<ir::SimClassDef>& classes,
    const std::unordered_map<std::string, ir::RandFieldDecl>* adhoc_fields,
    const std::unordered_map<std::string, std::pair<uint32_t, bool>>& iter_vars);
ir::ConstraintExprPtr TryLowerTargetFieldQuery(
    std::string_view fn, const lang::Expr& arg, const ir::SimClassDef* target_cls,
    const std::vector<ir::SimClassDef>& classes,
    const std::unordered_map<std::string, ir::RandFieldDecl>* adhoc_fields, int64_t dim,
    SourceLoc loc);
ir::ConstraintExprPtr BuildFlattenedMultiDimIndexExpr(
    std::span<const ir::ClassFieldDim> udims, std::vector<ir::ConstraintExprPtr> lowered_idxs,
    SourceLoc loc);
ir::ConstraintExprPtr CrvPureBuildConstArrayMux(std::span<const Logic4> celems,
                                                const ir::ConstraintExprPtr& ie, SourceLoc loc);
std::pair<const lang::Expr*, std::vector<const lang::Expr*>> UnwindIndexExprChain(
    const lang::Expr& expr);
bool IsAllFixedMultiDim(std::span<const ir::ClassFieldDim> udims) noexcept;
bool IsAllFixedDims(std::span<const ir::ClassFieldDim> udims) noexcept;
std::pair<uint32_t, uint32_t> ResolveCrvSliceBounds(lang::SliceKind kind, uint32_t lhs_v,
                                                    uint32_t rhs_v) noexcept;
const lang::Expr*& ActiveRandReceiverSlot() noexcept;
ir::CUnaryOp MapConstraintUnaryOp(lang::UnaryOp op) noexcept;
ir::CBinaryOp MapConstraintBinaryOp(lang::BinaryOp op) noexcept;
uint32_t InferConstraintExprWidth(const ir::ConstraintExpr& ce) noexcept;
Result<ir::ConstraintExprPtr> BuildConstraintConcat(const std::vector<ir::ConstraintExprPtr>& elems,
                                                    SourceLoc loc);
bool IsCrvStringEqOp(lang::BinaryOp op) noexcept;
std::optional<Result<lang::Expr>> PrepareNonRandCrvStringCmp(
    const lang::Expr& expr, const ir::SimClassDef* target_cls, const ir::SimDesign& design,
    const LocalFrameBuilder* fb, ClassId current_class,
    const std::unordered_map<std::string, ir::RandFieldDecl>* adhoc_fields,
    const std::unordered_map<std::string, std::pair<uint32_t, bool>>& iter_vars,
    const lang::Expr* recv_ast, const std::function<uint8_t(const lang::Expr&)>& probe_leaf);
std::vector<Logic4> LookupCrvTargetClassArrayParam(
    const lang::IdentExpr& aid, const ir::SimClassDef* target_cls,
    const std::vector<ir::SimClassDef>& classes,
    const std::vector<ClassParamEnv>& class_param_envs);
std::string RegisterCrvOuterArrayCapture(
    const OuterArrayCapture& cap, ir::IrExprPtr lowered,
    std::vector<std::pair<std::string, ir::IrExprPtr>>& captures);
std::optional<OuterArrayCapture> CrvOuterCapFromSignal(const ir::SimSignal& s,
                                                       const std::string& hint);
void RewriteCrvCapturedCallExpr(lang::Expr& cap_expr, const lang::CallExpr& orig_call,
                                const lang::Expr* recv_ast, const ir::SimClassDef* target_cls,
                                ClassId current_class,
                                const std::vector<ir::SimClassDef>& classes);
std::optional<ir::CSysFunc> MapCrvSysFuncName(std::string_view name) noexcept;
bool AppendCrvSimArrayInsideRanges(ArrayId arr_id, const ir::SimArray& sa,
                                   const std::string& arr_name, const lang::InsideRange& r,
                                   std::vector<std::pair<std::string, ir::IrExprPtr>>& captures,
                                   std::vector<ir::CInsideRange>& out_ranges, SourceLoc loc);

Result<ir::ConstraintExprPtr> Lowerer::LowerConstraintExpr(
    const lang::Expr& expr, const ir::SimClassDef* target_cls,
    const std::unordered_map<std::string, ir::RandFieldDecl>* adhoc_fields,
    std::optional<size_t> sidx, LocalFrameBuilder* fb, const std::string& pkg_ctx,
    const std::unordered_map<std::string, std::pair<uint32_t, bool>>& iter_vars,
    std::vector<std::pair<std::string, ir::IrExprPtr>>& captures) {
  const size_t eval_sidx = sidx.value_or(scopes_.size());
  auto make_node = [&](ir::ConstraintExprVariant v) -> ir::ConstraintExprPtr {
    return std::make_shared<ir::ConstraintExpr>(
        ir::ConstraintExpr{.node = std::move(v), .loc = expr.loc});
  };
  auto lower_sub = [&](const lang::Expr& sub) {
    return LowerConstraintExpr(sub, target_cls, adhoc_fields, sidx, fb, pkg_ctx, iter_vars,
                               captures);
  };
  auto refs_target = [&](const lang::Expr& sub) {
    return ExprReferencesConstraintTarget(sub, target_cls, design_.classes, adhoc_fields,
                                          iter_vars);
  };
  auto capture_outer = [&](const lang::Expr& cap_expr,
                           const std::string& hint_name) -> Result<ir::ConstraintExprPtr> {
    return CaptureOuterConstraintExpr(cap_expr, hint_name, sidx, fb, pkg_ctx, captures, expr.loc);
  };
  auto normalize_adhoc_idx = [&](const ir::RandFieldDecl& af,
                                 ir::ConstraintExprPtr ie) -> ir::ConstraintExprPtr {
    return af.is_dynamic_array
               ? std::move(ie)
               : NormalizeFixedArrayIdx(af.fixed_array_size, af.fixed_array_lo,
                                        af.fixed_array_descending, std::move(ie), expr.loc);
  };
  auto resolve_target_array_name = [&](const lang::Expr& base,
                                       bool assoc_only = false) -> std::optional<std::string> {
    if (const auto ch = ResolveCrvFieldChain(base, target_cls, design_.classes);
        ch.has_value() && IsCrvArrayLikeField(*ch->leaf) &&
        (!assoc_only || ch->leaf->hvl_kind == ir::HvlKind::kAssocArray)) {
      return ch->dotted_name;
    }
    if (!assoc_only && adhoc_fields != nullptr) {
      if (const auto k = FormatStdRandTargetKey(base); k.has_value()) {
        if (const auto ait = adhoc_fields->find(*k);
            ait != adhoc_fields->end() && ait->second.is_array) {
          return ait->second.name;
        }
      }
    }
    return std::nullopt;
  };
  auto lookup_const_arr = [&](const lang::IdentExpr& aid, bool allow_target) {
    if (allow_target) {
      if (auto out =
              LookupCrvTargetClassArrayParam(aid, target_cls, design_.classes, class_param_envs_);
          !out.empty())
        return out;
    }
    return LookupConstraintConstArray(aid, sidx, fb, pkg_ctx);
  };

  if (HasLocalScopeRoot(expr) && !refs_target(expr)) {
    return LowerLocalScopeConstraintExpr(expr, sidx, fb, pkg_ctx, captures);
  }
  if (auto riter = TryLowerConstraintReduceIterExpr(expr, iter_vars); riter.has_value()) {
    return std::move(*riter);
  }
  if (const auto* lit = std::get_if<lang::IntLiteralExpr>(&expr.node); lit != nullptr) {
    auto parsed = Logic4::ParseSvLiteral(lit->raw);
    if (!parsed.has_value()) {
      return std::unexpected(Error::Make(
          ErrorCode::kCompile, fmt::format("invalid SV integer literal '{}'", lit->raw), expr.loc));
    }
    return make_node(ir::CConstExpr{.value = std::move(*parsed)});
  }
  if (const auto* id = std::get_if<lang::IdentExpr>(&expr.node); id != nullptr) {
    if (const auto iit = iter_vars.find(id->name); iit != iter_vars.end()) {
      return make_node(ir::CVarRefExpr{
          .name = id->name, .width = iit->second.first, .is_signed = iit->second.second});
    }
    if (target_cls != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
      if (const auto fit = target_cls->field_index.find(id->name);
          fit != target_cls->field_index.end()) {
        const auto& fm = target_cls->fields[fit->second];
        return make_node(
            ir::CVarRefExpr{.name = fm.name, .width = fm.width, .is_signed = fm.is_signed});
      }
      if (auto pv = LookupClassOrEnclosingValParam(target_cls->id, id->name)) {
        return make_node(ir::CConstExpr{.value = std::move(*pv)});
      }
      if (const auto sid = LookupClassOrEnclosingStaticField(target_cls, id->name);
          sid.has_value()) {
        const ir::SimSignal& sig = design_.signals[sid->Index()];
        const uint32_t w = std::max<uint32_t>(1u, sig.width);
        if (sidx.has_value() || fb != nullptr) {
          const std::string ck = fmt::format("__cap_{}_{}", captures.size(), id->name);
          captures.emplace_back(
              ck, std::make_unique<ir::IrExpr>(
                      ir::IrExpr{.node = ir::SignalReadExpr{.signal = *sid}, .loc = expr.loc}));
          return make_node(ir::CVarRefExpr{.name = ck, .width = w, .is_signed = sig.is_signed});
        }
        return make_node(ir::CVarRefExpr{.name = id->name, .width = w, .is_signed = sig.is_signed});
      }
    }
    if (!id->scope_chain.empty() || !id->package_scope.empty()) {
      if (const auto cid = ResolveScopedClassTarget(*id, sidx); cid.has_value()) {
        if (auto pv = LookupClassOrEnclosingValParam(*cid, id->name)) {
          return make_node(ir::CConstExpr{.value = std::move(*pv)});
        }
      }
    }
    if (adhoc_fields != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
      if (const auto ait = adhoc_fields->find(id->name); ait != adhoc_fields->end()) {
        return make_node(ir::CVarRefExpr{.name = ait->second.name,
                                         .width = ait->second.width,
                                         .is_signed = ait->second.is_signed});
      }
    }
    const bool unqualified = id->package_scope.empty() && id->scope_chain.empty();
    if (unqualified) {
      if (fb != nullptr) {
        if (fb->slot_by_name.contains(id->name) || fb->static_signals.contains(id->name)) {
          return capture_outer(expr, id->name);
        }
        if (const auto pit = fb->local_val_params.find(id->name);
            pit != fb->local_val_params.end()) {
          return make_node(ir::CConstExpr{.value = pit->second});
        }
      }
      if (auto le = TryLowerLocalImportIdent(*id, sidx, fb, pkg_ctx, expr.loc); le != nullptr) {
        if (const auto* ce = std::get_if<ir::ConstExpr>(&le->node)) {
          return make_node(ir::CConstExpr{.value = ce->value});
        }
        return capture_outer(expr, id->name);
      }
      if (current_class_.IsValid()) {
        const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
        if ((sidx.has_value() || fb != nullptr) &&
            (cdef.field_index.contains(id->name) || cdef.static_fields.contains(id->name))) {
          return capture_outer(expr, id->name);
        }
        if (auto pv = LookupClassOrEnclosingValParam(current_class_, id->name)) {
          return make_node(ir::CConstExpr{.value = std::move(*pv)});
        }
      }
      if (sidx.has_value()) {
        if (LookupScopeSignal(*sidx, id->name).has_value() ||
            scopes_[*sidx].inout_aliases.contains(id->name)) {
          return capture_outer(expr, id->name);
        }
        if (scopes_[*sidx].elab != nullptr) {
          const auto& sb = scopes_[*sidx].elab->Body();
          if (const auto pit = sb.params.find(id->name); pit != sb.params.end()) {
            if (const auto* lv = std::get_if<Logic4>(&pit->second))
              return make_node(ir::CConstExpr{*lv});
          }
          if (const auto eit = sb.enum_constants.find(id->name); eit != sb.enum_constants.end())
            return make_node(ir::CConstExpr{eit->second});
        }
      }
    }
    const std::string eff_pkg = !pkg_ctx.empty()
                                    ? pkg_ctx
                                    : ((target_cls != nullptr && target_cls->id.IsValid() &&
                                        target_cls->id.Index() < class_pkg_by_id_.size())
                                           ? class_pkg_by_id_[target_cls->id.Index()]
                                           : std::string{});
    if (auto pkg_e = TryLowerPackageConstIdent(*id, sidx, eff_pkg, expr.loc); pkg_e != nullptr) {
      if (const auto* ce = std::get_if<ir::ConstExpr>(&pkg_e->node)) {
        return make_node(ir::CConstExpr{.value = ce->value});
      }
    }
    if (sidx.has_value() || fb != nullptr)
      return capture_outer(expr, id->name);
    return make_node(ir::CVarRefExpr{.name = id->name, .width = 32, .is_signed = true});
  }
  if (const auto* mem = std::get_if<lang::MemberExpr>(&expr.node); mem != nullptr) {
    if (mem->member == "size" || mem->member == "num") {
      if (auto aname = resolve_target_array_name(*mem->base, mem->member == "num");
          aname.has_value()) {
        return make_node(ir::CArraySizeExpr{.array_name = std::move(*aname)});
      }
    }
    if (auto red = TryLowerConstraintArrayReduce(*mem->base, mem->member, nullptr, target_cls,
                                                 adhoc_fields, sidx, fb, pkg_ctx, iter_vars,
                                                 captures, expr.loc)) {
      return std::move(*red);
    }
    if (auto oam = TryLowerConstraintObjArrayMember(*mem, target_cls, adhoc_fields, sidx, fb,
                                                    pkg_ctx, iter_vars, captures, expr.loc)) {
      return std::move(*oam);
    }
    if (const auto chain = ResolveCrvFieldChain(expr, target_cls, design_.classes);
        chain.has_value() && !chain->leaf->class_id.IsValid()) {
      return make_node(ir::CVarRefExpr{.name = chain->dotted_name,
                                       .width = chain->leaf->width,
                                       .is_signed = chain->leaf->is_signed});
    }
    // Packed struct sub-field on a target class field (`hdr.addr`, `sub.hdr.addr`) or
    // packed-struct array element (`nd[i].z`, `req.nd[i].z`, `nd[r][c].z`).
    if (auto psm = TryLowerConstraintPackedStructMember(expr, target_cls, adhoc_fields, sidx, fb,
                                                        pkg_ctx, iter_vars, captures, expr.loc)) {
      return std::move(*psm);
    }
    if (adhoc_fields != nullptr) {
      if (const auto k = FormatStdRandTargetKey(expr); k.has_value()) {
        if (const auto ait = adhoc_fields->find(*k); ait != adhoc_fields->end()) {
          return make_node(ir::CVarRefExpr{.name = ait->second.name,
                                           .width = ait->second.width,
                                           .is_signed = ait->second.is_signed});
        }
      }
      if (const auto sc = TryResolveStructMemberChain(expr, sidx, fb);
          sc.has_value() && sc->root_expr != nullptr && sc->width > 0u && sc->index_hops.empty()) {
        if (const auto* rid = std::get_if<lang::IdentExpr>(&sc->root_expr->node);
            rid != nullptr && adhoc_fields->contains(rid->name)) {
          const auto& af = adhoc_fields->at(rid->name);
          auto sl =
              make_node(ir::CSliceExpr{make_node(ir::CVarRefExpr{af.name, af.width, af.is_signed}),
                                       sc->lsb_offset + sc->width - 1u, sc->lsb_offset});
          return sc->is_signed ? make_node(ir::CCastExpr{0u, true, std::move(sl)}) : sl;
        }
        if (std::holds_alternative<lang::IndexExpr>(sc->root_expr->node)) {
          auto [arr_base, idxs] = UnwindIndexExprChain(*sc->root_expr);
          if (const auto* aid = arr_base ? std::get_if<lang::IdentExpr>(&arr_base->node) : nullptr;
              aid != nullptr && aid->package_scope.empty() && aid->scope_chain.empty() &&
              idxs.size() == 1u && adhoc_fields->contains(aid->name)) {
            const auto& af = adhoc_fields->at(aid->name);
            const uint32_t ew = std::max<uint32_t>(1u, af.elem_width);
            const auto* rrt = InferBaseStructType(*sc->root_expr, sidx, fb);
            if (af.is_array && rrt != nullptr && rrt->is_packed && !rrt->is_tagged_union &&
                sc->lsb_offset <= ew && sc->width <= ew - sc->lsb_offset) {
              SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr ie, lower_sub(*idxs[0]));
              ie = normalize_adhoc_idx(af, std::move(ie));
              auto elem =
                  make_node(ir::CArrayIndexExpr{af.name, std::move(ie), ew, af.elem_signed, {}});
              auto sl = make_node(
                  ir::CSliceExpr{std::move(elem), sc->lsb_offset + sc->width - 1u, sc->lsb_offset});
              return sc->is_signed ? make_node(ir::CCastExpr{0u, true, std::move(sl)}) : sl;
            }
          }
        }
      }
    }
    if (target_cls != nullptr && std::holds_alternative<lang::ThisExpr>(mem->base->node)) {
      if (auto pv = LookupClassOrEnclosingValParam(target_cls->id, mem->member)) {
        return make_node(ir::CConstExpr{std::move(*pv)});
      }
      if (const auto sid = LookupClassOrEnclosingStaticField(target_cls, mem->member);
          sid.has_value()) {
        const ir::SimSignal& sig = design_.signals[sid->Index()];
        const uint32_t w = std::max<uint32_t>(1u, sig.width);
        if (sidx.has_value() || fb != nullptr) {
          const std::string ck = fmt::format("__cap_{}_{}", captures.size(), mem->member);
          captures.emplace_back(ck, std::make_unique<ir::IrExpr>(ir::IrExpr{
                                        .node = ir::SignalReadExpr{*sid}, .loc = expr.loc}));
          return make_node(ir::CVarRefExpr{ck, w, sig.is_signed});
        }
        return make_node(ir::CVarRefExpr{mem->member, w, sig.is_signed});
      }
    }
    if (target_cls != nullptr && HasThisRootExpr(expr)) {
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration,
          fmt::format("member '{}' not found on randomize target class '{}'; use 'local::this.{}' "
                      "to reference the enclosing object",
                      mem->member, target_cls->name, mem->member),
          expr.loc));
    }
    if (ExprUsesIterVar(expr, iter_vars))
      return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                         "unsupported expression inside constraint", expr.loc));
    if (sidx.has_value() || fb != nullptr)
      return capture_outer(expr, mem->member);
    return make_node(ir::CVarRefExpr{.name = mem->member, .width = 32, .is_signed = true});
  }
  if (const auto* ix = std::get_if<lang::IndexExpr>(&expr.node); ix != nullptr) {
    if (adhoc_fields != nullptr) {
      if (const auto k = FormatStdRandTargetKey(expr); k.has_value()) {
        if (const auto ait = adhoc_fields->find(*k);
            ait != adhoc_fields->end() && !ait->second.is_array) {
          return make_node(ir::CVarRefExpr{.name = ait->second.name,
                                           .width = ait->second.width,
                                           .is_signed = ait->second.is_signed});
        }
      }
    }
    auto [cur_base, idxs] = UnwindIndexExprChain(expr);
    if (const auto chain = ResolveCrvFieldChain(*cur_base, target_cls, design_.classes);
        chain.has_value() && IsCrvArrayLikeField(*chain->leaf)) {
      const auto& udims = chain->leaf->unpacked_dims;
      if (idxs.size() == 1u || (idxs.size() == udims.size() && IsAllFixedMultiDim(udims))) {
        std::vector<ir::ConstraintExprPtr> lowered_idxs;
        for (const lang::Expr* idx_ast : idxs) {
          SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr ie, lower_sub(*idx_ast));
          lowered_idxs.push_back(std::move(ie));
        }
        return make_node(ir::CArrayIndexExpr{
            chain->dotted_name,
            (idxs.size() == udims.size() && IsAllFixedDims(udims))
                ? BuildFlattenedMultiDimIndexExpr(udims, std::move(lowered_idxs), expr.loc)
                : std::move(lowered_idxs[0]),
            chain->leaf->elem_width,
            chain->leaf->elem_signed,
            {}});
      }
    }
    if (adhoc_fields != nullptr && idxs.size() == 1u && cur_base != nullptr) {
      if (const auto k = FormatStdRandTargetKey(*cur_base); k.has_value()) {
        if (const auto ait = adhoc_fields->find(*k);
            ait != adhoc_fields->end() && ait->second.is_array) {
          SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr ie, lower_sub(*idxs[0]));
          ie = normalize_adhoc_idx(ait->second, std::move(ie));
          return make_node(ir::CArrayIndexExpr{ait->second.name,
                                               std::move(ie),
                                               std::max<uint32_t>(1u, ait->second.elem_width),
                                               ait->second.elem_signed,
                                               {}});
        }
      }
    }
    auto lower_const_arr_idx = [&](const std::vector<Logic4>& celems,
                                   bool try_const_idx) -> Result<ir::ConstraintExprPtr> {
      if (try_const_idx && !refs_target(*ix->index))
        if (auto ci = EvalStaticI64(*ix->index, eval_sidx, fb);
            ci.has_value() && *ci >= 0 && static_cast<size_t>(*ci) < celems.size())
          return make_node(ir::CConstExpr{celems[static_cast<size_t>(*ci)]});
      SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr ie, lower_sub(*ix->index));
      if (auto mux = CrvPureBuildConstArrayMux(celems, ie, expr.loc))
        return mux;
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration, "constant array too large", expr.loc));
    };
    if (const auto* bid = std::get_if<lang::IdentExpr>(&ix->base->node);
        bid && !HasLocalScopeRoot(*ix->base)) {
      const bool shadowed_local =
          fb != nullptr && bid->package_scope.empty() && bid->scope_chain.empty() &&
          (fb->slot_by_name.contains(bid->name) || fb->static_signals.contains(bid->name) ||
           fb->static_arrays.contains(bid->name));
      if (!shadowed_local) {
        if (const auto celems = lookup_const_arr(*bid, true);
            !celems.empty() && celems.size() <= 256u)
          return lower_const_arr_idx(celems, true);
      }
    }
    if (!refs_target(expr) && !(target_cls != nullptr && HasThisRootExpr(*ix->base))) {
      if (auto cv = EvalStaticLogic(expr, eval_sidx, fb); cv.has_value() && cv->IsKnown())
        return make_node(ir::CConstExpr{.value = std::move(*cv)});
      if (sidx.has_value() || fb != nullptr)
        return capture_outer(expr, "idx");
    }
    if (std::holds_alternative<lang::IdentExpr>(ix->base->node)) {
      if (auto sb = CloneWithoutLocalPrefix(*ix->base); sb.has_value()) {
        if (const auto* cid = std::get_if<lang::IdentExpr>(&sb->node)) {
          if (const auto celems = lookup_const_arr(*cid, false);
              !celems.empty() && celems.size() <= 256u)
            return lower_const_arr_idx(celems, false);
        }
      }
    }
    if (idxs.size() == 1u && (HasLocalScopeRoot(*ix->base) || !refs_target(*ix->base))) {
      if (auto oai = TryLowerOuterConstraintArrayIndex(*ix, target_cls, adhoc_fields, sidx, fb,
                                                       pkg_ctx, iter_vars, captures, expr.loc)) {
        return std::move(*oai);
      }
    }
    SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr base_e, lower_sub(*ix->base));
    ir::ConstraintExprPtr idx_e;
    if (!refs_target(*ix->index)) {
      if (auto iv = EvalStaticLogic(*ix->index, eval_sidx, fb); iv.has_value() && iv->IsKnown()) {
        idx_e = make_node(ir::CConstExpr{.value = std::move(*iv)});
      }
    }
    if (!idx_e) {
      SVPP_ASSIGN_OR_RETURN(idx_e, lower_sub(*ix->index));
    }
    return LowerCrvPackedBitOrSlice(*ix->base, std::move(base_e), std::nullopt, std::move(idx_e),
                                    nullptr, target_cls, sidx, fb, expr.loc);
  }
  if (const auto* sl = std::get_if<lang::SliceExpr>(&expr.node); sl != nullptr) {
    const bool lhs_refs = refs_target(*sl->lhs);
    const bool rhs_refs = refs_target(*sl->rhs);
    const auto lhs_r =
        lhs_refs ? Result<Logic4>(std::unexpected(Error::Make(ErrorCode::kElaboration, "")))
                 : EvalStaticLogic(*sl->lhs, eval_sidx, fb);
    const auto rhs_r =
        rhs_refs ? Result<Logic4>(std::unexpected(Error::Make(ErrorCode::kElaboration, "")))
                 : EvalStaticLogic(*sl->rhs, eval_sidx, fb);
    if ((!lhs_r.has_value() || !rhs_r.has_value()) && !refs_target(expr) &&
        !(target_cls != nullptr && HasThisRootExpr(*sl->base)) &&
        (sidx.has_value() || fb != nullptr)) {
      return capture_outer(expr, "slice");
    }
    SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr base_e, lower_sub(*sl->base));
    ir::ConstraintExprPtr lhs_e;
    if (!lhs_refs && lhs_r.has_value() && lhs_r->IsKnown()) {
      lhs_e = make_node(ir::CConstExpr{.value = *lhs_r});
    } else {
      SVPP_ASSIGN_OR_RETURN(lhs_e, lower_sub(*sl->lhs));
    }
    ir::ConstraintExprPtr rhs_e;
    if (!rhs_refs && rhs_r.has_value() && rhs_r->IsKnown()) {
      rhs_e = make_node(ir::CConstExpr{.value = *rhs_r});
    } else {
      SVPP_ASSIGN_OR_RETURN(rhs_e, lower_sub(*sl->rhs));
    }
    return LowerCrvPackedBitOrSlice(*sl->base, std::move(base_e), sl->kind, std::move(lhs_e),
                                    std::move(rhs_e), target_cls, sidx, fb, expr.loc);
  }
  if (const auto* cat = std::get_if<lang::ConcatExpr>(&expr.node)) {
    if (!refs_target(expr))
      if (auto cv = EvalStaticLogic(expr, eval_sidx, fb); cv && cv->IsKnown())
        return make_node(ir::CConstExpr{std::move(*cv)});
    std::vector<ir::ConstraintExprPtr> elems;
    elems.reserve(cat->elements.size());
    for (const lang::ExprPtr& el : cat->elements) {
      SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr ce, lower_sub(*el));
      elems.push_back(std::move(ce));
    }
    return BuildConstraintConcat(elems, expr.loc);
  }
  if (const auto* rep = std::get_if<lang::ReplicateExpr>(&expr.node)) {
    if (!refs_target(expr))
      if (auto cv = EvalStaticLogic(expr, eval_sidx, fb); cv && cv->IsKnown())
        return make_node(ir::CConstExpr{std::move(*cv)});
    const auto cnt_r = EvalStaticI64(*rep->count, eval_sidx, fb);
    if (!cnt_r || *cnt_r < 0 || *cnt_r > 64)
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration, "replication count in constraint must be in [0, 64]", expr.loc));
    std::vector<ir::ConstraintExprPtr> unit_elems, expanded;
    unit_elems.reserve(rep->elements.size());
    for (const lang::ExprPtr& el : rep->elements) {
      SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr ce, lower_sub(*el));
      unit_elems.push_back(std::move(ce));
    }
    expanded.reserve(static_cast<size_t>(*cnt_r) * unit_elems.size());
    for (int64_t c = 0; c < *cnt_r; ++c)
      expanded.insert(expanded.end(), unit_elems.begin(), unit_elems.end());
    return BuildConstraintConcat(expanded, expr.loc);
  }
  if (const auto* u = std::get_if<lang::UnaryExpr>(&expr.node); u != nullptr) {
    SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr op, lower_sub(*u->operand));
    return make_node(ir::CUnaryExpr{.op = MapConstraintUnaryOp(u->op), .operand = std::move(op)});
  }
  if (const auto* b = std::get_if<lang::BinaryExpr>(&expr.node); b != nullptr) {
    if (IsCrvStringEqOp(b->op) && b->lhs && b->rhs) {
      if (!refs_target(expr)) {
        if (auto ls = EvalStaticString(*b->lhs, eval_sidx, fb); ls.has_value()) {
          if (auto rs = EvalStaticString(*b->rhs, eval_sidx, fb); rs.has_value()) {
            const bool eq = (*ls == *rs);
            const bool r =
                (b->op == lang::BinaryOp::kEq || b->op == lang::BinaryOp::kCaseEq) ? eq : !eq;
            return make_node(ir::CConstExpr{Logic4::FromU64(1u, r, false)});
          }
        }
      }
      if (sidx.has_value() || fb != nullptr) {
        auto sig_k = [](const ir::SimSignal& s) noexcept -> uint8_t {
          return (s.hvl_kind == ir::HvlKind::kString) ? 1u
                 : ((s.hvl_kind == ir::HvlKind::kNone && s.enum_id.has_value()) ? 2u : 0u);
        };
        auto probe_leaf = [&](const lang::Expr& se) -> uint8_t {
          if (const auto* sid = std::get_if<lang::IdentExpr>(&se.node)) {
            if (sidx && sid->package_scope.empty() && sid->scope_chain.empty())
              if (const auto s = LookupScopeSignal(*sidx, sid->name)) return sig_k(design_.signals[s->Index()]);
            if (const auto ps = LookupPackageGlobalSignal(*sid, sidx, fb, se.loc)) return sig_k(design_.signals[ps->Index()]);
            return EvalStaticString(se, eval_sidx, fb).has_value() ? 1u : 0u;
          }
          if (const auto* sm = std::get_if<lang::MemberExpr>(&se.node); sm && sm->base) {
            if (const auto* c = InferClassDefOfExpr(*sm->base, sidx, fb)) {
              if (const auto it = c->field_index.find(sm->member); it != c->field_index.end()) {
                const auto& fm = c->fields[it->second];
                return (fm.hvl_kind == ir::HvlKind::kString) ? 1u
                       : ((fm.hvl_kind == ir::HvlKind::kNone && !fm.is_array && fm.enum_id) ? 2u : 0u);
              }
              if (const auto sit = c->static_fields.find(sm->member); sit != c->static_fields.end())
                return sig_k(design_.signals[sit->second.Index()]);
            }
            if (const auto ch = TryResolveStructMemberChain(se, sidx, fb);
                ch && ch->leaf_field && ch->leaf_field->unpacked_dims.empty())
              return ch->leaf_field->is_string ? 1u : 0u;
            if (const auto hb = ResolveHierOrIfaceMemberBinding(*sm->base, sm->member, sidx, fb); hb.signal)
              return sig_k(design_.signals[hb.signal->Index()]);
          } else if (std::holds_alternative<lang::IndexExpr>(se.node)) {
            auto [ib, idxs] = UnwindIndexExprChain(se);
            if (const auto* bid = ib ? std::get_if<lang::IdentExpr>(&ib->node) : nullptr) {
              if (sidx && bid->package_scope.empty() && bid->scope_chain.empty()) {
                if (const auto a = LookupFrameArray(*sidx, bid->name, fb))
                  return design_.arrays[a->Index()].hvl_elem_kind == ir::HvlKind::kString ? 1u : 0u;
                if (const auto s = LookupScopeSignal(*sidx, bid->name))
                  return design_.signals[s->Index()].hvl_elem_is_string ? 1u : 0u;
              }
              if (const auto pa = LookupPackageArray(*bid, sidx, fb))
                return design_.arrays[pa->Index()].hvl_elem_kind == ir::HvlKind::kString ? 1u : 0u;
              if (const auto ps = LookupPackageGlobalSignal(*bid, sidx, fb, ib->loc))
                return design_.signals[ps->Index()].hvl_elem_is_string ? 1u : 0u;
            } else if (const auto* bm = ib ? std::get_if<lang::MemberExpr>(&ib->node) : nullptr; bm && bm->base) {
              if (const auto* c = InferClassDefOfExpr(*bm->base, sidx, fb))
                if (const auto it = c->field_index.find(bm->member); it != c->field_index.end())
                  return c->fields[it->second].hvl_elem_is_string ? 1u : 0u;
              if (const auto ch = TryResolveStructMemberChain(*ib, sidx, fb); ch && ch->leaf_field)
                return (ch->leaf_field->is_string && !ch->leaf_field->unpacked_dims.empty()) ? 1u : 0u;
            }
          }
          return 0u;
        };
        if (auto cap_r = PrepareNonRandCrvStringCmp(
                expr, target_cls, design_, fb, current_class_, adhoc_fields, iter_vars,
                ActiveRandReceiverSlot(), probe_leaf)) {
          if (!cap_r->has_value()) return std::unexpected(std::move(*cap_r).error());
          return capture_outer(**cap_r, "streq");
        }
      }
    }
    SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr le, lower_sub(*b->lhs));
    SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr re, lower_sub(*b->rhs));
    return make_node(ir::CBinaryExpr{MapConstraintBinaryOp(b->op), std::move(le), std::move(re)});
  }
  if (const auto* t = std::get_if<lang::TernaryExpr>(&expr.node); t != nullptr) {
    SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr ce, lower_sub(*t->cond));
    SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr te, lower_sub(*t->then_expr));
    SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr ee, lower_sub(*t->else_expr));
    return make_node(ir::CTernaryExpr{std::move(ce), std::move(te), std::move(ee)});
  }
  if (const auto* ie = std::get_if<lang::InsideExpr>(&expr.node); ie != nullptr) {
    SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr val, lower_sub(*ie->value));
    ir::CInsideExpr out{.value = std::move(val), .ranges = {}};
    auto cap_hvl_arr = [&](const OuterArrayCapture& cap, ir::IrExprPtr lowered) {
      const std::string ck = RegisterCrvOuterArrayCapture(cap, std::move(lowered), captures);
      return make_node(ir::CVarRefExpr{ck, cap.elem_width, cap.elem_signed});
    };
    for (const lang::InsideRange& r : ie->ranges) {
      auto push_r = [&](ir::ConstraintExprPtr lo, ir::ConstraintExprPtr hi) {
        out.ranges.push_back(
            ir::CInsideRange{std::move(lo), std::move(hi), r.is_tol_plus_minus, r.is_tol_plus_pct});
      };
      if (r.high == nullptr) {
        ir::ConstraintExprPtr arr_lo;
        bool matched_target = false;
        if (const auto chain = ResolveCrvFieldChain(*r.low, target_cls, design_.classes);
            chain.has_value()) {
          matched_target = true;
          if (IsCrvArrayLikeField(*chain->leaf))
            arr_lo = make_node(ir::CVarRefExpr{chain->dotted_name,
                                               std::max<uint32_t>(1u, chain->leaf->elem_width),
                                               chain->leaf->elem_signed});
        } else if (const auto* aid = std::get_if<lang::IdentExpr>(&r.low->node);
                   aid && aid->package_scope.empty() && aid->scope_chain.empty() &&
                   iter_vars.contains(aid->name)) {
          matched_target = true;
        } else if (adhoc_fields != nullptr) {
          if (const auto k = FormatStdRandTargetKey(*r.low); k.has_value()) {
            if (const auto ait = adhoc_fields->find(*k); ait != adhoc_fields->end()) {
              matched_target = true;
              if (ait->second.is_array) {
                arr_lo = make_node(ir::CVarRefExpr{ait->second.name,
                                                   std::max<uint32_t>(1u, ait->second.elem_width),
                                                   ait->second.elem_signed});
              }
            }
          }
        }
        if (!arr_lo && !matched_target) {
          std::optional<lang::Expr> stripped;
          if (HasLocalScopeRoot(*r.low))
            if (auto cl = CloneWithoutLocalPrefix(*r.low); cl.has_value())
              stripped = std::move(*cl);
          const lang::Expr& probe = stripped.has_value() ? *stripped : *r.low;
          if (const auto* aid = std::get_if<lang::IdentExpr>(&probe.node)) {
            if (const auto celems = lookup_const_arr(*aid, !stripped.has_value());
                !celems.empty()) {
              for (const Logic4& lv : celems)
                push_r(make_node(ir::CConstExpr{lv}), nullptr);
              continue;
            }
            if (!stripped.has_value() && aid->package_scope.empty() && aid->scope_chain.empty() &&
                (sidx || fb)) {
              if (const auto tsid = LookupClassOrEnclosingStaticField(target_cls, aid->name))
                if (const auto cap =
                        CrvOuterCapFromSignal(design_.signals[tsid->Index()], aid->name)) {
                  push_r(
                      cap_hvl_arr(*cap, std::make_unique<ir::IrExpr>(ir::IrExpr{
                                            .node = ir::SignalReadExpr{*tsid}, .loc = expr.loc})),
                      nullptr);
                  continue;
                }
            }
            if (aid->package_scope.empty() && aid->scope_chain.empty() && sidx) {
              if (const auto arr_id = LookupFrameArray(*sidx, aid->name, fb)) {
                if (AppendCrvSimArrayInsideRanges(*arr_id, design_.arrays[arr_id->Index()],
                                                  aid->name, r, captures, out.ranges, expr.loc))
                  continue;
              }
            }
          }
          if (const auto cap = DetectOuterConstraintArray(*r.low, target_cls, sidx, fb)) {
            const lang::Expr& cap_expr = cap->stripped_expr ? *cap->stripped_expr : *r.low;
            SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr lowered_outer,
                                  LowerExpr(cap_expr, sidx, fb, nullptr, pkg_ctx));
            arr_lo = cap_hvl_arr(*cap, std::move(lowered_outer));
          }
        }
        if (arr_lo) {
          push_r(std::move(arr_lo), nullptr);
          continue;
        }
      }
      const bool dollar_ok = r.high && !r.is_tol_plus_minus && !r.is_tol_plus_pct;
      auto lower_bound = [&](const lang::Expr& b, bool is_hi) -> Result<ir::ConstraintExprPtr> {
        if (dollar_ok && std::holds_alternative<lang::DollarExpr>(b.node))
          return MakeConstraintDollarBound(*out.value, is_hi, b.loc);
        return lower_sub(b);
      };
      SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr lo, lower_bound(*r.low, false));
      ir::ConstraintExprPtr hi;
      if (r.high != nullptr) {
        SVPP_ASSIGN_OR_RETURN(hi, lower_bound(*r.high, true));
      }
      push_r(std::move(lo), std::move(hi));
    }
    return make_node(std::move(out));
  }
  if (const auto* cast = std::get_if<lang::CastExpr>(&expr.node)) {
    SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr op, lower_sub(*cast->operand));
    SVPP_ASSIGN_OR_RETURN(ir::CCastExpr cc,
                          ResolveCrvCastExpr(*cast, std::move(op), sidx, eval_sidx, fb, expr.loc));
    return make_node(std::move(cc));
  }
  if (const auto* call = std::get_if<lang::CallExpr>(&expr.node)) {
    if (const auto* mem = std::get_if<lang::MemberExpr>(&call->callee->node)) {
      if ((mem->member == "size" || mem->member == "num") && call->args.empty()) {
        if (auto aname = resolve_target_array_name(*mem->base, mem->member == "num"))
          return make_node(ir::CArraySizeExpr{std::move(*aname)});
        if (target_cls != nullptr && HasThisRootExpr(*mem->base))
          return std::unexpected(Error::Make(
              ErrorCode::kElaboration,
              fmt::format("member not found on randomize target class '{}'; use 'local::this' "
                          "to reference the enclosing object",
                          target_cls->name),
              expr.loc));
        if (ExprUsesIterVar(expr, iter_vars))
          return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                             "unsupported expression inside constraint", expr.loc));
        if (sidx || fb)
          return capture_outer(expr, "size");
      }
      if (auto red =
              TryLowerConstraintArrayReduce(*mem->base, mem->member, call, target_cls, adhoc_fields,
                                            sidx, fb, pkg_ctx, iter_vars, captures, expr.loc))
        return std::move(*red);
    }
    if (const auto* cid = std::get_if<lang::IdentExpr>(&call->callee->node);
        cid && cid->package_scope.empty() && cid->scope_chain.empty() && !call->args.empty()) {
      if (const auto sf_kind = MapCrvSysFuncName(cid->name)) {
        SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr arg, lower_sub(*call->args[0]));
        return make_node(ir::CSysFuncExpr{*sf_kind, std::move(arg)});
      }
      if (cid->name == "$bits" && call->args.size() == 1u && call->args[0]) {
        const lang::Expr& arg = *call->args[0];
        if (auto tq = TryLowerTargetFieldQuery("$bits", arg, target_cls, design_.classes,
                                               adhoc_fields, 1, expr.loc))
          return tq;
        if (const auto* aid = std::get_if<lang::IdentExpr>(&arg.node);
            aid && aid->package_scope.empty() && aid->scope_chain.empty()) {
          if (const auto iit = iter_vars.find(aid->name); iit != iter_vars.end())
            return make_node(ir::CConstExpr{Logic4::FromU64(32u, iit->second.first, true)});
          if (adhoc_fields && adhoc_fields->contains(aid->name)) {
            const auto& af = adhoc_fields->at(aid->name);
            return make_node(
                ir::CConstExpr{Logic4::FromU64(32u, std::max<uint32_t>(1u, af.width), true)});
          }
        }
        if (auto bits_e = TryLowerBitsCall(*call, sidx, fb, pkg_ctx, expr.loc); bits_e && *bits_e)
          if (const auto* ce = std::get_if<ir::ConstExpr>(&(**bits_e)->node))
            return make_node(ir::CConstExpr{ce->value});
        if (auto ev = EvalStaticLogic(expr, eval_sidx, fb); ev && ev->IsKnown())
          return make_node(ir::CConstExpr{std::move(*ev)});
        if (refs_target(arg)) {
          std::vector<std::pair<std::string, ir::IrExprPtr>> tmp_caps;
          if (auto a_ir = LowerConstraintExpr(arg, target_cls, adhoc_fields, sidx, fb, pkg_ctx,
                                              iter_vars, tmp_caps))
            return make_node(
                ir::CConstExpr{Logic4::FromU64(32u, InferConstraintExprWidth(**a_ir), true)});
        }
        return make_node(ir::CConstExpr{Logic4::FromU64(
            32u, std::max<uint32_t>(1u, InferAstExprWidth(arg, eval_sidx, fb)), true)});
      }
      if (IsCrvArrayQueryFuncName(cid->name) && call->args[0]) {
        const int64_t dim = (call->args.size() >= 2u && call->args[1])
                                ? EvalStaticI64(*call->args[1], eval_sidx, fb).value_or(1)
                                : 1;
        if (auto tq = TryLowerTargetFieldQuery(cid->name, *call->args[0], target_cls,
                                               design_.classes, adhoc_fields, dim, expr.loc))
          return tq;
        SVPP_ASSIGN_OR_RETURN(lang::Expr stripped_call, CloneWithoutLocalPrefix(expr));
        const auto* scall = std::get_if<lang::CallExpr>(&stripped_call.node);
        const auto aq = EvalArrayQuery(scall ? *scall : *call, sidx, fb, pkg_ctx);
        if (aq.const_value)
          return make_node(ir::CConstExpr{*aq.const_value});
        if ((aq.dyn_dim1 || aq.needs_runtime_dim) && (sidx || fb) &&
            !ExprUsesIterVar(expr, iter_vars))
          return capture_outer(stripped_call, "arrq");
      }
    }
    if (!refs_target(expr) && !ExprUsesIterVar(expr, iter_vars)) {
      if (!sidx.has_value() && fb == nullptr) {
        if (auto ev = EvalStaticLogic(expr, eval_sidx, nullptr); ev.has_value() && ev->IsKnown()) {
          return make_node(ir::CConstExpr{std::move(*ev)});
        }
      } else {
        SVPP_ASSIGN_OR_RETURN(lang::Expr cap_expr, CloneWithoutLocalPrefix(expr));
        RewriteCrvCapturedCallExpr(cap_expr, *call, ActiveRandReceiverSlot(), target_cls,
                                   current_class_, design_.classes);
        return capture_outer(cap_expr, "call");
      }
    }
    if (auto inlined = TryInlinePureConstraintCall(*call, target_cls, adhoc_fields, sidx, fb,
                                                   pkg_ctx, iter_vars, captures, expr.loc);
        inlined.has_value()) {
      return std::move(*inlined);
    }
  }
  return std::unexpected(
      Error::Make(ErrorCode::kElaboration, "unsupported expression inside constraint", expr.loc));
}

}  // namespace svpp::frontend::detail
