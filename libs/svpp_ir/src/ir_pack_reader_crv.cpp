// =============================================================================
// svpp_ir/src/ir_pack_reader_crv.cpp — CRV Constraint Arena Hydrator
// =============================================================================

/// @file ir_pack_reader_crv.cpp
/// @brief Cycle-checked, DAG-memoized FlatBuffers SoA hydrator for
///        `ConstraintsSection` (`ConstraintExpr`, `ConstraintItem`,
///        `ConstraintBlockIR`, `ConstraintClassIR`, and `RandFieldDecl`).

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "ir_pack_internal.hpp"

namespace svpp::ir::ir_cache_detail {

namespace {

struct CrvVisitGuard {
  uint8_t& slot;
  explicit CrvVisitGuard(uint8_t& s) noexcept : slot(s) { slot = 1u; }
  ~CrvVisitGuard() { slot = 0u; }
  CrvVisitGuard(const CrvVisitGuard&) = delete;
  CrvVisitGuard& operator=(const CrvVisitGuard&) = delete;
};

template <typename Vec>
Result<const typename Vec::return_type> CheckedGet(const Vec* vec, uint32_t idx, const char* msg) {
  if (vec == nullptr || idx >= vec->size()) {
    return std::unexpected(Error::Make(ErrorCode::kIo, msg));
  }
  return vec->Get(idx);
}

Result<ir::ConstraintExprPtr> HydrateConstraintExpr(PackReaderCtx& ctx, uint32_t cexpr_id);
Result<ir::ConstraintItem> HydrateConstraintItem(PackReaderCtx& ctx, uint32_t citem_id);

Result<std::vector<ir::CIndexedPathHop>> HydratePathHops(PackReaderCtx& ctx,
                                                         const flatbuffers::Vector<uint32_t>* ids) {
  std::vector<ir::CIndexedPathHop> out;
  if (ids == nullptr) {
    return out;
  }
  const auto* hops = ctx.constraints != nullptr ? ctx.constraints->hops() : nullptr;
  SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::CIndexedPathHop>(ids->size()));
  out.reserve(ids->size());
  for (uint32_t hid : *ids) {
    SVPP_ASSIGN_OR_RETURN(const auto* hfb, CheckedGet(hops, hid, "CIndexedPathHop ID OOB"));
    ir::CIndexedPathHop hop;
    SVPP_ASSIGN_OR_RETURN(hop.array_name, ctx.GetStr(hfb->array_name_str()));
    SVPP_ASSIGN_OR_RETURN(hop.index, HydrateConstraintExpr(ctx, hfb->index_cexpr()));
    SVPP_ASSIGN_OR_RETURN(hop.member_suffix, ctx.GetStr(hfb->member_suffix_str()));
    out.push_back(std::move(hop));
  }
  return out;
}

Result<ir::ConstraintExprPtr> HydrateConstraintExpr(PackReaderCtx& ctx, uint32_t cexpr_id) {
  if (cexpr_id == kNoId) {
    return ir::ConstraintExprPtr{};
  }
  const auto* sec = ctx.constraints;
  if (sec == nullptr || sec->c_exprs() == nullptr || cexpr_id >= sec->c_exprs()->size()) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "ConstraintExpr ID out of bounds"));
  }
  if (ctx.cexpr_state[cexpr_id] == 2u) {
    return ctx.cexpr_cache[cexpr_id];
  }
  if (ctx.cexpr_state[cexpr_id] == 1u) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "cycle detected in ConstraintExpr arena"));
  }
  PackReadDepthGuard dg(ctx);
  if (!dg.entered) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "ConstraintExpr recursion limit exceeded"));
  }
  SVPP_RETURN_IF_ERROR(ctx.BumpBudget());
  ctx.cexpr_state[cexpr_id] = 1u;

  const auto* hdr = sec->c_exprs()->Get(cexpr_id);
  auto e = std::make_shared<ir::ConstraintExpr>();
  e->loc = UnpackLoc(hdr->loc());
  const uint32_t pidx = hdr->payload_idx();

  switch (hdr->kind()) {
    case 1u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(sec->c_consts(), pidx, "bad CConstExpr"));
      SVPP_ASSIGN_OR_RETURN(auto val, ctx.GetLogic4(fb->logic4_id()));
      e->node = ir::CConstExpr{.value = std::move(val)};
      break;
    }
    case 2u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(sec->c_var_refs(), pidx, "bad CVarRefExpr"));
      SVPP_ASSIGN_OR_RETURN(auto nm, ctx.GetStr(fb->name_str()));
      e->node = ir::CVarRefExpr{
          .name = std::move(nm), .width = fb->width(), .is_signed = fb->is_signed() != 0u};
      break;
    }
    case 3u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb,
                            CheckedGet(sec->c_array_indices(), pidx, "bad CArrayIndexExpr"));
      ir::CArrayIndexExpr a;
      SVPP_ASSIGN_OR_RETURN(a.array_name, ctx.GetStr(fb->array_name_str()));
      SVPP_ASSIGN_OR_RETURN(a.index, HydrateConstraintExpr(ctx, fb->index_cexpr()));
      a.elem_width = fb->elem_width();
      a.elem_signed = fb->elem_signed();
      SVPP_ASSIGN_OR_RETURN(a.field_suffix, ctx.GetStr(fb->field_suffix_str()));
      SVPP_ASSIGN_OR_RETURN(a.outer_hops, HydratePathHops(ctx, fb->outer_hop_ids()));
      e->node = std::move(a);
      break;
    }
    case 4u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb,
                            CheckedGet(sec->c_array_sizes(), pidx, "bad CArraySizeExpr"));
      ir::CArraySizeExpr as;
      SVPP_ASSIGN_OR_RETURN(as.array_name, ctx.GetStr(fb->array_name_str()));
      SVPP_ASSIGN_OR_RETURN(as.outer_hops, HydratePathHops(ctx, fb->outer_hop_ids()));
      e->node = std::move(as);
      break;
    }
    case 5u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb,
                            CheckedGet(sec->c_array_reduces(), pidx, "bad CArrayReduceExpr"));
      ir::CArrayReduceExpr ar;
      SVPP_ASSIGN_OR_RETURN(ar.array_name, ctx.GetStr(fb->array_name_str()));
      SVPP_ASSIGN_OR_RETURN(ar.op, (CheckedEnum<ir::CArrayReduceOp, ir::CArrayReduceOp::kXor>(
                                       fb->op(), "invalid CArrayReduceOp")));
      SVPP_ASSIGN_OR_RETURN(ar.with_expr, HydrateConstraintExpr(ctx, fb->with_cexpr()));
      SVPP_ASSIGN_OR_RETURN(ar.item_var, ctx.GetStr(fb->item_var_str()));
      SVPP_ASSIGN_OR_RETURN(ar.index_var, ctx.GetStr(fb->index_var_str()));
      ar.elem_width = fb->elem_width();
      ar.elem_signed = (fb->flags() & 1u) != 0u;
      ar.is_obj_array = (fb->flags() & 2u) != 0u;
      e->node = std::move(ar);
      break;
    }
    case 6u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(sec->c_unaries(), pidx, "bad CUnaryExpr"));
      ir::CUnaryExpr u;
      SVPP_ASSIGN_OR_RETURN(
          u.op, (CheckedEnum<ir::CUnaryOp, ir::CUnaryOp::kRedXnor>(fb->op(), "invalid CUnaryOp")));
      SVPP_ASSIGN_OR_RETURN(u.operand, HydrateConstraintExpr(ctx, fb->operand_cexpr()));
      e->node = std::move(u);
      break;
    }
    case 7u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(sec->c_binaries(), pidx, "bad CBinaryExpr"));
      ir::CBinaryExpr b;
      SVPP_ASSIGN_OR_RETURN(
          b.op, (CheckedEnum<ir::CBinaryOp, ir::CBinaryOp::kAShr>(fb->op(), "invalid CBinaryOp")));
      SVPP_ASSIGN_OR_RETURN(b.lhs, HydrateConstraintExpr(ctx, fb->lhs_cexpr()));
      SVPP_ASSIGN_OR_RETURN(b.rhs, HydrateConstraintExpr(ctx, fb->rhs_cexpr()));
      e->node = std::move(b);
      break;
    }
    case 8u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb,
                            CheckedGet(sec->c_ternaries(), pidx, "bad CTernaryExpr"));
      ir::CTernaryExpr t;
      SVPP_ASSIGN_OR_RETURN(t.cond, HydrateConstraintExpr(ctx, fb->cond_cexpr()));
      SVPP_ASSIGN_OR_RETURN(t.then_expr, HydrateConstraintExpr(ctx, fb->then_cexpr()));
      SVPP_ASSIGN_OR_RETURN(t.else_expr, HydrateConstraintExpr(ctx, fb->else_cexpr()));
      e->node = std::move(t);
      break;
    }
    case 9u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(sec->c_slices(), pidx, "bad CSliceExpr"));
      ir::CSliceExpr s;
      SVPP_ASSIGN_OR_RETURN(s.base, HydrateConstraintExpr(ctx, fb->base_cexpr()));
      s.msb = fb->msb();
      s.lsb = fb->lsb();
      e->node = std::move(s);
      break;
    }
    case 10u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(sec->c_casts(), pidx, "bad CCastExpr"));
      ir::CCastExpr c;
      c.target_width = fb->target_width();
      if ((fb->flags() & 1u) != 0u) {
        c.target_signed = (fb->flags() & 2u) != 0u;
      }
      SVPP_ASSIGN_OR_RETURN(c.operand, HydrateConstraintExpr(ctx, fb->operand_cexpr()));
      e->node = std::move(c);
      break;
    }
    case 11u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(sec->c_sysfuncs(), pidx, "bad CSysFunc"));
      ir::CSysFuncExpr sf;
      SVPP_ASSIGN_OR_RETURN(sf.kind, (CheckedEnum<ir::CSysFunc, ir::CSysFunc::kUnsigned>(
                                         fb->kind(), "invalid CSysFunc")));
      SVPP_ASSIGN_OR_RETURN(sf.arg, HydrateConstraintExpr(ctx, fb->arg_cexpr()));
      e->node = std::move(sf);
      break;
    }
    case 12u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(sec->c_insides(), pidx, "bad CInsideExpr"));
      ir::CInsideExpr in;
      SVPP_ASSIGN_OR_RETURN(in.value, HydrateConstraintExpr(ctx, fb->value_cexpr()));
      if (fb->ranges() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::CInsideRange>(fb->ranges()->size()));
        in.ranges.reserve(fb->ranges()->size());
        for (const auto* rg : *fb->ranges()) {
          ir::CInsideRange r;
          SVPP_ASSIGN_OR_RETURN(r.low, HydrateConstraintExpr(ctx, rg->low_cexpr()));
          SVPP_ASSIGN_OR_RETURN(r.high, HydrateConstraintExpr(ctx, rg->high_cexpr()));
          r.is_tol_plus_minus = (rg->flags() & 1u) != 0u;
          r.is_tol_plus_pct = (rg->flags() & 2u) != 0u;
          in.ranges.push_back(std::move(r));
        }
      }
      e->node = std::move(in);
      break;
    }
    case 13u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb,
                            CheckedGet(sec->c_loop_folds(), pidx, "bad CLoopFoldExpr"));
      ir::CLoopFoldExpr lf;
      SVPP_ASSIGN_OR_RETURN(lf.iter_var, ctx.GetStr(fb->iter_var_str()));
      lf.iter_width = fb->iter_width();
      const uint8_t fl = fb->flags();
      lf.iter_signed = (fl & (1u << 0u)) != 0u;
      lf.cond_signed = (fl & (1u << 1u)) != 0u;
      lf.result_signed = (fl & (1u << 2u)) != 0u;
      lf.reverse_fold = (fl & (1u << 3u)) != 0u;
      SVPP_ASSIGN_OR_RETURN(lf.init_expr, HydrateConstraintExpr(ctx, fb->init_cexpr()));
      SVPP_ASSIGN_OR_RETURN(lf.limit_expr, HydrateConstraintExpr(ctx, fb->limit_cexpr()));
      SVPP_ASSIGN_OR_RETURN(lf.cond_op, (CheckedEnum<ir::CBinaryOp, ir::CBinaryOp::kAShr>(
                                            fb->cond_op(), "invalid CLoopFold cond_op")));
      lf.cmp_width = fb->cmp_width();
      SVPP_ASSIGN_OR_RETURN(lf.step_expr, HydrateConstraintExpr(ctx, fb->step_cexpr()));
      SVPP_ASSIGN_OR_RETURN(lf.acc_var, ctx.GetStr(fb->acc_var_str()));
      lf.result_width = fb->result_width();
      SVPP_ASSIGN_OR_RETURN(lf.init_acc, HydrateConstraintExpr(ctx, fb->init_acc_cexpr()));
      SVPP_ASSIGN_OR_RETURN(lf.body_expr, HydrateConstraintExpr(ctx, fb->body_cexpr()));
      lf.max_iters = fb->max_iters();
      e->node = std::move(lf);
      break;
    }
    default:
      ctx.cexpr_state[cexpr_id] = 0u;
      return std::unexpected(Error::Make(ErrorCode::kIo, "unknown ConstraintExpr kind in IR pack"));
  }

  ctx.cexpr_cache[cexpr_id] = e;
  ctx.cexpr_state[cexpr_id] = 2u;
  return e;
}

Result<std::vector<ir::ConstraintItem>> HydrateConstraintItemVec(
    PackReaderCtx& ctx, const flatbuffers::Vector<uint32_t>* ids) {
  std::vector<ir::ConstraintItem> out;
  if (ids == nullptr) {
    return out;
  }
  SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::ConstraintItem>(ids->size()));
  out.reserve(ids->size());
  for (uint32_t iid : *ids) {
    SVPP_ASSIGN_OR_RETURN(auto it, HydrateConstraintItem(ctx, iid));
    out.push_back(std::move(it));
  }
  return out;
}

Result<ir::ConstraintItem> HydrateConstraintItem(PackReaderCtx& ctx, uint32_t citem_id) {
  const auto* sec = ctx.constraints;
  if (sec == nullptr || sec->c_items() == nullptr || citem_id >= sec->c_items()->size()) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "ConstraintItem ID out of bounds"));
  }
  if (ctx.citem_visiting[citem_id] != 0u) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "cycle detected in ConstraintItem arena"));
  }
  PackReadDepthGuard dg(ctx);
  if (!dg.entered) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "ConstraintItem recursion limit exceeded"));
  }
  SVPP_RETURN_IF_ERROR(ctx.BumpBudget());
  CrvVisitGuard vg(ctx.citem_visiting[citem_id]);

  const auto* hdr = sec->c_items()->Get(citem_id);
  ir::ConstraintItem item;
  item.loc = UnpackLoc(hdr->loc());
  const uint32_t pidx = hdr->payload_idx();

  switch (hdr->kind()) {
    case 1u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(sec->ci_exprs(), pidx, "bad CItemExpr"));
      ir::ConstraintExprItem ci;
      SVPP_ASSIGN_OR_RETURN(ci.expr, HydrateConstraintExpr(ctx, fb->cexpr()));
      ci.is_soft = (fb->flags() & 1u) != 0u;
      ci.is_disable_soft = (fb->flags() & 2u) != 0u;
      item.node = std::move(ci);
      return item;
    }
    case 2u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(sec->ci_dists(), pidx, "bad CItemDist"));
      ir::DistConstraintItem dc;
      SVPP_ASSIGN_OR_RETURN(dc.target, HydrateConstraintExpr(ctx, fb->target_cexpr()));
      if (fb->items() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::DistItemIR>(fb->items()->size()));
        dc.items.reserve(fb->items()->size());
        for (const auto* di : *fb->items()) {
          ir::DistItemIR d_item;
          SVPP_ASSIGN_OR_RETURN(d_item.low, HydrateConstraintExpr(ctx, di->low_cexpr()));
          SVPP_ASSIGN_OR_RETURN(d_item.high, HydrateConstraintExpr(ctx, di->high_cexpr()));
          SVPP_ASSIGN_OR_RETURN(d_item.weight, HydrateConstraintExpr(ctx, di->weight_cexpr()));
          SVPP_ASSIGN_OR_RETURN(d_item.kind,
                                (CheckedEnum<ir::DistWeightKind, ir::DistWeightKind::kPerRange>(
                                    di->kind(), "invalid DistWeightKind")));
          dc.items.push_back(std::move(d_item));
        }
      }
      dc.is_soft = fb->is_soft();
      item.node = std::move(dc);
      return item;
    }
    case 3u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb,
                            CheckedGet(sec->ci_solve_orders(), pidx, "bad CItemSolveOrder"));
      ir::SolveOrderItem so;
      if (fb->before_strs() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<std::string>(fb->before_strs()->size()));
        so.before.reserve(fb->before_strs()->size());
        for (uint32_t sid : *fb->before_strs()) {
          SVPP_ASSIGN_OR_RETURN(auto s, ctx.GetStr(sid));
          so.before.push_back(std::move(s));
        }
      }
      if (fb->after_strs() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<std::string>(fb->after_strs()->size()));
        so.after.reserve(fb->after_strs()->size());
        for (uint32_t sid : *fb->after_strs()) {
          SVPP_ASSIGN_OR_RETURN(auto s, ctx.GetStr(sid));
          so.after.push_back(std::move(s));
        }
      }
      if (fb->before_cexprs() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::ConstraintExprPtr>(fb->before_cexprs()->size()));
        so.before_exprs.reserve(fb->before_cexprs()->size());
        for (uint32_t eid : *fb->before_cexprs()) {
          SVPP_ASSIGN_OR_RETURN(auto e, HydrateConstraintExpr(ctx, eid));
          so.before_exprs.push_back(std::move(e));
        }
      }
      if (fb->after_cexprs() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::ConstraintExprPtr>(fb->after_cexprs()->size()));
        so.after_exprs.reserve(fb->after_cexprs()->size());
        for (uint32_t eid : *fb->after_cexprs()) {
          SVPP_ASSIGN_OR_RETURN(auto e, HydrateConstraintExpr(ctx, eid));
          so.after_exprs.push_back(std::move(e));
        }
      }
      item.node = std::move(so);
      return item;
    }
    case 4u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb,
                            CheckedGet(sec->ci_implications(), pidx, "bad CItemImplication"));
      ir::ImplicationConstraintItem imp;
      SVPP_ASSIGN_OR_RETURN(imp.cond, HydrateConstraintExpr(ctx, fb->cond_cexpr()));
      SVPP_ASSIGN_OR_RETURN(imp.body, HydrateConstraintItemVec(ctx, fb->body_citems()));
      item.node = std::move(imp);
      return item;
    }
    case 5u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb,
                            CheckedGet(sec->ci_if_elses(), pidx, "bad CItemIfElse"));
      ir::IfElseConstraintItem ie;
      SVPP_ASSIGN_OR_RETURN(ie.cond, HydrateConstraintExpr(ctx, fb->cond_cexpr()));
      SVPP_ASSIGN_OR_RETURN(ie.then_body, HydrateConstraintItemVec(ctx, fb->then_citems()));
      SVPP_ASSIGN_OR_RETURN(ie.else_body, HydrateConstraintItemVec(ctx, fb->else_citems()));
      item.node = std::move(ie);
      return item;
    }
    case 6u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(sec->ci_uniques(), pidx, "bad CItemUnique"));
      ir::UniqueConstraintItem uq;
      if (fb->target_cexprs() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::ConstraintExprPtr>(fb->target_cexprs()->size()));
        uq.targets.reserve(fb->target_cexprs()->size());
        for (uint32_t eid : *fb->target_cexprs()) {
          SVPP_ASSIGN_OR_RETURN(auto t, HydrateConstraintExpr(ctx, eid));
          uq.targets.push_back(std::move(t));
        }
      }
      item.node = std::move(uq);
      return item;
    }
    case 7u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb,
                            CheckedGet(sec->ci_foreaches(), pidx, "bad CItemForeach"));
      ir::ForeachConstraintItem fe;
      SVPP_ASSIGN_OR_RETURN(fe.array_name, ctx.GetStr(fb->array_name_str()));
      SVPP_ASSIGN_OR_RETURN(fe.iter_var, ctx.GetStr(fb->iter_var_str()));
      SVPP_ASSIGN_OR_RETURN(fe.outer_hops, HydratePathHops(ctx, fb->outer_hop_ids()));
      SVPP_ASSIGN_OR_RETURN(fe.body, HydrateConstraintItemVec(ctx, fb->body_citems()));
      item.node = std::move(fe);
      return item;
    }
    default:
      return std::unexpected(Error::Make(ErrorCode::kIo, "unknown ConstraintItem kind in IR pack"));
  }
}

}  // namespace

Result<ir::RandFieldDecl> UnpackRandFieldDecl(PackReaderCtx& ctx,
                                              const ir_pack::RandFieldDeclFb& fb) {
  ir::RandFieldDecl f;
  SVPP_ASSIGN_OR_RETURN(f.name, ctx.GetStr(fb.name_str()));
  f.field_index = fb.field_index();
  f.width = fb.width();
  const uint8_t fl = fb.flags();
  f.is_signed = (fl & (1u << 0u)) != 0u;
  f.is_array = (fl & (1u << 1u)) != 0u;
  f.is_dynamic_array = (fl & (1u << 2u)) != 0u;
  f.fixed_array_descending = (fl & (1u << 3u)) != 0u;
  f.elem_signed = (fl & (1u << 4u)) != 0u;
  SVPP_ASSIGN_OR_RETURN(
      f.qual, (CheckedEnum<ir::RandQualifier, ir::RandQualifier::kRandc>(fb.qual(), "bad qual")));
  f.fixed_array_size = fb.fixed_array_size();
  f.fixed_array_lo = fb.fixed_array_lo();
  f.elem_width = fb.elem_width();
  f.loc = UnpackLoc(fb.loc());
  return f;
}

Result<ir::ConstraintBlockIR> HydrateConstraintBlock(PackReaderCtx& ctx, uint32_t block_id) {
  const auto* sec = ctx.constraints;
  if (sec == nullptr || sec->blocks() == nullptr || block_id >= sec->blocks()->size()) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "ConstraintBlock ID out of bounds"));
  }
  const auto* fb = sec->blocks()->Get(block_id);
  SVPP_RETURN_IF_ERROR(ctx.ChargeBytes(sizeof(ir::ConstraintBlockIR)));
  ir::ConstraintBlockIR blk;
  SVPP_ASSIGN_OR_RETURN(blk.name, ctx.GetStr(fb->name_str()));
  blk.is_soft = (fb->flags() & 1u) != 0u;
  blk.enabled_by_default = (fb->flags() & 2u) != 0u;
  SVPP_ASSIGN_OR_RETURN(blk.items, HydrateConstraintItemVec(ctx, fb->item_ids()));
  blk.loc = UnpackLoc(fb->loc());
  return blk;
}

Status HydrateConstraintsSection(PackReaderCtx& ctx, SimDesign& d) {
  const auto* sec = ctx.constraints;
  if (sec == nullptr || sec->classes() == nullptr) {
    return OkStatus();
  }
  SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::ConstraintClassIR>(sec->classes()->size()));
  d.constraint_classes.reserve(sec->classes()->size());
  for (const auto* cfb : *sec->classes()) {
    ir::ConstraintClassIR cc;
    cc.class_id = ClassId(cfb->class_id());
    SVPP_ASSIGN_OR_RETURN(cc.name, ctx.GetStr(cfb->name_str()));
    if (cfb->fields() != nullptr) {
      SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::RandFieldDecl>(cfb->fields()->size()));
      cc.fields.reserve(cfb->fields()->size());
      for (const auto* fd : *cfb->fields()) {
        SVPP_ASSIGN_OR_RETURN(auto decl, UnpackRandFieldDecl(ctx, *fd));
        cc.fields.push_back(std::move(decl));
      }
    }
    if (cfb->block_ids() != nullptr) {
      SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::ConstraintBlockIR>(cfb->block_ids()->size()));
      cc.constraints.reserve(cfb->block_ids()->size());
      for (uint32_t bid : *cfb->block_ids()) {
        SVPP_ASSIGN_OR_RETURN(auto blk, HydrateConstraintBlock(ctx, bid));
        cc.constraints.push_back(std::move(blk));
      }
    }
    d.constraint_classes.push_back(std::move(cc));
  }
  return OkStatus();
}

}  // namespace svpp::ir::ir_cache_detail
