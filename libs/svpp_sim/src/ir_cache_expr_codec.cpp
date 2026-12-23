// =============================================================================
// svpp_sim/src/ir_cache_expr_codec.cpp — IrExpr & IrLvalue Binary Codec
// =============================================================================

/// @file ir_cache_expr_codec.cpp
/// @brief Deterministic binary encoder/decoder for `IrExpr` and `IrLvalue` nodes in the SimDesign
/// cache.

#include <memory>
#include <type_traits>
#include <utility>
#include <variant>

#include "ir_cache_internal.hpp"

namespace svpp::sim::ir_cache_detail {

namespace {

constexpr uint32_t kMaxSliceParentDepth = 64u;

Status WriteSliceStage(BinWriter& w, const ir::BitSliceTarget& sl, uint32_t depth) {
  if (depth > kMaxSliceParentDepth) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "BitSliceTarget parent chain exceeds max depth"));
  }
  w.Bool(sl.parent != nullptr);
  if (sl.parent != nullptr) {
    SVPP_RETURN_IF_ERROR(WriteSliceStage(w, *sl.parent, depth + 1u));
  }
  w.U32(sl.lsb);
  w.U32(sl.width);
  SVPP_RETURN_IF_ERROR(WriteExpr(w, sl.lsb_expr.get()));
  return OkStatus();
}

Result<ir::BitSliceTarget> ReadSliceStage(BinReader& r, uint32_t depth) {
  if (depth > kMaxSliceParentDepth) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "BitSliceTarget parent chain exceeds max depth"));
  }
  ir::BitSliceTarget sl;
  if (r.Bool()) {
    SVPP_ASSIGN_OR_RETURN(auto parent, ReadSliceStage(r, depth + 1u));
    sl.parent = std::make_unique<ir::BitSliceTarget>(std::move(parent));
  }
  sl.lsb = r.U32();
  sl.width = r.U32();
  SVPP_ASSIGN_OR_RETURN(sl.lsb_expr, ReadExpr(r));
  if (!r.ok) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated BitSliceTarget in IR cache"));
  }
  return sl;
}

}  // namespace

Status WriteSliceTarget(BinWriter& w, const std::optional<ir::BitSliceTarget>& sl) {
  w.Bool(sl.has_value());
  if (!sl.has_value()) {
    return OkStatus();
  }
  return WriteSliceStage(w, *sl, 0u);
}

Result<std::optional<ir::BitSliceTarget>> ReadSliceTarget(BinReader& r) {
  if (!r.Bool()) {
    return std::optional<ir::BitSliceTarget>{};
  }
  SVPP_ASSIGN_OR_RETURN(auto sl, ReadSliceStage(r, 0u));
  return std::optional<ir::BitSliceTarget>(std::move(sl));
}

Status WriteLvalue(BinWriter& w, const ir::IrLvalue& lv) {
  w.U32(lv.width);
  w.Bool(lv.is_signed);
  w.Bool(lv.four_state);
  w.Bool(lv.is_real);
  w.U8(static_cast<uint8_t>(lv.hvl_kind));
  return std::visit(
      [&](const auto& t) -> Status {
        using T = std::decay_t<decltype(t)>;
        if constexpr (std::is_same_v<T, ir::SignalLval>) {
          w.U8(0u);
          w.U32(t.signal.raw);
          return WriteSliceTarget(w, t.slice);
        } else if constexpr (std::is_same_v<T, ir::ArrayLval>) {
          w.U8(1u);
          w.U32(t.array.raw);
          w.U32(static_cast<uint32_t>(t.indices.size()));
          for (const auto& idx : t.indices) {
            SVPP_RETURN_IF_ERROR(WriteExpr(w, idx.get()));
          }
          return WriteSliceTarget(w, t.slice);
        } else if constexpr (std::is_same_v<T, ir::LocalLval>) {
          w.U8(2u);
          w.U32(t.slot);
          w.U32(t.width);
          w.Bool(t.is_signed);
          w.Bool(t.four_state);
          return WriteSliceTarget(w, t.slice);
        } else if constexpr (std::is_same_v<T, ir::ConcatLval>) {
          w.U8(3u);
          w.U32(static_cast<uint32_t>(t.parts.size()));
          for (const auto& p : t.parts) {
            SVPP_RETURN_IF_ERROR(WriteLvalue(w, p));
          }
          return OkStatus();
        } else if constexpr (std::is_same_v<T, ir::ArrayRefLval>) {
          w.U8(4u);
          w.U32(t.array.raw);
          return OkStatus();
        } else {
          return std::unexpected(Error::Make(ErrorCode::kUnsupportedConstruct,
                                             "unsupported IrLvalue kind in IR cache"));
        }
      },
      lv.target);
}

Result<ir::IrLvalue> ReadLvalue(BinReader& r) {
  ir::IrLvalue lv;
  lv.width = r.U32();
  lv.is_signed = r.Bool();
  lv.four_state = r.Bool();
  lv.is_real = r.Bool();
  lv.hvl_kind = static_cast<ir::HvlKind>(r.U8());
  const uint8_t tag = r.U8();
  if (!r.ok) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated IrLvalue in IR cache"));
  }
  switch (tag) {
    case 0u: {
      ir::SignalLval sl;
      sl.signal = SignalId(r.U32());
      SVPP_ASSIGN_OR_RETURN(sl.slice, ReadSliceTarget(r));
      lv.target = std::move(sl);
      return lv;
    }
    case 1u: {
      ir::ArrayLval al;
      al.array = ArrayId(r.U32());
      const uint32_t n = r.U32();
      if (n > 64u) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "invalid ArrayLval index count"));
      }
      al.indices.reserve(n);
      for (uint32_t i = 0; i < n; ++i) {
        SVPP_ASSIGN_OR_RETURN(auto ix, ReadExpr(r));
        al.indices.push_back(std::move(ix));
      }
      SVPP_ASSIGN_OR_RETURN(al.slice, ReadSliceTarget(r));
      lv.target = std::move(al);
      return lv;
    }
    case 2u: {
      ir::LocalLval ll;
      ll.slot = r.U32();
      ll.width = r.U32();
      ll.is_signed = r.Bool();
      ll.four_state = r.Bool();
      SVPP_ASSIGN_OR_RETURN(ll.slice, ReadSliceTarget(r));
      lv.target = std::move(ll);
      return lv;
    }
    case 3u: {
      ir::ConcatLval cl;
      const uint32_t n = r.U32();
      if (n > kMaxCacheElements) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "invalid ConcatLval part count"));
      }
      cl.parts.reserve(n);
      for (uint32_t i = 0; i < n; ++i) {
        SVPP_ASSIGN_OR_RETURN(auto p, ReadLvalue(r));
        cl.parts.push_back(std::move(p));
      }
      lv.target = std::move(cl);
      return lv;
    }
    case 4u: {
      ir::ArrayRefLval ar;
      ar.array = ArrayId(r.U32());
      lv.target = ar;
      return lv;
    }
    default:
      return std::unexpected(Error::Make(ErrorCode::kIo, "unknown IrLvalue tag in IR cache"));
  }
}

Status WriteExpr(BinWriter& w, const ir::IrExpr* expr) {
  w.Bool(expr != nullptr);
  if (expr == nullptr) {
    return OkStatus();
  }
  w.Loc(expr->loc);
  w.U32(expr->cached_width);
  w.Bool(expr->cached_signed);
  return std::visit(
      [&](const auto& n) -> Status {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, ir::ConstExpr>) {
          w.U8(1u);
          w.Logic(n.value);
          w.Bool(n.is_unsized_fill);
          w.U8(static_cast<uint8_t>(n.fill_bit));
          w.Bool(n.is_real);
        } else if constexpr (std::is_same_v<T, ir::StringConstExpr>) {
          w.U8(2u);
          w.Str(n.value);
        } else if constexpr (std::is_same_v<T, ir::SignalReadExpr>) {
          w.U8(3u);
          w.U32(n.signal.raw);
        } else if constexpr (std::is_same_v<T, ir::ArrayReadExpr>) {
          w.U8(4u);
          w.U32(n.array.raw);
          w.U32(static_cast<uint32_t>(n.indices.size()));
          for (const auto& ix : n.indices) {
            SVPP_RETURN_IF_ERROR(WriteExpr(w, ix.get()));
          }
        } else if constexpr (std::is_same_v<T, ir::LocalReadExpr>) {
          w.U8(5u);
          w.U32(n.slot);
          w.U32(n.width);
          w.Bool(n.is_signed);
          w.Bool(n.four_state);
        } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
          w.U8(6u);
          w.U8(static_cast<uint8_t>(n.op));
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.operand.get()));
          w.Bool(n.incdec_lval != nullptr);
          if (n.incdec_lval != nullptr) {
            SVPP_RETURN_IF_ERROR(WriteLvalue(w, *n.incdec_lval));
          }
        } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
          w.U8(7u);
          w.U8(static_cast<uint8_t>(n.op));
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.lhs.get()));
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.rhs.get()));
        } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
          w.U8(8u);
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.cond.get()));
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.then_expr.get()));
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.else_expr.get()));
        } else if constexpr (std::is_same_v<T, ir::ConcatIrExpr>) {
          w.U8(9u);
          w.U32(static_cast<uint32_t>(n.parts.size()));
          for (const auto& p : n.parts) {
            SVPP_RETURN_IF_ERROR(WriteExpr(w, p.get()));
          }
        } else if constexpr (std::is_same_v<T, ir::ReplicateIrExpr>) {
          w.U8(10u);
          w.U32(n.count);
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.dyn_count.get()));
          w.U32(static_cast<uint32_t>(n.parts.size()));
          for (const auto& p : n.parts) {
            SVPP_RETURN_IF_ERROR(WriteExpr(w, p.get()));
          }
        } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
          w.U8(11u);
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.base.get()));
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.lsb_expr.get()));
          w.U32(n.width);
          w.Bool(n.result_signed);
          w.I32(n.base_lsb);
          w.Bool(n.base_descending);
          w.Bool(n.raw_zero_based);
          w.Bool(n.is_real);
          w.Bool(n.is_string);
          w.I32(n.index_offset);
        } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
          w.U8(12u);
          w.U32(n.target_width);
          w.Bool(n.target_signed.has_value());
          w.Bool(n.target_signed.value_or(false));
          w.Bool(n.to_real);
          w.Bool(n.to_string);
          w.Bool(n.to_string_id);
          w.Bool(n.from_real_to_int);
          w.Bool(n.to_two_state);
          w.Bool(n.self_determined_operand);
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.operand.get()));
        } else if constexpr (std::is_same_v<T, ir::SysFuncIrExpr>) {
          w.U8(13u);
          w.U8(static_cast<uint8_t>(n.kind));
          w.U32(static_cast<uint32_t>(n.args.size()));
          for (const auto& a : n.args) {
            SVPP_RETURN_IF_ERROR(WriteExpr(w, a.get()));
          }
          w.U32(static_cast<uint32_t>(n.arg_lvals.size()));
          for (const auto& alv : n.arg_lvals) {
            w.Bool(alv.has_value());
            if (alv.has_value()) {
              SVPP_RETURN_IF_ERROR(WriteLvalue(w, *alv));
            }
          }
          w.U32(n.array_target.raw);
          w.U32(n.clock_sig.raw);
          w.U8(static_cast<uint8_t>(n.clock_edge));
        } else if constexpr (std::is_same_v<T, ir::FuncCallIrExpr>) {
          w.U8(14u);
          w.U32(n.subprogram_id);
          w.Bool(n.preserve_this);
          w.U32(static_cast<uint32_t>(n.args.size()));
          for (const auto& a : n.args) {
            SVPP_RETURN_IF_ERROR(WriteExpr(w, a.get()));
          }
          w.U32(static_cast<uint32_t>(n.arg_lvals.size()));
          for (const auto& alv : n.arg_lvals) {
            w.Bool(alv.has_value());
            if (alv.has_value()) {
              SVPP_RETURN_IF_ERROR(WriteLvalue(w, *alv));
            }
          }
        } else if constexpr (std::is_same_v<T, ir::InsideIrExpr>) {
          w.U8(15u);
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.value.get()));
          w.U32(static_cast<uint32_t>(n.ranges.size()));
          for (const auto& rg : n.ranges) {
            SVPP_RETURN_IF_ERROR(WriteExpr(w, rg.low.get()));
            SVPP_RETURN_IF_ERROR(WriteExpr(w, rg.high.get()));
            const uint8_t flags = (rg.is_tol_plus_minus ? 1u : 0u) | (rg.is_tol_plus_pct ? 2u : 0u);
            w.U8(flags);
          }
        } else if constexpr (std::is_same_v<T, ir::AssignmentIrExpr>) {
          w.U8(16u);
          SVPP_RETURN_IF_ERROR(WriteLvalue(w, *n.lhs));
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.rhs.get()));
        } else {
          return std::unexpected(
              Error::Make(ErrorCode::kUnsupportedConstruct, "unsupported IrExpr kind in IR cache"));
        }
        return OkStatus();
      },
      expr->node);
}

Result<ir::IrExprPtr> ReadExpr(BinReader& r) {
  if (!r.Bool()) {
    return ir::IrExprPtr{};
  }
  auto e = std::make_unique<ir::IrExpr>();
  e->loc = r.Loc();
  e->cached_width = r.U32();
  e->cached_signed = r.Bool();
  const uint8_t tag = r.U8();
  if (!r.ok) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated IrExpr in IR cache"));
  }
  switch (tag) {
    case 1u: {
      ir::ConstExpr c;
      c.value = r.Logic();
      c.is_unsized_fill = r.Bool();
      c.fill_bit = static_cast<Bit4>(r.U8());
      c.is_real = r.Bool();
      e->node = std::move(c);
      break;
    }
    case 2u:
      e->node = ir::StringConstExpr{.value = r.Str()};
      break;
    case 3u:
      e->node = ir::SignalReadExpr{.signal = SignalId(r.U32())};
      break;
    case 4u: {
      ir::ArrayReadExpr a;
      a.array = ArrayId(r.U32());
      const uint32_t n = r.U32();
      if (n > 64u) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "invalid ArrayReadExpr dim count"));
      }
      for (uint32_t i = 0; i < n; ++i) {
        SVPP_ASSIGN_OR_RETURN(auto ix, ReadExpr(r));
        a.indices.push_back(std::move(ix));
      }
      e->node = std::move(a);
      break;
    }
    case 5u: {
      ir::LocalReadExpr lr;
      lr.slot = r.U32();
      lr.width = r.U32();
      lr.is_signed = r.Bool();
      lr.four_state = r.Bool();
      e->node = lr;
      break;
    }
    case 6u: {
      ir::UnaryIrExpr u;
      u.op = static_cast<ir::IrUnaryOp>(r.U8());
      SVPP_ASSIGN_OR_RETURN(u.operand, ReadExpr(r));
      if (r.Bool()) {
        SVPP_ASSIGN_OR_RETURN(auto lv, ReadLvalue(r));
        u.incdec_lval = std::make_unique<ir::IrLvalue>(std::move(lv));
      }
      e->node = std::move(u);
      break;
    }
    case 7u: {
      ir::BinaryIrExpr b;
      b.op = static_cast<ir::IrBinaryOp>(r.U8());
      SVPP_ASSIGN_OR_RETURN(b.lhs, ReadExpr(r));
      SVPP_ASSIGN_OR_RETURN(b.rhs, ReadExpr(r));
      e->node = std::move(b);
      break;
    }
    case 8u: {
      ir::TernaryIrExpr t;
      SVPP_ASSIGN_OR_RETURN(t.cond, ReadExpr(r));
      SVPP_ASSIGN_OR_RETURN(t.then_expr, ReadExpr(r));
      SVPP_ASSIGN_OR_RETURN(t.else_expr, ReadExpr(r));
      e->node = std::move(t);
      break;
    }
    case 9u: {
      ir::ConcatIrExpr c;
      const uint32_t n = r.U32();
      if (n > kMaxCacheElements) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "invalid ConcatIrExpr count"));
      }
      for (uint32_t i = 0; i < n; ++i) {
        SVPP_ASSIGN_OR_RETURN(auto p, ReadExpr(r));
        c.parts.push_back(std::move(p));
      }
      e->node = std::move(c);
      break;
    }
    case 10u: {
      ir::ReplicateIrExpr rep;
      rep.count = r.U32();
      SVPP_ASSIGN_OR_RETURN(rep.dyn_count, ReadExpr(r));
      const uint32_t n = r.U32();
      if (n > kMaxCacheElements) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "invalid ReplicateIrExpr count"));
      }
      for (uint32_t i = 0; i < n; ++i) {
        SVPP_ASSIGN_OR_RETURN(auto p, ReadExpr(r));
        rep.parts.push_back(std::move(p));
      }
      e->node = std::move(rep);
      break;
    }
    case 11u: {
      ir::SliceIrExpr s;
      SVPP_ASSIGN_OR_RETURN(s.base, ReadExpr(r));
      SVPP_ASSIGN_OR_RETURN(s.lsb_expr, ReadExpr(r));
      s.width = r.U32();
      s.result_signed = r.Bool();
      s.base_lsb = r.I32();
      s.base_descending = r.Bool();
      s.raw_zero_based = r.Bool();
      s.is_real = r.Bool();
      s.is_string = r.Bool();
      s.index_offset = r.I32();
      e->node = std::move(s);
      break;
    }
    case 12u: {
      ir::CastIrExpr c;
      c.target_width = r.U32();
      const bool has_sg = r.Bool();
      const bool sg = r.Bool();
      if (has_sg) {
        c.target_signed = sg;
      }
      c.to_real = r.Bool();
      c.to_string = r.Bool();
      c.to_string_id = r.Bool();
      c.from_real_to_int = r.Bool();
      c.to_two_state = r.Bool();
      c.self_determined_operand = r.Bool();
      SVPP_ASSIGN_OR_RETURN(c.operand, ReadExpr(r));
      e->node = std::move(c);
      break;
    }
    case 13u: {
      ir::SysFuncIrExpr sf;
      sf.kind = static_cast<ir::SysFuncKind>(r.U8());
      const uint32_t n = r.U32();
      if (n > 256u) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "invalid SysFuncIrExpr arg count"));
      }
      for (uint32_t i = 0; i < n; ++i) {
        SVPP_ASSIGN_OR_RETURN(auto a, ReadExpr(r));
        sf.args.push_back(std::move(a));
      }
      const uint32_t nl = r.U32();
      if (nl > 256u) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "invalid SysFuncIrExpr arg_lvals count"));
      }
      for (uint32_t i = 0; i < nl; ++i) {
        if (r.Bool()) {
          SVPP_ASSIGN_OR_RETURN(auto lv, ReadLvalue(r));
          sf.arg_lvals.emplace_back(std::move(lv));
        } else {
          sf.arg_lvals.emplace_back(std::nullopt);
        }
      }
      sf.array_target = ArrayId(r.U32());
      sf.clock_sig = SignalId(r.U32());
      sf.clock_edge = static_cast<ir::IrEdge>(r.U8());
      e->node = std::move(sf);
      break;
    }
    case 14u: {
      ir::FuncCallIrExpr fc;
      fc.subprogram_id = r.U32();
      fc.preserve_this = r.Bool();
      const uint32_t na = r.U32();
      if (na > 256u) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "invalid FuncCallIrExpr arg count"));
      }
      for (uint32_t i = 0; i < na; ++i) {
        SVPP_ASSIGN_OR_RETURN(auto a, ReadExpr(r));
        fc.args.push_back(std::move(a));
      }
      const uint32_t nl = r.U32();
      if (nl > 256u) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "invalid FuncCallIrExpr lval count"));
      }
      fc.arg_lvals.resize(nl);
      for (uint32_t i = 0; i < nl; ++i) {
        if (r.Bool()) {
          SVPP_ASSIGN_OR_RETURN(fc.arg_lvals[i], ReadLvalue(r));
        }
      }
      e->node = std::move(fc);
      break;
    }
    case 15u: {
      ir::InsideIrExpr in;
      SVPP_ASSIGN_OR_RETURN(in.value, ReadExpr(r));
      const uint32_t nr = r.U32();
      if (nr > kMaxCacheElements) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "invalid InsideIrExpr range count"));
      }
      for (uint32_t i = 0; i < nr; ++i) {
        SVPP_ASSIGN_OR_RETURN(auto lo, ReadExpr(r));
        SVPP_ASSIGN_OR_RETURN(auto hi, ReadExpr(r));
        const uint8_t flags = r.U8();
        in.ranges.push_back(ir::InsideIrRange{
            .low = std::move(lo),
            .high = std::move(hi),
            .is_tol_plus_minus = (flags & 1u) != 0u,
            .is_tol_plus_pct = (flags & 2u) != 0u,
        });
      }
      e->node = std::move(in);
      break;
    }
    case 16u: {
      ir::AssignmentIrExpr ae;
      SVPP_ASSIGN_OR_RETURN(auto lv, ReadLvalue(r));
      ae.lhs = std::make_unique<ir::IrLvalue>(std::move(lv));
      SVPP_ASSIGN_OR_RETURN(ae.rhs, ReadExpr(r));
      e->node = std::move(ae);
      break;
    }
    default:
      return std::unexpected(Error::Make(ErrorCode::kIo, "unknown IrExpr tag in IR cache"));
  }
  return e;
}

}  // namespace svpp::sim::ir_cache_detail
