// =============================================================================
// svpp_sim/src/ir_cache_hvl_stmt_codec.cpp — HVL/SVA/CRV IrStmt & Subprogram Codec
// =============================================================================

/// @file ir_cache_hvl_stmt_codec.cpp
/// @brief Deterministic binary encoder/decoder for HVL/SVA/CRV `IrStmt` nodes
///        (tags 22..40) and `SimSubprogram` records in the SimDesign cache.

#include <memory>
#include <type_traits>
#include <utility>
#include <variant>

#include "ir_cache_internal.hpp"

namespace svpp::sim::ir_cache_detail {

Status WriteHvlStmt(BinWriter& w, const ir::IrStmt& stmt) {
  return std::visit(
      [&](const auto& n) -> Status {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, ir::ReadMemIrStmt>) {
          w.U8(22u);
          w.Bool(n.is_hex);
          w.Bool(n.is_write);
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.filename_expr.get()));
          w.U32(n.array.raw);
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.start_expr.get()));
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.finish_expr.get()));
        } else if constexpr (std::is_same_v<T, ir::AssertControlIrStmt>) {
          w.U8(23u);
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.control_type.get()));
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.assertion_type.get()));
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.directive_type.get()));
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.levels.get()));
          w.U32(static_cast<uint32_t>(n.target_paths.size()));
          for (const auto& tp : n.target_paths) {
            w.Str(tp);
          }
        } else if constexpr (std::is_same_v<T, ir::ExpectIrStmt>) {
          w.U8(24u);
          w.U32(n.assertion_id);
          w.U32(n.scope.raw);
          w.Str(n.label);
          SVPP_RETURN_IF_ERROR(WriteStmt(w, n.pass_stmt.get()));
          SVPP_RETURN_IF_ERROR(WriteStmt(w, n.fail_stmt.get()));
        } else if constexpr (std::is_same_v<T, ir::WaitForkIrStmt>) {
          w.U8(25u);
        } else if constexpr (std::is_same_v<T, ir::DisableForkIrStmt>) {
          w.U8(26u);
        } else if constexpr (std::is_same_v<T, ir::DisableBlockIrStmt>) {
          w.U8(27u);
          w.Str(n.target_block);
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::CastIrStmt>>) {
          if (n == nullptr) {
            return std::unexpected(
                Error::Make(ErrorCode::kUnsupportedConstruct, "null CastIrStmt in IR cache"));
          }
          w.U8(28u);
          SVPP_RETURN_IF_ERROR(WriteLvalue(w, n->dest));
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n->src.get()));
          w.Bool(n->silent_on_fail);
        } else if constexpr (std::is_same_v<T, ir::FileIoIrStmt>) {
          w.U8(29u);
          w.U8(static_cast<uint8_t>(n.kind));
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.fd_expr.get()));
          w.U32(n.array_target.raw);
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
        } else if constexpr (std::is_same_v<T, ir::TimeSysTaskIrStmt>) {
          w.U8(30u);
          w.U8(static_cast<uint8_t>(n.kind));
          w.U32(n.target_scope.raw);
          w.U32(static_cast<uint32_t>(n.args.size()));
          for (const auto& a : n.args) {
            SVPP_RETURN_IF_ERROR(WriteExpr(w, a.get()));
          }
        } else if constexpr (std::is_same_v<T, ir::TriggerEventIrStmt>) {
          w.U8(31u);
          w.Bool(n.non_blocking);
          w.U32(n.event_sig.raw);
          WriteOptU32(w, n.local_slot);
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.event_expr.get()));
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.delay.get()));
        } else if constexpr (std::is_same_v<T, ir::WaitEventHandleIrStmt>) {
          w.U8(32u);
          w.U32(n.event_sig.raw);
          WriteOptU32(w, n.local_slot);
          SVPP_RETURN_IF_ERROR(WriteStmt(w, n.body.get()));
        } else if constexpr (std::is_same_v<T, ir::WaitOrderIrStmt>) {
          w.U8(33u);
          w.U32(static_cast<uint32_t>(n.events.size()));
          for (const auto& ev : n.events) {
            SVPP_RETURN_IF_ERROR(WriteExpr(w, ev.get()));
          }
          SVPP_RETURN_IF_ERROR(WriteStmt(w, n.pass_stmt.get()));
          SVPP_RETURN_IF_ERROR(WriteStmt(w, n.fail_stmt.get()));
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::HvlMethodCallIrStmt>>) {
          if (n == nullptr) {
            return std::unexpected(Error::Make(ErrorCode::kUnsupportedConstruct,
                                               "null HvlMethodCallIrStmt in IR cache"));
          }
          w.U8(34u);
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n->receiver.get()));
          w.Bool(n->receiver_lval.has_value());
          if (n->receiver_lval.has_value()) {
            SVPP_RETURN_IF_ERROR(WriteLvalue(w, *n->receiver_lval));
          }
          w.Str(n->method);
          w.U32(static_cast<uint32_t>(n->args.size()));
          for (const auto& a : n->args) {
            SVPP_RETURN_IF_ERROR(WriteExpr(w, a.get()));
          }
          w.U32(static_cast<uint32_t>(n->arg_lvals.size()));
          for (const auto& alv : n->arg_lvals) {
            w.Bool(alv.has_value());
            if (alv.has_value()) {
              SVPP_RETURN_IF_ERROR(WriteLvalue(w, *alv));
            }
          }
          w.U64(n->default_arg_mask);
          WriteOptU32(w, n->static_subprogram_id);
        } else if constexpr (std::is_same_v<T, ir::CycleDelayIrStmt>) {
          w.U8(35u);
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.cycles.get()));
          w.U32(n.clock_sig.raw);
          w.U8(static_cast<uint8_t>(n.clock_edge));
          WriteOptionalU32(w, n.clocking_block_id);
          SVPP_RETURN_IF_ERROR(WriteStmt(w, n.body.get()));
        } else if constexpr (std::is_same_v<T, ir::RandomizeIrStmt>) {
          w.U8(36u);
          w.Bool(n.expr != nullptr);
          if (n.expr != nullptr) {
            SVPP_RETURN_IF_ERROR(WriteRandomizeExprPayload(w, *n.expr));
          }
        } else if constexpr (std::is_same_v<T, ir::CrvModeIrStmt>) {
          w.U8(37u);
          w.Bool(n.is_constraint_mode);
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.obj_expr.get()));
          w.Str(n.target_name);
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.value_expr.get()));
        } else if constexpr (std::is_same_v<T, ir::CovDbIrStmt>) {
          w.U8(38u);
          w.Bool(n.is_load);
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.path_expr.get()));
        } else if constexpr (std::is_same_v<T, ir::ArrayMethodIrStmt>) {
          w.U8(39u);
          w.U8(static_cast<uint8_t>(n.kind));
          w.U32(n.fixed_array.raw);
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.collection_expr.get()));
          w.U8(static_cast<uint8_t>(n.collection_kind));
          w.U32(n.elem_width);
          w.Bool(n.elem_signed);
          w.Bool(n.elem_is_string);
          w.U32(n.item_slot);
          w.U32(n.index_slot);
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.with_expr.get()));
        } else if constexpr (std::is_same_v<T, ir::DumpControlIrStmt>) {
          w.U8(40u);
          w.U8(static_cast<uint8_t>(n.kind));
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.path_or_stream_expr.get()));
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.level_or_limit_or_id_expr.get()));
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.label_or_status_expr.get()));
          w.U32(static_cast<uint32_t>(n.target_paths.size()));
          for (const auto& tp : n.target_paths) {
            w.Str(tp);
          }
        } else if constexpr (std::is_same_v<T, ir::HdlXmrOpIrStmt>) {
          w.U8(41u);
          w.U8(static_cast<uint8_t>(n.kind));
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.arg0.get()));
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.arg1.get()));
          w.U32(n.caller_scope.raw);
        } else {
          return std::unexpected(
              Error::Make(ErrorCode::kUnsupportedConstruct, "unsupported IrStmt kind in IR cache"));
        }
        return OkStatus();
      },
      stmt.node);
}

Result<ir::IrStmtPtr> ReadHvlStmt(BinReader& r, ir::IrStmtPtr st, uint8_t tag) {
  switch (tag) {
    case 22u: {
      ir::ReadMemIrStmt rm;
      rm.is_hex = r.Bool();
      rm.is_write = r.Bool();
      SVPP_ASSIGN_OR_RETURN(rm.filename_expr, ReadExpr(r));
      rm.array = ArrayId(r.U32());
      SVPP_ASSIGN_OR_RETURN(rm.start_expr, ReadExpr(r));
      SVPP_ASSIGN_OR_RETURN(rm.finish_expr, ReadExpr(r));
      st->node = std::move(rm);
      break;
    }
    case 23u: {
      ir::AssertControlIrStmt ac;
      SVPP_ASSIGN_OR_RETURN(ac.control_type, ReadExpr(r));
      SVPP_ASSIGN_OR_RETURN(ac.assertion_type, ReadExpr(r));
      SVPP_ASSIGN_OR_RETURN(ac.directive_type, ReadExpr(r));
      SVPP_ASSIGN_OR_RETURN(ac.levels, ReadExpr(r));
      SVPP_ASSIGN_OR_RETURN(const uint32_t nt,
                            ReadCount(r, kMaxCacheElements, "invalid AssertControl target_paths"));
      ac.target_paths.reserve(nt);
      for (uint32_t i = 0; i < nt && r.ok; ++i) {
        ac.target_paths.push_back(r.Str());
      }
      st->node = std::move(ac);
      break;
    }
    case 24u: {
      ir::ExpectIrStmt ex;
      ex.assertion_id = r.U32();
      ex.scope = ScopeId(r.U32());
      ex.label = r.Str();
      SVPP_ASSIGN_OR_RETURN(ex.pass_stmt, ReadStmt(r));
      SVPP_ASSIGN_OR_RETURN(ex.fail_stmt, ReadStmt(r));
      st->node = std::move(ex);
      break;
    }
    case 25u:
      st->node = ir::WaitForkIrStmt{};
      break;
    case 26u:
      st->node = ir::DisableForkIrStmt{};
      break;
    case 27u:
      st->node = ir::DisableBlockIrStmt{.target_block = r.Str()};
      break;
    case 28u: {
      ir::CastIrStmt cs;
      SVPP_ASSIGN_OR_RETURN(cs.dest, ReadLvalue(r));
      SVPP_ASSIGN_OR_RETURN(cs.src, ReadExpr(r));
      cs.silent_on_fail = r.Bool();
      st->node = std::make_unique<ir::CastIrStmt>(std::move(cs));
      break;
    }
    case 29u: {
      ir::FileIoIrStmt fi;
      fi.kind = ReadEnum<ir::FileIoIrStmt::Kind, ir::FileIoIrStmt::Kind::kFerror>(r);
      SVPP_ASSIGN_OR_RETURN(fi.fd_expr, ReadExpr(r));
      fi.array_target = ArrayId(r.U32());
      SVPP_ASSIGN_OR_RETURN(const uint32_t na,
                            ReadCount(r, kMaxCacheElements, "invalid FileIoIrStmt args"));
      fi.args.reserve(na);
      for (uint32_t i = 0; i < na && r.ok; ++i) {
        SVPP_ASSIGN_OR_RETURN(auto a, ReadExpr(r));
        fi.args.push_back(std::move(a));
      }
      SVPP_ASSIGN_OR_RETURN(const uint32_t nl,
                            ReadCount(r, kMaxCacheElements, "invalid FileIoIrStmt lvals"));
      fi.arg_lvals.resize(nl);
      for (uint32_t i = 0; i < nl && r.ok; ++i) {
        if (r.Bool()) {
          SVPP_ASSIGN_OR_RETURN(fi.arg_lvals[i], ReadLvalue(r));
        }
      }
      st->node = std::move(fi);
      break;
    }
    case 30u: {
      ir::TimeSysTaskIrStmt ts;
      ts.kind = ReadEnum<ir::TimeSysTaskIrStmt::Kind, ir::TimeSysTaskIrStmt::Kind::kSdfAnnotate>(r);
      ts.target_scope = ScopeId(r.U32());
      SVPP_ASSIGN_OR_RETURN(const uint32_t na,
                            ReadCount(r, kMaxCacheElements, "invalid TimeSysTask args"));
      ts.args.reserve(na);
      for (uint32_t i = 0; i < na && r.ok; ++i) {
        SVPP_ASSIGN_OR_RETURN(auto a, ReadExpr(r));
        ts.args.push_back(std::move(a));
      }
      st->node = std::move(ts);
      break;
    }
    case 31u: {
      ir::TriggerEventIrStmt te;
      te.non_blocking = r.Bool();
      te.event_sig = SignalId(r.U32());
      te.local_slot = ReadOptU32(r);
      SVPP_ASSIGN_OR_RETURN(te.event_expr, ReadExpr(r));
      SVPP_ASSIGN_OR_RETURN(te.delay, ReadExpr(r));
      st->node = std::move(te);
      break;
    }
    case 32u: {
      ir::WaitEventHandleIrStmt we;
      we.event_sig = SignalId(r.U32());
      we.local_slot = ReadOptU32(r);
      SVPP_ASSIGN_OR_RETURN(we.body, ReadStmt(r));
      st->node = std::move(we);
      break;
    }
    case 33u: {
      ir::WaitOrderIrStmt wo;
      SVPP_ASSIGN_OR_RETURN(const uint32_t ne,
                            ReadCount(r, kMaxCacheElements, "invalid WaitOrder events count"));
      wo.events.reserve(ne);
      for (uint32_t i = 0; i < ne && r.ok; ++i) {
        SVPP_ASSIGN_OR_RETURN(auto ev, ReadExpr(r));
        wo.events.push_back(std::move(ev));
      }
      SVPP_ASSIGN_OR_RETURN(wo.pass_stmt, ReadStmt(r));
      SVPP_ASSIGN_OR_RETURN(wo.fail_stmt, ReadStmt(r));
      st->node = std::move(wo);
      break;
    }
    case 34u: {
      ir::HvlMethodCallIrStmt mc;
      SVPP_ASSIGN_OR_RETURN(mc.receiver, ReadExpr(r));
      if (r.Bool()) {
        SVPP_ASSIGN_OR_RETURN(mc.receiver_lval, ReadLvalue(r));
      }
      mc.method = r.Str();
      SVPP_ASSIGN_OR_RETURN(const uint32_t na,
                            ReadCount(r, kMaxCacheElements, "invalid HvlMethodCallIrStmt args"));
      mc.args.reserve(na);
      for (uint32_t i = 0; i < na && r.ok; ++i) {
        SVPP_ASSIGN_OR_RETURN(auto a, ReadExpr(r));
        mc.args.push_back(std::move(a));
      }
      SVPP_ASSIGN_OR_RETURN(const uint32_t nl,
                            ReadCount(r, kMaxCacheElements, "invalid HvlMethodCallIrStmt lvals"));
      mc.arg_lvals.resize(nl);
      for (uint32_t i = 0; i < nl && r.ok; ++i) {
        if (r.Bool()) {
          SVPP_ASSIGN_OR_RETURN(mc.arg_lvals[i], ReadLvalue(r));
        }
      }
      mc.default_arg_mask = r.U64();
      mc.static_subprogram_id = ReadOptU32(r);
      st->node = std::make_unique<ir::HvlMethodCallIrStmt>(std::move(mc));
      break;
    }
    case 35u: {
      ir::CycleDelayIrStmt cd;
      SVPP_ASSIGN_OR_RETURN(cd.cycles, ReadExpr(r));
      cd.clock_sig = SignalId(r.U32());
      cd.clock_edge = ReadEnum<ir::IrEdge, ir::IrEdge::kEdge>(r);
      cd.clocking_block_id = ReadOptionalU32(r);
      SVPP_ASSIGN_OR_RETURN(cd.body, ReadStmt(r));
      st->node = std::move(cd);
      break;
    }
    case 36u: {
      ir::RandomizeIrStmt rs;
      if (r.Bool()) {
        SVPP_ASSIGN_OR_RETURN(auto rnd, ReadRandomizeExprPayload(r));
        rs.expr = std::make_unique<ir::RandomizeIrExpr>(std::move(rnd));
      }
      st->node = std::move(rs);
      break;
    }
    case 37u: {
      ir::CrvModeIrStmt cm;
      cm.is_constraint_mode = r.Bool();
      SVPP_ASSIGN_OR_RETURN(cm.obj_expr, ReadExpr(r));
      cm.target_name = r.Str();
      SVPP_ASSIGN_OR_RETURN(cm.value_expr, ReadExpr(r));
      st->node = std::move(cm);
      break;
    }
    case 38u: {
      ir::CovDbIrStmt cd;
      cd.is_load = r.Bool();
      SVPP_ASSIGN_OR_RETURN(cd.path_expr, ReadExpr(r));
      st->node = std::move(cd);
      break;
    }
    case 39u: {
      ir::ArrayMethodIrStmt am;
      am.kind = ReadEnum<ir::ArrayMethodKind, ir::ArrayMethodKind::kShuffle>(r);
      am.fixed_array = ArrayId(r.U32());
      SVPP_ASSIGN_OR_RETURN(am.collection_expr, ReadExpr(r));
      am.collection_kind = ReadEnum<ir::HvlKind, kMaxHvlKind>(r);
      am.elem_width = r.U32();
      am.elem_signed = r.Bool();
      am.elem_is_string = r.Bool();
      am.item_slot = r.U32();
      am.index_slot = r.U32();
      SVPP_ASSIGN_OR_RETURN(am.with_expr, ReadExpr(r));
      st->node = std::move(am);
      break;
    }
    case 40u: {
      ir::DumpControlIrStmt dc;
      dc.kind = ReadEnum<ir::DumpControlIrStmt::Kind, ir::DumpControlIrStmt::Kind::kDumpAll>(r);
      SVPP_ASSIGN_OR_RETURN(dc.path_or_stream_expr, ReadExpr(r));
      SVPP_ASSIGN_OR_RETURN(dc.level_or_limit_or_id_expr, ReadExpr(r));
      SVPP_ASSIGN_OR_RETURN(dc.label_or_status_expr, ReadExpr(r));
      SVPP_ASSIGN_OR_RETURN(const uint32_t nt,
                            ReadCount(r, kMaxCacheElements, "invalid DumpControl target_paths"));
      dc.target_paths.reserve(nt);
      for (uint32_t i = 0; i < nt && r.ok; ++i) {
        dc.target_paths.push_back(r.Str());
      }
      st->node = std::move(dc);
      break;
    }
    case 41u: {
      ir::HdlXmrOpIrStmt xmr;
      xmr.kind = ReadEnum<ir::HdlXmrOpIrStmt::Kind, ir::HdlXmrOpIrStmt::Kind::kMirrorForce>(r);
      SVPP_ASSIGN_OR_RETURN(xmr.arg0, ReadExpr(r));
      SVPP_ASSIGN_OR_RETURN(xmr.arg1, ReadExpr(r));
      xmr.caller_scope = ScopeId(r.U32());
      st->node = std::move(xmr);
      break;
    }
    default:
      return std::unexpected(Error::Make(ErrorCode::kIo, "unknown IrStmt tag in IR cache"));
  }
  if (!r.ok) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated HVL IrStmt in IR cache"));
  }
  return st;
}

Status WriteDpiArgExtra(BinWriter& w, const ir::SubprogramArgMeta& arg);
Status ReadDpiArgExtra(BinReader& r, ir::SubprogramArgMeta& arg);

Status WriteSubprogram(BinWriter& w, const ir::SimSubprogram& sub) {
  w.U32(sub.id);
  w.Str(sub.full_path);
  w.I32(sub.timescale.unit_exp);
  w.I32(sub.timescale.precision_exp);
  w.Bool(sub.has_timescale);
  w.Bool(sub.is_task);
  w.Bool(sub.is_automatic);
  w.Bool(sub.returns_void);
  w.U32(sub.return_slot);
  w.U32(sub.return_width);
  w.Bool(sub.return_signed);
  w.Bool(sub.return_four_state);
  w.Bool(sub.return_is_real);
  w.Bool(sub.return_is_shortreal);
  w.Bool(sub.is_dpi_import);
  w.Bool(sub.dpi_is_context);
  w.Str(sub.dpi_c_name);
  w.U32(sub.dpi_scope.raw);
  w.U32(sub.owner_scope.raw);
  w.U8(static_cast<uint8_t>(sub.return_dpi_type));
  w.U32(static_cast<uint32_t>(sub.args.size()));
  for (const auto& arg : sub.args) {
    w.Str(arg.name);
    w.U8(static_cast<uint8_t>(arg.dir));
    w.Bool(arg.is_const);
    w.U32(arg.local_slot);
    w.U32(arg.width);
    w.Bool(arg.is_signed);
    w.Bool(arg.four_state);
    w.Bool(arg.is_real);
    w.Bool(arg.is_shortreal);
    w.Bool(arg.is_open_array);
    w.U8(static_cast<uint8_t>(arg.dpi_type));
    SVPP_RETURN_IF_ERROR(WriteDpiArgExtra(w, arg));
  }
  w.U32(static_cast<uint32_t>(sub.locals.size()));
  for (const auto& lm : sub.locals) {
    WriteLocalMeta(w, lm);
  }
  w.U32(static_cast<uint32_t>(sub.body.size()));
  for (const auto& st : sub.body) {
    SVPP_RETURN_IF_ERROR(WriteStmt(w, st.get()));
  }
  w.Loc(sub.loc);
  return OkStatus();
}

Result<ir::SimSubprogram> ReadSubprogram(BinReader& r) {
  ir::SimSubprogram sub;
  sub.id = r.U32();
  sub.full_path = r.Str();
  sub.timescale.unit_exp = r.I32();
  sub.timescale.precision_exp = r.I32();
  sub.has_timescale = r.Bool();
  sub.is_task = r.Bool();
  sub.is_automatic = r.Bool();
  sub.returns_void = r.Bool();
  sub.return_slot = r.U32();
  sub.return_width = r.U32();
  sub.return_signed = r.Bool();
  sub.return_four_state = r.Bool();
  sub.return_is_real = r.Bool();
  sub.return_is_shortreal = r.Bool();
  sub.is_dpi_import = r.Bool();
  sub.dpi_is_context = r.Bool();
  sub.dpi_c_name = r.Str();
  sub.dpi_scope = ScopeId(r.U32());
  sub.owner_scope = ScopeId(r.U32());
  sub.return_dpi_type = ReadEnum<ir::DpiTypeKind, kMaxDpiTypeKind>(r);
  SVPP_ASSIGN_OR_RETURN(const uint32_t na,
                        ReadCount(r, kMaxCacheElements, "invalid Subprogram args count"));
  sub.args.reserve(na);
  for (uint32_t j = 0; j < na && r.ok; ++j) {
    ir::SubprogramArgMeta arg;
    arg.name = r.Str();
    arg.dir = ReadEnum<ir::ArgDir, ir::ArgDir::kRef>(r);
    arg.is_const = r.Bool();
    arg.local_slot = r.U32();
    arg.width = r.U32();
    arg.is_signed = r.Bool();
    arg.four_state = r.Bool();
    arg.is_real = r.Bool();
    arg.is_shortreal = r.Bool();
    arg.is_open_array = r.Bool();
    arg.dpi_type = ReadEnum<ir::DpiTypeKind, kMaxDpiTypeKind>(r);
    SVPP_RETURN_IF_ERROR(ReadDpiArgExtra(r, arg));
    sub.args.push_back(std::move(arg));
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t nl,
                        ReadCount(r, kMaxCacheElements, "invalid Subprogram locals count"));
  sub.locals.reserve(nl);
  for (uint32_t j = 0; j < nl && r.ok; ++j) {
    SVPP_ASSIGN_OR_RETURN(auto lm, ReadLocalMeta(r));
    sub.locals.push_back(std::move(lm));
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t nb,
                        ReadCount(r, kMaxCacheElements, "invalid Subprogram body count"));
  sub.body.reserve(nb);
  for (uint32_t j = 0; j < nb && r.ok; ++j) {
    SVPP_ASSIGN_OR_RETURN(auto st, ReadStmt(r));
    sub.body.push_back(std::move(st));
  }
  sub.loc = r.Loc();
  if (!r.ok) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated SimSubprogram in IR cache"));
  }
  return sub;
}

Status WriteProcessTemplate(BinWriter& w, const ir::ProcessTemplate& tmpl) {
  w.U32(tmpl.id.raw);
  w.U8(static_cast<uint8_t>(tmpl.kind));
  w.U32(static_cast<uint32_t>(tmpl.locals.size()));
  for (const auto& lm : tmpl.locals) {
    WriteLocalMeta(w, lm);
  }
  SVPP_RETURN_IF_ERROR(WriteStmt(w, tmpl.body.get()));
  SVPP_RETURN_IF_ERROR(WriteExpr(w, tmpl.cont_rhs.get()));
  w.U32(static_cast<uint32_t>(tmpl.sig_slots.size()));
  for (const auto& sm : tmpl.sig_slots) {
    w.U32(sm.slot);
    w.U32(sm.width);
    w.Bool(sm.is_signed);
    w.Bool(sm.four_state);
  }
  w.U32(static_cast<uint32_t>(tmpl.arr_slots.size()));
  for (const auto& am : tmpl.arr_slots) {
    w.U32(am.slot);
    w.U32(am.elem_width);
    w.Bool(am.elem_signed);
    w.Bool(am.elem_four_state);
    w.U32(am.dim_count);
  }
  auto write_u32_vec = [&](const std::vector<uint32_t>& vec) {
    w.U32(static_cast<uint32_t>(vec.size()));
    for (uint32_t v : vec) {
      w.U32(v);
    }
  };
  write_u32_vec(tmpl.read_sig_slots);
  write_u32_vec(tmpl.read_arr_slots);
  write_u32_vec(tmpl.write_sig_slots);
  write_u32_vec(tmpl.write_arr_slots);
  w.U32(tmpl.cont_net_target_slot);
  w.U32(tmpl.cont_net_slice_lsb);
  w.U32(tmpl.cont_net_width);
  w.Loc(tmpl.loc);
  return OkStatus();
}

Result<ir::ProcessTemplate> ReadProcessTemplate(BinReader& r) {
  ir::ProcessTemplate tmpl;
  tmpl.id = ir::TemplateId(r.U32());
  tmpl.kind = ReadEnum<ir::SimProcessKind, ir::SimProcessKind::kGatePrimitive>(r);
  SVPP_ASSIGN_OR_RETURN(const uint32_t nl,
                        ReadCount(r, kMaxCacheElements, "invalid template locals count"));
  tmpl.locals.reserve(nl);
  for (uint32_t j = 0; j < nl && r.ok; ++j) {
    SVPP_ASSIGN_OR_RETURN(auto lm, ReadLocalMeta(r));
    tmpl.locals.push_back(std::move(lm));
  }
  SVPP_ASSIGN_OR_RETURN(tmpl.body, ReadStmt(r));
  SVPP_ASSIGN_OR_RETURN(tmpl.cont_rhs, ReadExpr(r));
  SVPP_ASSIGN_OR_RETURN(const uint32_t nss,
                        ReadCount(r, kMaxCacheElements, "invalid template sig_slots count"));
  tmpl.sig_slots.reserve(nss);
  for (uint32_t j = 0; j < nss && r.ok; ++j) {
    ir::TemplateSigSlotMeta sm;
    sm.slot = r.U32();
    sm.width = r.U32();
    sm.is_signed = r.Bool();
    sm.four_state = r.Bool();
    tmpl.sig_slots.push_back(sm);
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t nas,
                        ReadCount(r, kMaxCacheElements, "invalid template arr_slots count"));
  tmpl.arr_slots.reserve(nas);
  for (uint32_t j = 0; j < nas && r.ok; ++j) {
    ir::TemplateArrSlotMeta am;
    am.slot = r.U32();
    am.elem_width = r.U32();
    am.elem_signed = r.Bool();
    am.elem_four_state = r.Bool();
    am.dim_count = r.U32();
    tmpl.arr_slots.push_back(am);
  }
  auto read_u32_vec = [&](std::vector<uint32_t>& vec, const char* msg) -> Status {
    SVPP_ASSIGN_OR_RETURN(const uint32_t n, ReadCount(r, kMaxCacheElements, msg));
    vec.reserve(n);
    for (uint32_t j = 0; j < n && r.ok; ++j) {
      vec.push_back(r.U32());
    }
    return OkStatus();
  };
  SVPP_RETURN_IF_ERROR(read_u32_vec(tmpl.read_sig_slots, "invalid template read_sig_slots"));
  SVPP_RETURN_IF_ERROR(read_u32_vec(tmpl.read_arr_slots, "invalid template read_arr_slots"));
  SVPP_RETURN_IF_ERROR(read_u32_vec(tmpl.write_sig_slots, "invalid template write_sig_slots"));
  SVPP_RETURN_IF_ERROR(read_u32_vec(tmpl.write_arr_slots, "invalid template write_arr_slots"));
  tmpl.cont_net_target_slot = r.U32();
  tmpl.cont_net_slice_lsb = r.U32();
  tmpl.cont_net_width = r.U32();
  tmpl.loc = r.Loc();
  if (!r.ok) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated ProcessTemplate in IR cache"));
  }
  return tmpl;
}

Status WriteProcess(BinWriter& w, const ir::SimProcess& p) {
  w.U32(p.id.raw);
  w.U32(p.scope.raw);
  w.U32(p.template_id.raw);
  w.U8(static_cast<uint8_t>(p.kind));
  w.Bool(p.is_reactive);
  w.Bool(p.is_var_init);
  w.U32(static_cast<uint32_t>(p.sensitivity.size()));
  for (const auto& s : p.sensitivity) {
    SVPP_RETURN_IF_ERROR(WriteSensitivity(w, s));
  }
  w.U32(static_cast<uint32_t>(p.locals.size()));
  for (const auto& lm : p.locals) {
    WriteLocalMeta(w, lm);
  }
  SVPP_RETURN_IF_ERROR(WriteStmt(w, p.body.get()));
  SVPP_RETURN_IF_ERROR(WriteExpr(w, p.cont_rhs.get()));
  w.Bool(p.cont_net_target.has_value());
  if (const auto& nt = p.cont_net_target; nt.has_value()) {
    w.U32(nt->net.raw);
    w.U32(nt->driver.raw);
    w.U32(nt->slice_lsb);
    w.U32(nt->width);
  }
  SVPP_RETURN_IF_ERROR(WriteGateSpec(w, p.gate_spec));
  w.U32(static_cast<uint32_t>(p.read_signals.size()));
  for (SignalId sid : p.read_signals) {
    w.U32(sid.raw);
  }
  w.U32(static_cast<uint32_t>(p.read_arrays.size()));
  for (ArrayId aid : p.read_arrays) {
    w.U32(aid.raw);
  }
  w.U32(static_cast<uint32_t>(p.write_signals.size()));
  for (SignalId sid : p.write_signals) {
    w.U32(sid.raw);
  }
  w.Loc(p.loc);
  return OkStatus();
}

Result<ir::SimProcess> ReadProcess(BinReader& r) {
  ir::SimProcess p;
  p.id = ProcessId(r.U32());
  p.scope = ScopeId(r.U32());
  p.template_id = ir::TemplateId(r.U32());
  p.kind = ReadEnum<ir::SimProcessKind, ir::SimProcessKind::kGatePrimitive>(r);
  p.is_reactive = r.Bool();
  p.is_var_init = r.Bool();
  SVPP_ASSIGN_OR_RETURN(const uint32_t ns,
                        ReadCount(r, kMaxCacheElements, "invalid sensitivity count"));
  p.sensitivity.reserve(ns);
  for (uint32_t j = 0; j < ns && r.ok; ++j) {
    SVPP_ASSIGN_OR_RETURN(auto s, ReadSensitivity(r));
    p.sensitivity.push_back(std::move(s));
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t nl,
                        ReadCount(r, kMaxCacheElements, "invalid process locals count"));
  p.locals.reserve(nl);
  for (uint32_t j = 0; j < nl && r.ok; ++j) {
    SVPP_ASSIGN_OR_RETURN(auto lm, ReadLocalMeta(r));
    p.locals.push_back(std::move(lm));
  }
  SVPP_ASSIGN_OR_RETURN(p.body, ReadStmt(r));
  SVPP_ASSIGN_OR_RETURN(p.cont_rhs, ReadExpr(r));
  if (r.Bool()) {
    ir::NetDriverTarget nt;
    nt.net = NetId(r.U32());
    nt.driver = DriverId(r.U32());
    nt.slice_lsb = r.U32();
    nt.width = r.U32();
    p.cont_net_target = nt;
  }
  SVPP_ASSIGN_OR_RETURN(p.gate_spec, ReadGateSpec(r));
  SVPP_ASSIGN_OR_RETURN(const uint32_t nrs,
                        ReadCount(r, kMaxCacheElements, "invalid read_signals count"));
  p.read_signals.reserve(nrs);
  for (uint32_t j = 0; j < nrs && r.ok; ++j) {
    p.read_signals.emplace_back(r.U32());
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t nra,
                        ReadCount(r, kMaxCacheElements, "invalid read_arrays count"));
  p.read_arrays.reserve(nra);
  for (uint32_t j = 0; j < nra && r.ok; ++j) {
    p.read_arrays.emplace_back(r.U32());
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t nws,
                        ReadCount(r, kMaxCacheElements, "invalid write_signals count"));
  p.write_signals.reserve(nws);
  for (uint32_t j = 0; j < nws && r.ok; ++j) {
    p.write_signals.emplace_back(r.U32());
  }
  p.loc = r.Loc();
  if (!r.ok) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated SimProcess in IR cache"));
  }
  return p;
}

}  // namespace svpp::sim::ir_cache_detail
