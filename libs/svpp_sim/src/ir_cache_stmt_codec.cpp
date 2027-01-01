// =============================================================================
// svpp_sim/src/ir_cache_stmt_codec.cpp — IrStmt, Sensitivity & Gate Binary Codec
// =============================================================================

/// @file ir_cache_stmt_codec.cpp
/// @brief Deterministic binary encoder/decoder for core `IrStmt` (tags 1..21),
///        `Sensitivity`, and `GateEvalSpec` in the SimDesign cache.

#include <memory>
#include <type_traits>
#include <utility>
#include <variant>

#include "ir_cache_internal.hpp"

namespace svpp::sim::ir_cache_detail {

Status WriteSensitivity(BinWriter& w, const ir::Sensitivity& s) {
  w.U32(s.signal.raw);
  w.U8(static_cast<uint8_t>(s.edge));
  WriteOptionalU32(w, s.clocking_block_id);
  return WriteExpr(w, s.iff_expr.get());
}

Result<ir::Sensitivity> ReadSensitivity(BinReader& r) {
  ir::Sensitivity s;
  s.signal = SignalId(r.U32());
  s.edge = ReadEnum<ir::IrEdge, ir::IrEdge::kEdge>(r);
  s.clocking_block_id = ReadOptionalU32(r);
  SVPP_ASSIGN_OR_RETURN(auto iff, ReadExpr(r));
  if (iff != nullptr) {
    s.iff_expr = std::shared_ptr<ir::IrExpr>(std::move(iff));
  }
  if (!r.ok) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated Sensitivity in IR cache"));
  }
  return s;
}

Status WriteStmt(BinWriter& w, const ir::IrStmt* stmt) {
  static_assert(std::variant_size_v<ir::IrStmtVariant> == 41u,
                "Update IR cache stmt codec when IrStmtVariant changes");
  w.Bool(stmt != nullptr);
  if (stmt == nullptr) {
    return OkStatus();
  }
  WriteDepthGuard dg(w);
  if (!dg.entered) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "IR cache stmt recursion limit exceeded"));
  }
  w.Loc(stmt->loc);
  return std::visit(
      [&](const auto& n) -> Status {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, ir::NopStmt>) {
          w.U8(1u);
        } else if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          w.U8(2u);
          w.Str(n.label);
          w.U32(static_cast<uint32_t>(n.stmts.size()));
          for (const auto& s : n.stmts) {
            SVPP_RETURN_IF_ERROR(WriteStmt(w, s.get()));
          }
          w.U32(static_cast<uint32_t>(n.auto_local_slots.size()));
          for (uint32_t sl : n.auto_local_slots) {
            w.U32(sl);
          }
        } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
          w.U8(3u);
          w.Bool(n.non_blocking);
          w.Bool(n.is_deposit);
          SVPP_RETURN_IF_ERROR(WriteLvalue(w, n.lhs));
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.rhs.get()));
          w.Bool(n.intra != nullptr);
          if (n.intra != nullptr) {
            SVPP_RETURN_IF_ERROR(WriteExpr(w, n.intra->delay.get()));
            SVPP_RETURN_IF_ERROR(WriteExpr(w, n.intra->cycle_delay.get()));
            w.U32(n.intra->cycle_clk.raw);
            w.U8(static_cast<uint8_t>(n.intra->cycle_edge));
          }
        } else if constexpr (std::is_same_v<T, ir::ForceReleaseIrStmt>) {
          w.U8(4u);
          w.U8(static_cast<uint8_t>(n.kind));
          w.U32(n.signal.raw);
          SVPP_RETURN_IF_ERROR(WriteSliceTarget(w, n.slice));
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.rhs.get()));
          w.U32(static_cast<uint32_t>(n.rhs_reads.size()));
          for (SignalId sid : n.rhs_reads) {
            w.U32(sid.raw);
          }
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          w.U8(5u);
          w.U8(static_cast<uint8_t>(n.qualifier));
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.cond.get()));
          w.Str(n.cond_text);
          SVPP_RETURN_IF_ERROR(WriteStmt(w, n.then_branch.get()));
          SVPP_RETURN_IF_ERROR(WriteStmt(w, n.else_branch.get()));
        } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          w.U8(6u);
          w.U8(static_cast<uint8_t>(n.kind));
          w.U8(static_cast<uint8_t>(n.qualifier));
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.selector.get()));
          w.Str(n.selector_text);
          w.U32(static_cast<uint32_t>(n.items.size()));
          for (const auto& it : n.items) {
            w.Bool(it.is_default);
            w.U32(static_cast<uint32_t>(it.patterns.size()));
            for (const auto& pat : it.patterns) {
              SVPP_RETURN_IF_ERROR(WriteExpr(w, pat.get()));
            }
            SVPP_RETURN_IF_ERROR(WriteStmt(w, it.body.get()));
          }
        } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
          w.U8(7u);
          w.U32(static_cast<uint32_t>(n.init.size()));
          for (const auto& s : n.init) {
            SVPP_RETURN_IF_ERROR(WriteStmt(w, s.get()));
          }
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.cond.get()));
          w.U32(static_cast<uint32_t>(n.step.size()));
          for (const auto& s : n.step) {
            SVPP_RETURN_IF_ERROR(WriteStmt(w, s.get()));
          }
          SVPP_RETURN_IF_ERROR(WriteStmt(w, n.body.get()));
        } else if constexpr (std::is_same_v<T, ir::WhileIrStmt>) {
          w.U8(8u);
          w.Bool(n.is_do_while);
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.cond.get()));
          SVPP_RETURN_IF_ERROR(WriteStmt(w, n.body.get()));
        } else if constexpr (std::is_same_v<T, ir::RepeatIrStmt>) {
          w.U8(9u);
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.count.get()));
          SVPP_RETURN_IF_ERROR(WriteStmt(w, n.body.get()));
        } else if constexpr (std::is_same_v<T, ir::ForeverIrStmt>) {
          w.U8(10u);
          SVPP_RETURN_IF_ERROR(WriteStmt(w, n.body.get()));
        } else if constexpr (std::is_same_v<T, ir::DelayIrStmt>) {
          w.U8(11u);
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.delay.get()));
          SVPP_RETURN_IF_ERROR(WriteStmt(w, n.body.get()));
          w.Bool(n.is_step);
        } else if constexpr (std::is_same_v<T, ir::EventWaitIrStmt>) {
          w.U8(12u);
          w.U32(static_cast<uint32_t>(n.events.size()));
          for (const auto& ev : n.events) {
            SVPP_RETURN_IF_ERROR(WriteSensitivity(w, ev));
          }
          w.U32(static_cast<uint32_t>(n.array_events.size()));
          for (ArrayId aid : n.array_events) {
            w.U32(aid.raw);
          }
          w.U32(static_cast<uint32_t>(n.dynamic_events.size()));
          for (const auto& de : n.dynamic_events) {
            SVPP_RETURN_IF_ERROR(WriteExpr(w, de.target_expr.get()));
            w.U8(static_cast<uint8_t>(de.edge));
            w.Str(de.clocking_name);
            SVPP_RETURN_IF_ERROR(WriteExpr(w, de.iff_expr.get()));
          }
          WriteOptU32(w, n.sequence_monitor);
          SVPP_RETURN_IF_ERROR(WriteStmt(w, n.body.get()));
        } else if constexpr (std::is_same_v<T, ir::TaskCallIrStmt>) {
          w.U8(13u);
          w.U32(n.subprogram_id);
          w.Bool(n.preserve_this);
          w.U32(static_cast<uint32_t>(n.args.size()));
          for (const auto& a : n.args) {
            SVPP_RETURN_IF_ERROR(WriteExpr(w, a.get()));
          }
          w.U32(static_cast<uint32_t>(n.arg_lvals.size()));
          for (const auto& lv : n.arg_lvals) {
            w.Bool(lv.has_value());
            if (lv.has_value()) {
              SVPP_RETURN_IF_ERROR(WriteLvalue(w, *lv));
            }
          }
        } else if constexpr (std::is_same_v<T, ir::ReturnIrStmt>) {
          w.U8(14u);
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.value.get()));
        } else if constexpr (std::is_same_v<T, ir::BreakIrStmt>) {
          w.U8(15u);
        } else if constexpr (std::is_same_v<T, ir::ContinueIrStmt>) {
          w.U8(16u);
        } else if constexpr (std::is_same_v<T, ir::DisplayIrStmt>) {
          w.U8(17u);
          w.U8(static_cast<uint8_t>(n.kind));
          w.U32(static_cast<uint32_t>(n.args.size()));
          for (const auto& a : n.args) {
            SVPP_RETURN_IF_ERROR(WriteExpr(w, a.get()));
          }
        } else if constexpr (std::is_same_v<T, ir::FinishIrStmt>) {
          w.U8(18u);
          w.Bool(n.is_stop);
          w.Bool(n.is_exit);
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.diag_level.get()));
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::AssertIrStmt>>) {
          if (n == nullptr) {
            return std::unexpected(
                Error::Make(ErrorCode::kUnsupportedConstruct, "null AssertIrStmt in IR cache"));
          }
          w.U8(19u);
          w.U8(static_cast<uint8_t>(n->kind));
          w.U8(static_cast<uint8_t>(n->defer_kind));
          w.U32(n->scope.raw);
          w.Str(n->label);
          w.Str(n->cond_text);
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n->cond.get()));
          SVPP_RETURN_IF_ERROR(WriteStmt(w, n->pass_stmt.get()));
          SVPP_RETURN_IF_ERROR(WriteStmt(w, n->fail_stmt.get()));
        } else if constexpr (std::is_same_v<T, ir::ForkIrStmt>) {
          w.U8(20u);
          w.U8(static_cast<uint8_t>(n.join_kind));
          w.U32(static_cast<uint32_t>(n.branches.size()));
          for (const auto& b : n.branches) {
            SVPP_RETURN_IF_ERROR(WriteStmt(w, b.get()));
          }
        } else if constexpr (std::is_same_v<T, ir::WaitCondIrStmt>) {
          w.U8(21u);
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.cond.get()));
          SVPP_RETURN_IF_ERROR(WriteStmt(w, n.body.get()));
        } else {
          return WriteHvlStmt(w, *stmt);
        }
        return OkStatus();
      },
      stmt->node);
}

Result<ir::IrStmtPtr> ReadStmt(BinReader& r) {
  if (!r.Bool()) {
    return ir::IrStmtPtr{};
  }
  ReadDepthGuard dg(r);
  if (!dg.entered) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "IR cache stmt recursion limit exceeded"));
  }
  auto st = std::make_unique<ir::IrStmt>();
  st->loc = r.Loc();
  const uint8_t tag = r.U8();
  if (!r.ok) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated IrStmt in IR cache"));
  }
  switch (tag) {
    case 1u:
      st->node = ir::NopStmt{};
      break;
    case 2u: {
      ir::BlockIrStmt b;
      b.label = r.Str();
      SVPP_ASSIGN_OR_RETURN(const uint32_t ns,
                            ReadCount(r, kMaxCacheElements, "invalid BlockIrStmt count"));
      b.stmts.reserve(ns);
      for (uint32_t i = 0; i < ns && r.ok; ++i) {
        SVPP_ASSIGN_OR_RETURN(auto s, ReadStmt(r));
        b.stmts.push_back(std::move(s));
      }
      SVPP_ASSIGN_OR_RETURN(const uint32_t na,
                            ReadCount(r, kMaxCacheElements, "invalid BlockIrStmt auto slots"));
      b.auto_local_slots.reserve(na);
      for (uint32_t i = 0; i < na && r.ok; ++i) {
        b.auto_local_slots.push_back(r.U32());
      }
      st->node = std::move(b);
      break;
    }
    case 3u: {
      ir::AssignIrStmt a;
      a.non_blocking = r.Bool();
      a.is_deposit = r.Bool();
      SVPP_ASSIGN_OR_RETURN(a.lhs, ReadLvalue(r));
      SVPP_ASSIGN_OR_RETURN(a.rhs, ReadExpr(r));
      if (r.Bool()) {
        auto& intra = a.EnsureIntra();
        SVPP_ASSIGN_OR_RETURN(intra.delay, ReadExpr(r));
        SVPP_ASSIGN_OR_RETURN(intra.cycle_delay, ReadExpr(r));
        intra.cycle_clk = SignalId(r.U32());
        intra.cycle_edge = ReadEnum<ir::IrEdge, ir::IrEdge::kEdge>(r);
      }
      st->node = std::move(a);
      break;
    }
    case 4u: {
      ir::ForceReleaseIrStmt f;
      f.kind = ReadEnum<ir::ForceReleaseIrStmt::Kind, ir::ForceReleaseIrStmt::Kind::kDeassign>(r);
      f.signal = SignalId(r.U32());
      SVPP_ASSIGN_OR_RETURN(f.slice, ReadSliceTarget(r));
      SVPP_ASSIGN_OR_RETURN(f.rhs, ReadExpr(r));
      SVPP_ASSIGN_OR_RETURN(const uint32_t nr,
                            ReadCount(r, kMaxCacheElements, "invalid ForceRelease rhs_reads"));
      f.rhs_reads.reserve(nr);
      for (uint32_t i = 0; i < nr && r.ok; ++i) {
        f.rhs_reads.emplace_back(r.U32());
      }
      st->node = std::move(f);
      break;
    }
    case 5u: {
      ir::IfIrStmt ifs;
      ifs.qualifier = ReadEnum<ir::IrBranchQualifier, ir::IrBranchQualifier::kPriority>(r);
      SVPP_ASSIGN_OR_RETURN(ifs.cond, ReadExpr(r));
      ifs.cond_text = r.Str();
      SVPP_ASSIGN_OR_RETURN(ifs.then_branch, ReadStmt(r));
      SVPP_ASSIGN_OR_RETURN(ifs.else_branch, ReadStmt(r));
      st->node = std::move(ifs);
      break;
    }
    case 6u: {
      ir::CaseIrStmt cs;
      cs.kind = ReadEnum<ir::IrCaseKind, ir::IrCaseKind::kCaseInside>(r);
      cs.qualifier = ReadEnum<ir::IrBranchQualifier, ir::IrBranchQualifier::kPriority>(r);
      SVPP_ASSIGN_OR_RETURN(cs.selector, ReadExpr(r));
      cs.selector_text = r.Str();
      SVPP_ASSIGN_OR_RETURN(const uint32_t ni,
                            ReadCount(r, kMaxCacheElements, "invalid CaseIrStmt items"));
      cs.items.reserve(ni);
      for (uint32_t i = 0; i < ni && r.ok; ++i) {
        ir::CaseIrItem item;
        item.is_default = r.Bool();
        SVPP_ASSIGN_OR_RETURN(const uint32_t np,
                              ReadCount(r, kMaxCacheElements, "invalid CaseIrItem patterns"));
        item.patterns.reserve(np);
        for (uint32_t j = 0; j < np && r.ok; ++j) {
          SVPP_ASSIGN_OR_RETURN(auto pat, ReadExpr(r));
          item.patterns.push_back(std::move(pat));
        }
        SVPP_ASSIGN_OR_RETURN(item.body, ReadStmt(r));
        cs.items.push_back(std::move(item));
      }
      st->node = std::move(cs);
      break;
    }
    case 7u: {
      ir::ForIrStmt fs;
      SVPP_ASSIGN_OR_RETURN(const uint32_t ni,
                            ReadCount(r, kMaxCacheElements, "invalid ForIrStmt init count"));
      fs.init.reserve(ni);
      for (uint32_t i = 0; i < ni && r.ok; ++i) {
        SVPP_ASSIGN_OR_RETURN(auto s, ReadStmt(r));
        fs.init.push_back(std::move(s));
      }
      SVPP_ASSIGN_OR_RETURN(fs.cond, ReadExpr(r));
      SVPP_ASSIGN_OR_RETURN(const uint32_t ns,
                            ReadCount(r, kMaxCacheElements, "invalid ForIrStmt step count"));
      fs.step.reserve(ns);
      for (uint32_t i = 0; i < ns && r.ok; ++i) {
        SVPP_ASSIGN_OR_RETURN(auto s, ReadStmt(r));
        fs.step.push_back(std::move(s));
      }
      SVPP_ASSIGN_OR_RETURN(fs.body, ReadStmt(r));
      st->node = std::move(fs);
      break;
    }
    case 8u: {
      ir::WhileIrStmt ws;
      ws.is_do_while = r.Bool();
      SVPP_ASSIGN_OR_RETURN(ws.cond, ReadExpr(r));
      SVPP_ASSIGN_OR_RETURN(ws.body, ReadStmt(r));
      st->node = std::move(ws);
      break;
    }
    case 9u: {
      ir::RepeatIrStmt rs;
      SVPP_ASSIGN_OR_RETURN(rs.count, ReadExpr(r));
      SVPP_ASSIGN_OR_RETURN(rs.body, ReadStmt(r));
      st->node = std::move(rs);
      break;
    }
    case 10u: {
      ir::ForeverIrStmt fs;
      SVPP_ASSIGN_OR_RETURN(fs.body, ReadStmt(r));
      st->node = std::move(fs);
      break;
    }
    case 11u: {
      ir::DelayIrStmt ds;
      SVPP_ASSIGN_OR_RETURN(ds.delay, ReadExpr(r));
      SVPP_ASSIGN_OR_RETURN(ds.body, ReadStmt(r));
      ds.is_step = r.Bool();
      st->node = std::move(ds);
      break;
    }
    case 12u: {
      ir::EventWaitIrStmt ew;
      SVPP_ASSIGN_OR_RETURN(const uint32_t ne,
                            ReadCount(r, kMaxCacheElements, "invalid EventWait events count"));
      ew.events.reserve(ne);
      for (uint32_t i = 0; i < ne && r.ok; ++i) {
        SVPP_ASSIGN_OR_RETURN(auto s, ReadSensitivity(r));
        ew.events.push_back(std::move(s));
      }
      SVPP_ASSIGN_OR_RETURN(
          const uint32_t nae,
          ReadCount(r, kMaxCacheElements, "invalid EventWait array_events count", 4u));
      ew.array_events.reserve(nae);
      for (uint32_t i = 0; i < nae && r.ok; ++i) {
        ew.array_events.emplace_back(r.U32());
      }
      SVPP_ASSIGN_OR_RETURN(const uint32_t nde,
                            ReadCount(r, kMaxCacheElements, "invalid EventWait dynamic events"));
      ew.dynamic_events.reserve(nde);
      for (uint32_t i = 0; i < nde && r.ok; ++i) {
        ir::DynamicSensitivity de;
        SVPP_ASSIGN_OR_RETURN(de.target_expr, ReadExpr(r));
        de.edge = ReadEnum<ir::IrEdge, ir::IrEdge::kEdge>(r);
        de.clocking_name = r.Str();
        SVPP_ASSIGN_OR_RETURN(auto iff, ReadExpr(r));
        if (iff != nullptr) {
          de.iff_expr = std::shared_ptr<ir::IrExpr>(std::move(iff));
        }
        ew.dynamic_events.push_back(std::move(de));
      }
      ew.sequence_monitor = ReadOptU32(r);
      SVPP_ASSIGN_OR_RETURN(ew.body, ReadStmt(r));
      st->node = std::move(ew);
      break;
    }
    case 13u: {
      ir::TaskCallIrStmt tc;
      tc.subprogram_id = r.U32();
      tc.preserve_this = r.Bool();
      SVPP_ASSIGN_OR_RETURN(const uint32_t na,
                            ReadCount(r, kMaxCacheElements, "invalid TaskCallIrStmt args"));
      tc.args.reserve(na);
      for (uint32_t i = 0; i < na && r.ok; ++i) {
        SVPP_ASSIGN_OR_RETURN(auto a, ReadExpr(r));
        tc.args.push_back(std::move(a));
      }
      SVPP_ASSIGN_OR_RETURN(const uint32_t nl,
                            ReadCount(r, kMaxCacheElements, "invalid TaskCallIrStmt lvals"));
      tc.arg_lvals.resize(nl);
      for (uint32_t i = 0; i < nl && r.ok; ++i) {
        if (r.Bool()) {
          SVPP_ASSIGN_OR_RETURN(tc.arg_lvals[i], ReadLvalue(r));
        }
      }
      st->node = std::move(tc);
      break;
    }
    case 14u: {
      ir::ReturnIrStmt ret;
      SVPP_ASSIGN_OR_RETURN(ret.value, ReadExpr(r));
      st->node = std::move(ret);
      break;
    }
    case 15u:
      st->node = ir::BreakIrStmt{};
      break;
    case 16u:
      st->node = ir::ContinueIrStmt{};
      break;
    case 17u: {
      ir::DisplayIrStmt d;
      d.kind = ReadEnum<ir::DisplayKind, ir::DisplayKind::kFatal>(r);
      SVPP_ASSIGN_OR_RETURN(const uint32_t na,
                            ReadCount(r, kMaxCacheElements, "invalid DisplayIrStmt args"));
      d.args.reserve(na);
      for (uint32_t i = 0; i < na && r.ok; ++i) {
        SVPP_ASSIGN_OR_RETURN(auto a, ReadExpr(r));
        d.args.push_back(std::move(a));
      }
      st->node = std::move(d);
      break;
    }
    case 18u: {
      ir::FinishIrStmt fn;
      fn.is_stop = r.Bool();
      fn.is_exit = r.Bool();
      SVPP_ASSIGN_OR_RETURN(fn.diag_level, ReadExpr(r));
      st->node = std::move(fn);
      break;
    }
    case 19u: {
      ir::AssertIrStmt as;
      as.kind = ReadEnum<ir::AssertKind, ir::AssertKind::kExpect>(r);
      as.defer_kind = ReadEnum<ir::AssertDeferKind, ir::AssertDeferKind::kFinal>(r);
      as.scope = ScopeId(r.U32());
      as.label = r.Str();
      as.cond_text = r.Str();
      SVPP_ASSIGN_OR_RETURN(as.cond, ReadExpr(r));
      SVPP_ASSIGN_OR_RETURN(as.pass_stmt, ReadStmt(r));
      SVPP_ASSIGN_OR_RETURN(as.fail_stmt, ReadStmt(r));
      st->node = std::make_unique<ir::AssertIrStmt>(std::move(as));
      break;
    }
    case 20u: {
      ir::ForkIrStmt fk;
      fk.join_kind = ReadEnum<ir::IrForkJoinKind, ir::IrForkJoinKind::kJoinNone>(r);
      SVPP_ASSIGN_OR_RETURN(const uint32_t nb,
                            ReadCount(r, kMaxCacheElements, "invalid ForkIrStmt branches"));
      fk.branches.reserve(nb);
      for (uint32_t i = 0; i < nb && r.ok; ++i) {
        SVPP_ASSIGN_OR_RETURN(auto b, ReadStmt(r));
        fk.branches.push_back(std::move(b));
      }
      st->node = std::move(fk);
      break;
    }
    case 21u: {
      ir::WaitCondIrStmt wc;
      SVPP_ASSIGN_OR_RETURN(wc.cond, ReadExpr(r));
      SVPP_ASSIGN_OR_RETURN(wc.body, ReadStmt(r));
      st->node = std::move(wc);
      break;
    }
    default:
      return ReadHvlStmt(r, std::move(st), tag);
  }
  if (!r.ok) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated IrStmt payload in IR cache"));
  }
  return st;
}

Status WriteGateSpec(BinWriter& w, const std::optional<ir::GateEvalSpec>& spec) {
  w.Bool(spec.has_value());
  if (!spec.has_value()) {
    return OkStatus();
  }
  const ir::GateEvalSpec& gs = *spec;
  w.U8(static_cast<uint8_t>(gs.kind));
  w.U32(gs.width);
  SVPP_RETURN_IF_ERROR(WriteExpr(w, gs.data_expr.get()));
  SVPP_RETURN_IF_ERROR(WriteExpr(w, gs.ctrl_expr.get()));
  w.U32(static_cast<uint32_t>(gs.extra_inputs.size()));
  for (const auto& ex : gs.extra_inputs) {
    SVPP_RETURN_IF_ERROR(WriteExpr(w, ex.get()));
  }
  w.Bool(gs.net_target.has_value());
  if (const auto& nt = gs.net_target; nt.has_value()) {
    w.U32(nt->net.raw);
    w.U32(nt->driver.raw);
    w.U32(nt->slice_lsb);
    w.U32(nt->width);
  }
  w.Bool(gs.direct_target.has_value());
  if (const auto& dt = gs.direct_target; dt.has_value()) {
    SVPP_RETURN_IF_ERROR(WriteLvalue(w, *dt));
  }
  return OkStatus();
}

Result<std::optional<ir::GateEvalSpec>> ReadGateSpec(BinReader& r) {
  if (!r.Bool()) {
    return std::optional<ir::GateEvalSpec>{std::nullopt};
  }
  ir::GateEvalSpec gs;
  gs.kind = ReadEnum<ir::SimGateKind, ir::SimGateKind::kNotif1>(r);
  gs.width = r.U32();
  SVPP_ASSIGN_OR_RETURN(gs.data_expr, ReadExpr(r));
  SVPP_ASSIGN_OR_RETURN(gs.ctrl_expr, ReadExpr(r));
  SVPP_ASSIGN_OR_RETURN(const uint32_t nex_in,
                        ReadCount(r, kMaxCacheElements, "invalid GateEvalSpec input count"));
  gs.extra_inputs.reserve(nex_in);
  for (uint32_t j = 0; j < nex_in && r.ok; ++j) {
    SVPP_ASSIGN_OR_RETURN(auto ex, ReadExpr(r));
    gs.extra_inputs.push_back(std::move(ex));
  }
  if (r.Bool()) {
    ir::NetDriverTarget nt;
    nt.net = NetId(r.U32());
    nt.driver = DriverId(r.U32());
    nt.slice_lsb = r.U32();
    nt.width = r.U32();
    gs.net_target = nt;
  }
  if (r.Bool()) {
    SVPP_ASSIGN_OR_RETURN(gs.direct_target, ReadLvalue(r));
  }
  if (!r.ok) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated GateEvalSpec in IR cache"));
  }
  return std::optional<ir::GateEvalSpec>{std::move(gs)};
}

}  // namespace svpp::sim::ir_cache_detail
