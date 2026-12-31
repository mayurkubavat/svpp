// =============================================================================
// svpp_sim/src/ir_cache_crv_codec.cpp — CRV Constraint IR Binary Codec
// =============================================================================

/// @file ir_cache_crv_codec.cpp
/// @brief Deterministic binary encoder/decoder for `RandFieldDecl`, `ConstraintExpr`,
///        `ConstraintItem`, `ConstraintBlockIR`, and `ConstraintClassIR`.

#include <memory>
#include <type_traits>
#include <utility>
#include <variant>

#include "ir_cache_internal.hpp"

namespace svpp::sim::ir_cache_detail {

namespace {

Status WriteConstraintExpr(BinWriter& w, const ir::ConstraintExpr* expr);
Result<ir::ConstraintExprPtr> ReadConstraintExpr(BinReader& r);

Status WriteIndexedPathHops(BinWriter& w, const std::vector<ir::CIndexedPathHop>& hops) {
  w.U32(static_cast<uint32_t>(hops.size()));
  for (const ir::CIndexedPathHop& hop : hops) {
    w.Str(hop.array_name);
    SVPP_RETURN_IF_ERROR(WriteConstraintExpr(w, hop.index.get()));
    w.Str(hop.member_suffix);
  }
  return OkStatus();
}

Result<std::vector<ir::CIndexedPathHop>> ReadIndexedPathHops(BinReader& r) {
  SVPP_ASSIGN_OR_RETURN(const uint32_t nh,
                        ReadCount(r, kMaxCacheElements, "invalid CIndexedPathHop count"));
  std::vector<ir::CIndexedPathHop> out;
  out.reserve(nh);
  for (uint32_t i = 0; i < nh && r.ok; ++i) {
    ir::CIndexedPathHop hop;
    hop.array_name = r.Str();
    SVPP_ASSIGN_OR_RETURN(hop.index, ReadConstraintExpr(r));
    hop.member_suffix = r.Str();
    out.push_back(std::move(hop));
  }
  return out;
}

Status WriteConstraintExpr(BinWriter& w, const ir::ConstraintExpr* expr) {
  static_assert(std::variant_size_v<ir::ConstraintExprVariant> == 13u,
                "Update IR cache CRV codec when ConstraintExprVariant changes");
  w.Bool(expr != nullptr);
  if (expr == nullptr) {
    return OkStatus();
  }
  WriteDepthGuard dg(w);
  if (!dg.entered) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "ConstraintExpr recursion limit exceeded in IR cache"));
  }
  w.Loc(expr->loc);
  return std::visit(
      [&](const auto& n) -> Status {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, ir::CConstExpr>) {
          w.U8(1u);
          w.Logic(n.value);
        } else if constexpr (std::is_same_v<T, ir::CVarRefExpr>) {
          w.U8(2u);
          w.Str(n.name);
          w.U32(n.width);
          w.Bool(n.is_signed);
        } else if constexpr (std::is_same_v<T, ir::CArrayIndexExpr>) {
          w.U8(3u);
          w.Str(n.array_name);
          SVPP_RETURN_IF_ERROR(WriteConstraintExpr(w, n.index.get()));
          w.U32(n.elem_width);
          w.Bool(n.elem_signed);
          w.Str(n.field_suffix);
          SVPP_RETURN_IF_ERROR(WriteIndexedPathHops(w, n.outer_hops));
        } else if constexpr (std::is_same_v<T, ir::CArraySizeExpr>) {
          w.U8(4u);
          w.Str(n.array_name);
          SVPP_RETURN_IF_ERROR(WriteIndexedPathHops(w, n.outer_hops));
        } else if constexpr (std::is_same_v<T, ir::CArrayReduceExpr>) {
          w.U8(5u);
          w.Str(n.array_name);
          w.U8(static_cast<uint8_t>(n.op));
          SVPP_RETURN_IF_ERROR(WriteConstraintExpr(w, n.with_expr.get()));
          w.Str(n.item_var);
          w.Str(n.index_var);
          w.U32(n.elem_width);
          w.Bool(n.elem_signed);
          w.Bool(n.is_obj_array);
        } else if constexpr (std::is_same_v<T, ir::CUnaryExpr>) {
          w.U8(6u);
          w.U8(static_cast<uint8_t>(n.op));
          SVPP_RETURN_IF_ERROR(WriteConstraintExpr(w, n.operand.get()));
        } else if constexpr (std::is_same_v<T, ir::CBinaryExpr>) {
          w.U8(7u);
          w.U8(static_cast<uint8_t>(n.op));
          SVPP_RETURN_IF_ERROR(WriteConstraintExpr(w, n.lhs.get()));
          SVPP_RETURN_IF_ERROR(WriteConstraintExpr(w, n.rhs.get()));
        } else if constexpr (std::is_same_v<T, ir::CTernaryExpr>) {
          w.U8(8u);
          SVPP_RETURN_IF_ERROR(WriteConstraintExpr(w, n.cond.get()));
          SVPP_RETURN_IF_ERROR(WriteConstraintExpr(w, n.then_expr.get()));
          SVPP_RETURN_IF_ERROR(WriteConstraintExpr(w, n.else_expr.get()));
        } else if constexpr (std::is_same_v<T, ir::CSliceExpr>) {
          w.U8(9u);
          SVPP_RETURN_IF_ERROR(WriteConstraintExpr(w, n.base.get()));
          w.U32(n.msb);
          w.U32(n.lsb);
        } else if constexpr (std::is_same_v<T, ir::CCastExpr>) {
          w.U8(10u);
          w.U32(n.target_width);
          WriteOptBool(w, n.target_signed);
          SVPP_RETURN_IF_ERROR(WriteConstraintExpr(w, n.operand.get()));
        } else if constexpr (std::is_same_v<T, ir::CSysFuncExpr>) {
          w.U8(11u);
          w.U8(static_cast<uint8_t>(n.kind));
          SVPP_RETURN_IF_ERROR(WriteConstraintExpr(w, n.arg.get()));
        } else if constexpr (std::is_same_v<T, ir::CInsideExpr>) {
          w.U8(12u);
          SVPP_RETURN_IF_ERROR(WriteConstraintExpr(w, n.value.get()));
          w.U32(static_cast<uint32_t>(n.ranges.size()));
          for (const auto& rg : n.ranges) {
            SVPP_RETURN_IF_ERROR(WriteConstraintExpr(w, rg.low.get()));
            SVPP_RETURN_IF_ERROR(WriteConstraintExpr(w, rg.high.get()));
            w.U8((rg.is_tol_plus_minus ? 1u : 0u) | (rg.is_tol_plus_pct ? 2u : 0u));
          }
        } else if constexpr (std::is_same_v<T, ir::CLoopFoldExpr>) {
          w.U8(13u);
          w.Str(n.iter_var);
          w.U32(n.iter_width);
          w.Bool(n.iter_signed);
          SVPP_RETURN_IF_ERROR(WriteConstraintExpr(w, n.init_expr.get()));
          SVPP_RETURN_IF_ERROR(WriteConstraintExpr(w, n.limit_expr.get()));
          w.U8(static_cast<uint8_t>(n.cond_op));
          w.Bool(n.cond_signed);
          w.U32(n.cmp_width);
          SVPP_RETURN_IF_ERROR(WriteConstraintExpr(w, n.step_expr.get()));
          w.Str(n.acc_var);
          w.U32(n.result_width);
          w.Bool(n.result_signed);
          w.Bool(n.reverse_fold);
          SVPP_RETURN_IF_ERROR(WriteConstraintExpr(w, n.init_acc.get()));
          SVPP_RETURN_IF_ERROR(WriteConstraintExpr(w, n.body_expr.get()));
          w.U32(n.max_iters);
        }
        return OkStatus();
      },
      expr->node);
}

Result<ir::ConstraintExprPtr> ReadConstraintExpr(BinReader& r) {
  if (!r.Bool()) {
    return ir::ConstraintExprPtr{};
  }
  ReadDepthGuard dg(r);
  if (!dg.entered) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "ConstraintExpr recursion limit exceeded in IR cache"));
  }
  auto e = std::make_shared<ir::ConstraintExpr>();
  e->loc = r.Loc();
  const uint8_t tag = r.U8();
  if (!r.ok) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated ConstraintExpr in IR cache"));
  }
  switch (tag) {
    case 1u:
      e->node = ir::CConstExpr{.value = r.Logic()};
      break;
    case 2u: {
      ir::CVarRefExpr v;
      v.name = r.Str();
      v.width = r.U32();
      v.is_signed = r.Bool();
      e->node = std::move(v);
      break;
    }
    case 3u: {
      ir::CArrayIndexExpr a;
      a.array_name = r.Str();
      SVPP_ASSIGN_OR_RETURN(a.index, ReadConstraintExpr(r));
      a.elem_width = r.U32();
      a.elem_signed = r.Bool();
      a.field_suffix = r.Str();
      SVPP_ASSIGN_OR_RETURN(a.outer_hops, ReadIndexedPathHops(r));
      e->node = std::move(a);
      break;
    }
    case 4u: {
      ir::CArraySizeExpr as;
      as.array_name = r.Str();
      SVPP_ASSIGN_OR_RETURN(as.outer_hops, ReadIndexedPathHops(r));
      e->node = std::move(as);
      break;
    }
    case 5u: {
      ir::CArrayReduceExpr ar;
      ar.array_name = r.Str();
      ar.op = ReadEnum<ir::CArrayReduceOp, ir::CArrayReduceOp::kXor>(r);
      SVPP_ASSIGN_OR_RETURN(ar.with_expr, ReadConstraintExpr(r));
      ar.item_var = r.Str();
      ar.index_var = r.Str();
      ar.elem_width = r.U32();
      ar.elem_signed = r.Bool();
      ar.is_obj_array = r.Bool();
      e->node = std::move(ar);
      break;
    }
    case 6u: {
      ir::CUnaryExpr u;
      u.op = ReadEnum<ir::CUnaryOp, ir::CUnaryOp::kRedXnor>(r);
      SVPP_ASSIGN_OR_RETURN(u.operand, ReadConstraintExpr(r));
      e->node = std::move(u);
      break;
    }
    case 7u: {
      ir::CBinaryExpr b;
      b.op = ReadEnum<ir::CBinaryOp, ir::CBinaryOp::kAShr>(r);
      SVPP_ASSIGN_OR_RETURN(b.lhs, ReadConstraintExpr(r));
      SVPP_ASSIGN_OR_RETURN(b.rhs, ReadConstraintExpr(r));
      e->node = std::move(b);
      break;
    }
    case 8u: {
      ir::CTernaryExpr t;
      SVPP_ASSIGN_OR_RETURN(t.cond, ReadConstraintExpr(r));
      SVPP_ASSIGN_OR_RETURN(t.then_expr, ReadConstraintExpr(r));
      SVPP_ASSIGN_OR_RETURN(t.else_expr, ReadConstraintExpr(r));
      e->node = std::move(t);
      break;
    }
    case 9u: {
      ir::CSliceExpr s;
      SVPP_ASSIGN_OR_RETURN(s.base, ReadConstraintExpr(r));
      s.msb = r.U32();
      s.lsb = r.U32();
      e->node = std::move(s);
      break;
    }
    case 10u: {
      ir::CCastExpr c;
      c.target_width = r.U32();
      c.target_signed = ReadOptBool(r);
      SVPP_ASSIGN_OR_RETURN(c.operand, ReadConstraintExpr(r));
      e->node = std::move(c);
      break;
    }
    case 11u: {
      ir::CSysFuncExpr sf;
      sf.kind = ReadEnum<ir::CSysFunc, ir::CSysFunc::kUnsigned>(r);
      SVPP_ASSIGN_OR_RETURN(sf.arg, ReadConstraintExpr(r));
      e->node = std::move(sf);
      break;
    }
    case 12u: {
      ir::CInsideExpr in;
      SVPP_ASSIGN_OR_RETURN(in.value, ReadConstraintExpr(r));
      SVPP_ASSIGN_OR_RETURN(const uint32_t nr,
                            ReadCount(r, kMaxCacheElements, "invalid CInsideExpr ranges"));
      in.ranges.reserve(nr);
      for (uint32_t i = 0; i < nr && r.ok; ++i) {
        ir::CInsideRange rg;
        SVPP_ASSIGN_OR_RETURN(rg.low, ReadConstraintExpr(r));
        SVPP_ASSIGN_OR_RETURN(rg.high, ReadConstraintExpr(r));
        const uint8_t flags = r.U8();
        rg.is_tol_plus_minus = (flags & 1u) != 0u;
        rg.is_tol_plus_pct = (flags & 2u) != 0u;
        in.ranges.push_back(std::move(rg));
      }
      e->node = std::move(in);
      break;
    }
    case 13u: {
      ir::CLoopFoldExpr lf;
      lf.iter_var = r.Str();
      lf.iter_width = r.U32();
      lf.iter_signed = r.Bool();
      SVPP_ASSIGN_OR_RETURN(lf.init_expr, ReadConstraintExpr(r));
      SVPP_ASSIGN_OR_RETURN(lf.limit_expr, ReadConstraintExpr(r));
      lf.cond_op = ReadEnum<ir::CBinaryOp, ir::CBinaryOp::kAShr>(r);
      lf.cond_signed = r.Bool();
      lf.cmp_width = r.U32();
      SVPP_ASSIGN_OR_RETURN(lf.step_expr, ReadConstraintExpr(r));
      lf.acc_var = r.Str();
      lf.result_width = r.U32();
      lf.result_signed = r.Bool();
      lf.reverse_fold = r.Bool();
      SVPP_ASSIGN_OR_RETURN(lf.init_acc, ReadConstraintExpr(r));
      SVPP_ASSIGN_OR_RETURN(lf.body_expr, ReadConstraintExpr(r));
      lf.max_iters = r.U32();
      e->node = std::move(lf);
      break;
    }
    default:
      return std::unexpected(Error::Make(ErrorCode::kIo, "unknown ConstraintExpr tag in IR cache"));
  }
  if (!r.ok) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated ConstraintExpr payload"));
  }
  return e;
}

Status WriteConstraintItem(BinWriter& w, const ir::ConstraintItem& item);
Result<ir::ConstraintItem> ReadConstraintItem(BinReader& r);

Status WriteConstraintItems(BinWriter& w, const std::vector<ir::ConstraintItem>& items) {
  w.U32(static_cast<uint32_t>(items.size()));
  for (const auto& it : items) {
    SVPP_RETURN_IF_ERROR(WriteConstraintItem(w, it));
  }
  return OkStatus();
}

Result<std::vector<ir::ConstraintItem>> ReadConstraintItems(BinReader& r) {
  SVPP_ASSIGN_OR_RETURN(const uint32_t n,
                        ReadCount(r, kMaxCacheElements, "invalid ConstraintItem count"));
  std::vector<ir::ConstraintItem> out;
  out.reserve(n);
  for (uint32_t i = 0; i < n && r.ok; ++i) {
    SVPP_ASSIGN_OR_RETURN(auto it, ReadConstraintItem(r));
    out.push_back(std::move(it));
  }
  return out;
}

Status WriteConstraintItem(BinWriter& w, const ir::ConstraintItem& item) {
  static_assert(std::variant_size_v<ir::ConstraintItemVariant> == 7u,
                "Update IR cache CRV codec when ConstraintItemVariant changes");
  WriteDepthGuard dg(w);
  if (!dg.entered) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "ConstraintItem recursion limit exceeded in IR cache"));
  }
  w.Loc(item.loc);
  return std::visit(
      [&](const auto& n) -> Status {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, ir::ConstraintExprItem>) {
          w.U8(1u);
          SVPP_RETURN_IF_ERROR(WriteConstraintExpr(w, n.expr.get()));
          w.Bool(n.is_soft);
          w.Bool(n.is_disable_soft);
        } else if constexpr (std::is_same_v<T, ir::DistConstraintItem>) {
          w.U8(2u);
          SVPP_RETURN_IF_ERROR(WriteConstraintExpr(w, n.target.get()));
          w.U32(static_cast<uint32_t>(n.items.size()));
          for (const auto& di : n.items) {
            SVPP_RETURN_IF_ERROR(WriteConstraintExpr(w, di.low.get()));
            SVPP_RETURN_IF_ERROR(WriteConstraintExpr(w, di.high.get()));
            SVPP_RETURN_IF_ERROR(WriteConstraintExpr(w, di.weight.get()));
            w.U8(static_cast<uint8_t>(di.kind));
          }
          w.Bool(n.is_soft);
        } else if constexpr (std::is_same_v<T, ir::SolveOrderItem>) {
          w.U8(3u);
          w.U32(static_cast<uint32_t>(n.before.size()));
          for (const auto& s : n.before) {
            w.Str(s);
          }
          w.U32(static_cast<uint32_t>(n.after.size()));
          for (const auto& s : n.after) {
            w.Str(s);
          }
          w.U32(static_cast<uint32_t>(n.before_exprs.size()));
          for (const auto& e : n.before_exprs) {
            SVPP_RETURN_IF_ERROR(WriteConstraintExpr(w, e.get()));
          }
          w.U32(static_cast<uint32_t>(n.after_exprs.size()));
          for (const auto& e : n.after_exprs) {
            SVPP_RETURN_IF_ERROR(WriteConstraintExpr(w, e.get()));
          }
        } else if constexpr (std::is_same_v<T, ir::ImplicationConstraintItem>) {
          w.U8(4u);
          SVPP_RETURN_IF_ERROR(WriteConstraintExpr(w, n.cond.get()));
          SVPP_RETURN_IF_ERROR(WriteConstraintItems(w, n.body));
        } else if constexpr (std::is_same_v<T, ir::IfElseConstraintItem>) {
          w.U8(5u);
          SVPP_RETURN_IF_ERROR(WriteConstraintExpr(w, n.cond.get()));
          SVPP_RETURN_IF_ERROR(WriteConstraintItems(w, n.then_body));
          SVPP_RETURN_IF_ERROR(WriteConstraintItems(w, n.else_body));
        } else if constexpr (std::is_same_v<T, ir::UniqueConstraintItem>) {
          w.U8(6u);
          w.U32(static_cast<uint32_t>(n.targets.size()));
          for (const auto& t : n.targets) {
            SVPP_RETURN_IF_ERROR(WriteConstraintExpr(w, t.get()));
          }
        } else if constexpr (std::is_same_v<T, ir::ForeachConstraintItem>) {
          w.U8(7u);
          w.Str(n.array_name);
          w.Str(n.iter_var);
          SVPP_RETURN_IF_ERROR(WriteIndexedPathHops(w, n.outer_hops));
          SVPP_RETURN_IF_ERROR(WriteConstraintItems(w, n.body));
        }
        return OkStatus();
      },
      item.node);
}

Result<ir::ConstraintItem> ReadConstraintItem(BinReader& r) {
  ReadDepthGuard dg(r);
  if (!dg.entered) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "ConstraintItem recursion limit exceeded in IR cache"));
  }
  ir::ConstraintItem item;
  item.loc = r.Loc();
  const uint8_t tag = r.U8();
  if (!r.ok) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated ConstraintItem in IR cache"));
  }
  switch (tag) {
    case 1u: {
      ir::ConstraintExprItem ci;
      SVPP_ASSIGN_OR_RETURN(ci.expr, ReadConstraintExpr(r));
      ci.is_soft = r.Bool();
      ci.is_disable_soft = r.Bool();
      item.node = std::move(ci);
      break;
    }
    case 2u: {
      ir::DistConstraintItem dc;
      SVPP_ASSIGN_OR_RETURN(dc.target, ReadConstraintExpr(r));
      SVPP_ASSIGN_OR_RETURN(const uint32_t nd,
                            ReadCount(r, kMaxCacheElements, "invalid DistConstraintItem count"));
      dc.items.reserve(nd);
      for (uint32_t i = 0; i < nd && r.ok; ++i) {
        ir::DistItemIR di;
        SVPP_ASSIGN_OR_RETURN(di.low, ReadConstraintExpr(r));
        SVPP_ASSIGN_OR_RETURN(di.high, ReadConstraintExpr(r));
        SVPP_ASSIGN_OR_RETURN(di.weight, ReadConstraintExpr(r));
        di.kind = ReadEnum<ir::DistWeightKind, ir::DistWeightKind::kPerRange>(r);
        dc.items.push_back(std::move(di));
      }
      dc.is_soft = r.Bool();
      item.node = std::move(dc);
      break;
    }
    case 3u: {
      ir::SolveOrderItem so;
      SVPP_ASSIGN_OR_RETURN(const uint32_t nb,
                            ReadCount(r, kMaxCacheElements, "invalid SolveOrder before count"));
      so.before.reserve(nb);
      for (uint32_t i = 0; i < nb && r.ok; ++i) {
        so.before.push_back(r.Str());
      }
      SVPP_ASSIGN_OR_RETURN(const uint32_t na,
                            ReadCount(r, kMaxCacheElements, "invalid SolveOrder after count"));
      so.after.reserve(na);
      for (uint32_t i = 0; i < na && r.ok; ++i) {
        so.after.push_back(r.Str());
      }
      SVPP_ASSIGN_OR_RETURN(const uint32_t nbe,
                            ReadCount(r, kMaxCacheElements, "invalid SolveOrder before_exprs"));
      so.before_exprs.reserve(nbe);
      for (uint32_t i = 0; i < nbe && r.ok; ++i) {
        SVPP_ASSIGN_OR_RETURN(auto e, ReadConstraintExpr(r));
        so.before_exprs.push_back(std::move(e));
      }
      SVPP_ASSIGN_OR_RETURN(const uint32_t nae,
                            ReadCount(r, kMaxCacheElements, "invalid SolveOrder after_exprs"));
      so.after_exprs.reserve(nae);
      for (uint32_t i = 0; i < nae && r.ok; ++i) {
        SVPP_ASSIGN_OR_RETURN(auto e, ReadConstraintExpr(r));
        so.after_exprs.push_back(std::move(e));
      }
      item.node = std::move(so);
      break;
    }
    case 4u: {
      ir::ImplicationConstraintItem imp;
      SVPP_ASSIGN_OR_RETURN(imp.cond, ReadConstraintExpr(r));
      SVPP_ASSIGN_OR_RETURN(imp.body, ReadConstraintItems(r));
      item.node = std::move(imp);
      break;
    }
    case 5u: {
      ir::IfElseConstraintItem ie;
      SVPP_ASSIGN_OR_RETURN(ie.cond, ReadConstraintExpr(r));
      SVPP_ASSIGN_OR_RETURN(ie.then_body, ReadConstraintItems(r));
      SVPP_ASSIGN_OR_RETURN(ie.else_body, ReadConstraintItems(r));
      item.node = std::move(ie);
      break;
    }
    case 6u: {
      ir::UniqueConstraintItem uq;
      SVPP_ASSIGN_OR_RETURN(const uint32_t nt,
                            ReadCount(r, kMaxCacheElements, "invalid UniqueConstraint targets"));
      uq.targets.reserve(nt);
      for (uint32_t i = 0; i < nt && r.ok; ++i) {
        SVPP_ASSIGN_OR_RETURN(auto t, ReadConstraintExpr(r));
        uq.targets.push_back(std::move(t));
      }
      item.node = std::move(uq);
      break;
    }
    case 7u: {
      ir::ForeachConstraintItem fe;
      fe.array_name = r.Str();
      fe.iter_var = r.Str();
      SVPP_ASSIGN_OR_RETURN(fe.outer_hops, ReadIndexedPathHops(r));
      SVPP_ASSIGN_OR_RETURN(fe.body, ReadConstraintItems(r));
      item.node = std::move(fe);
      break;
    }
    default:
      return std::unexpected(Error::Make(ErrorCode::kIo, "unknown ConstraintItem tag in IR cache"));
  }
  if (!r.ok) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated ConstraintItem payload"));
  }
  return item;
}

}  // namespace

void WriteRandFieldDecl(BinWriter& w, const ir::RandFieldDecl& f) {
  w.Str(f.name);
  w.U32(f.field_index);
  w.U32(f.width);
  w.Bool(f.is_signed);
  w.U8(static_cast<uint8_t>(f.qual));
  w.Bool(f.is_array);
  w.Bool(f.is_dynamic_array);
  w.U32(f.fixed_array_size);
  w.I64(f.fixed_array_lo);
  w.Bool(f.fixed_array_descending);
  w.U32(f.elem_width);
  w.Bool(f.elem_signed);
  w.Loc(f.loc);
}

ir::RandFieldDecl ReadRandFieldDecl(BinReader& r) {
  ir::RandFieldDecl f;
  f.name = r.Str();
  f.field_index = r.U32();
  f.width = r.U32();
  f.is_signed = r.Bool();
  f.qual = ReadEnum<ir::RandQualifier, ir::RandQualifier::kRandc>(r);
  f.is_array = r.Bool();
  f.is_dynamic_array = r.Bool();
  f.fixed_array_size = r.U32();
  f.fixed_array_lo = r.I64();
  f.fixed_array_descending = r.Bool();
  f.elem_width = r.U32();
  f.elem_signed = r.Bool();
  f.loc = r.Loc();
  return f;
}

Status WriteConstraintBlock(BinWriter& w, const ir::ConstraintBlockIR& blk) {
  w.Str(blk.name);
  w.Bool(blk.is_soft);
  w.Bool(blk.enabled_by_default);
  SVPP_RETURN_IF_ERROR(WriteConstraintItems(w, blk.items));
  w.Loc(blk.loc);
  return OkStatus();
}

Result<ir::ConstraintBlockIR> ReadConstraintBlock(BinReader& r) {
  ir::ConstraintBlockIR blk;
  blk.name = r.Str();
  blk.is_soft = r.Bool();
  blk.enabled_by_default = r.Bool();
  SVPP_ASSIGN_OR_RETURN(blk.items, ReadConstraintItems(r));
  blk.loc = r.Loc();
  if (!r.ok) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated ConstraintBlockIR in IR cache"));
  }
  return blk;
}

Status WriteConstraintClass(BinWriter& w, const ir::ConstraintClassIR& cc) {
  w.U32(cc.class_id.raw);
  w.Str(cc.name);
  w.U32(static_cast<uint32_t>(cc.fields.size()));
  for (const auto& f : cc.fields) {
    WriteRandFieldDecl(w, f);
  }
  w.U32(static_cast<uint32_t>(cc.constraints.size()));
  for (const auto& blk : cc.constraints) {
    SVPP_RETURN_IF_ERROR(WriteConstraintBlock(w, blk));
  }
  return OkStatus();
}

Result<ir::ConstraintClassIR> ReadConstraintClass(BinReader& r) {
  ir::ConstraintClassIR cc;
  cc.class_id = ClassId(r.U32());
  cc.name = r.Str();
  SVPP_ASSIGN_OR_RETURN(const uint32_t nf,
                        ReadCount(r, kMaxCacheElements, "invalid ConstraintClass fields count"));
  cc.fields.reserve(nf);
  for (uint32_t i = 0; i < nf && r.ok; ++i) {
    cc.fields.push_back(ReadRandFieldDecl(r));
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t nc,
                        ReadCount(r, kMaxCacheElements, "invalid ConstraintClass blocks count"));
  cc.constraints.reserve(nc);
  for (uint32_t i = 0; i < nc && r.ok; ++i) {
    SVPP_ASSIGN_OR_RETURN(auto blk, ReadConstraintBlock(r));
    cc.constraints.push_back(std::move(blk));
  }
  if (!r.ok) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated ConstraintClassIR in IR cache"));
  }
  return cc;
}

}  // namespace svpp::sim::ir_cache_detail
