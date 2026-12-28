// =============================================================================
// svpp_sim/src/kernel_pure_stmt.cpp — Thread-Local Pure RTL Statement Evaluator
// =============================================================================

/// @file kernel_pure_stmt.cpp
/// @brief Side-effect-free RTL statement & process evaluator (`EvalPureStmt`,
///        `EvalPureProcessIntoLog`) staging writes, coverage hits, and branch
///        decisions into thread-local `SimWriteLog` buffers.

#include <fmt/format.h>

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "kernel_parallel_internal.hpp"

namespace svpp::sim::detail {

namespace {

std::string_view PureQualifierName(ir::IrBranchQualifier q) noexcept {
  switch (q) {
    case ir::IrBranchQualifier::kUnique:
      return "unique";
    case ir::IrBranchQualifier::kUnique0:
      return "unique0";
    case ir::IrBranchQualifier::kPriority:
      return "priority";
    case ir::IrBranchQualifier::kNone:
      return "";
  }
  return "";
}

void StagePureLvalueWrite(PureEvalCtx& ctx, const ir::IrLvalue& lv, const Logic4& rhs,
                          bool non_blocking) {
  std::visit(
      [&](const auto& target) {
        using T = std::decay_t<decltype(target)>;
        if constexpr (std::is_same_v<T, ir::SignalLval>) {
          const ir::SimSignal& meta = ctx.design.signals[target.signal.Index()];
          std::optional<int64_t> slice_lsb;
          uint32_t slice_w = 0;
          Logic4 write_rhs = rhs;
          if (target.slice.has_value()) {
            const ResolvedBitSlice r =
                ResolveBitSliceChain(*target.slice, meta.width,
                                     [&](const ir::IrExpr& e) { return EvalPureExpr(ctx, e); });
            if (r.unknown) {
              return;
            }
            const auto cl = ClipSliceWrite(r.lsb, r.width, r.clip_lo, r.clip_hi);
            if (!cl.has_value()) {
              return;
            }
            if (cl->src_bit_offset > 0u || cl->write_width < r.width) {
              write_rhs = ExtractSlice(rhs.Resize(r.width, false), cl->src_bit_offset,
                                       cl->write_width, false);
            }
            slice_lsb = static_cast<int64_t>(cl->dst_bit_offset);
            slice_w = cl->write_width;
          }
          if (non_blocking) {
            ctx.log.nba_sig_writes.push_back(SimWriteLog::NbaSigEntry{
                .proc = ctx.pid,
                .sig = target.signal,
                .slice_lsb = slice_lsb,
                .slice_width = slice_w,
                .value = std::move(write_rhs),
            });
          } else {
            Logic4 full_val;
            if (!slice_lsb.has_value()) {
              full_val = ResizeForPureAssign(write_rhs, meta.width, meta.is_signed);
            } else {
              const Logic4* prev_ov = ctx.FindOverlay(target.signal);
              Logic4 base =
                  prev_ov != nullptr
                      ? *prev_ov
                      : ctx.state.ReadDriven(target.signal).value_or(Logic4::AllX(meta.width));
              full_val = ApplySliceWrite(base, write_rhs, *slice_lsb, slice_w);
            }
            if (!meta.four_state) {
              full_val = full_val.ToTwoState();
            }
            ctx.PutOverlay(target.signal, full_val);
            ctx.log.direct_writes.push_back(SimWriteLog::DirectWrite{
                .proc = ctx.pid,
                .sig = target.signal,
                .slice_lsb = slice_lsb,
                .slice_width = slice_w,
                .value = std::move(write_rhs),
            });
          }
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::ArrayLval>>) {
          if (target == nullptr) {
            return;
          }
          const ir::ArrayLval& arr_lval = *target;
          const ir::SimArray& arr = ctx.design.arrays[arr_lval.array.Index()];
          const auto lin = EvalPureArrayIndex(ctx, arr, arr_lval.indices);
          if (!lin.has_value()) {
            return;
          }
          std::optional<int64_t> slice_lsb;
          uint32_t slice_w = 0;
          Logic4 write_rhs = rhs;
          if (arr_lval.slice.has_value()) {
            const ResolvedBitSlice r =
                ResolveBitSliceChain(*arr_lval.slice, arr.elem_width,
                                     [&](const ir::IrExpr& e) { return EvalPureExpr(ctx, e); });
            if (r.unknown) {
              return;
            }
            const auto cl = ClipSliceWrite(r.lsb, r.width, r.clip_lo, r.clip_hi);
            if (!cl.has_value()) {
              return;
            }
            if (cl->src_bit_offset > 0u || cl->write_width < r.width) {
              write_rhs = ExtractSlice(rhs.Resize(r.width, false), cl->src_bit_offset,
                                       cl->write_width, false);
            }
            slice_lsb = static_cast<int64_t>(cl->dst_bit_offset);
            slice_w = cl->write_width;
          }
          if (non_blocking) {
            ctx.log.nba_arr_writes.push_back(SimWriteLog::NbaArrEntry{
                .proc = ctx.pid,
                .arr = arr_lval.array,
                .linear_idx = *lin,
                .slice_lsb = slice_lsb,
                .slice_width = slice_w,
                .value = std::move(write_rhs),
            });
          } else {
            Logic4 full_val;
            if (!slice_lsb.has_value()) {
              full_val = ResizeForPureAssign(write_rhs, arr.elem_width, arr.elem_signed);
            } else {
              const Logic4* prev_ov = ctx.FindArrayOverlay(arr_lval.array, *lin);
              Logic4 base = prev_ov != nullptr ? *prev_ov
                                               : ctx.state.ReadArrayElem(arr_lval.array, *lin)
                                                     .value_or(Logic4::AllX(arr.elem_width));
              full_val = ApplySliceWrite(base, write_rhs, *slice_lsb, slice_w);
            }
            if (!arr.elem_four_state) {
              full_val = full_val.ToTwoState();
            }
            ctx.PutArrayOverlay(arr_lval.array, *lin, full_val);
            ctx.log.array_writes.push_back(SimWriteLog::ArrayWrite{
                .proc = ctx.pid,
                .arr = arr_lval.array,
                .linear_idx = *lin,
                .slice_lsb = slice_lsb,
                .slice_width = slice_w,
                .value = std::move(write_rhs),
            });
          }
        } else if constexpr (std::is_same_v<T, ir::LocalLval>) {
          if (ctx.locals == nullptr || target.slot >= ctx.locals->size()) {
            return;
          }
          if (!target.slice.has_value()) {
            Logic4 v = ResizeForPureAssign(rhs, target.width, target.is_signed);
            if (!target.four_state) {
              v = v.ToTwoState();
            }
            (*ctx.locals)[target.slot] = std::move(v);
          } else {
            const Logic4& cur = (*ctx.locals)[target.slot];
            const ResolvedBitSlice r =
                ResolveBitSliceChain(*target.slice, cur.Width(),
                                     [&](const ir::IrExpr& e) { return EvalPureExpr(ctx, e); });
            if (r.unknown) {
              return;
            }
            (*ctx.locals)[target.slot] =
                ApplySliceWrite(cur, rhs, r.lsb, r.width, r.clip_lo, r.clip_hi);
            if (!target.four_state) {
              (*ctx.locals)[target.slot] = (*ctx.locals)[target.slot].ToTwoState();
            }
          }
        } else if constexpr (std::is_same_v<T, ir::ConcatLval>) {
          const Logic4 sized = rhs.Resize(lv.width, false);
          uint32_t cursor = lv.width;
          for (const ir::IrLvalue& part : target.parts) {
            cursor -= part.width;
            const Logic4 slice = ExtractSlice(sized, cursor, part.width, part.is_signed);
            StagePureLvalueWrite(ctx, part, slice, non_blocking);
          }
        }
      },
      lv.target);
}

}  // namespace

void EvalPureStmt(PureEvalCtx& ctx, const ir::IrStmt& stmt) {
  if (ctx.log.worker_error.has_value() || ctx.func_returned || ctx.loop_broke ||
      ctx.loop_continued) {
    return;
  }
  if (ctx.record_cov && stmt.loc.IsKnown() && !std::holds_alternative<ir::NopStmt>(stmt.node) &&
      !std::holds_alternative<ir::BlockIrStmt>(stmt.node)) {
    const ScopeId sc = (ctx.pid.IsValid() && ctx.pid.Index() < ctx.design.processes.size())
                           ? ctx.design.processes[ctx.pid.Index()].scope
                           : ScopeId::Invalid();
    ctx.log.cov_line_hits.push_back(SimWriteLog::StagedCovLine{.scope = sc, .loc = stmt.loc});
  }
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::NopStmt>) {
          return;
        } else if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          for (const ir::IrStmtPtr& s : node.stmts) {
            if (s != nullptr) {
              EvalPureStmt(ctx, *s);
              if (ctx.log.worker_error.has_value() || ctx.func_returned || ctx.loop_broke ||
                  ctx.loop_continued) {
                return;
              }
            }
          }
        } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
          const Logic4 rhs = EvalPureExpr(ctx, *node.rhs, node.lhs.width);
          StagePureLvalueWrite(ctx, node.lhs, rhs, node.non_blocking);
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          const Logic4 c = EvalPureExpr(ctx, *node.cond);
          const bool taken = c.IsTrue();
          if (node.qualifier != ir::IrBranchQualifier::kNone && !ctx.in_pure_func) {
            const bool saved_cov = ctx.record_cov;
            const bool saved_branches = ctx.record_branches;
            ctx.record_cov = false;
            ctx.record_branches = false;
            uint32_t true_count = taken ? 1u : 0u;
            bool any_unknown = (!taken && !c.IsKnown());
            bool has_final_else = false;
            const ir::IrStmt* next_else = node.else_branch.get();
            while (next_else != nullptr) {
              if (const auto* next_if = std::get_if<ir::IfIrStmt>(&next_else->node);
                  next_if != nullptr) {
                const Logic4 cv = EvalPureExpr(ctx, *next_if->cond);
                if (cv.IsTrue()) {
                  ++true_count;
                } else if (!cv.IsKnown()) {
                  any_unknown = true;
                }
                next_else = next_if->else_branch.get();
              } else {
                has_final_else = true;
                break;
              }
            }
            ctx.record_cov = saved_cov;
            ctx.record_branches = saved_branches;
            const std::string_view qname = PureQualifierName(node.qualifier);
            if ((node.qualifier == ir::IrBranchQualifier::kUnique ||
                 node.qualifier == ir::IrBranchQualifier::kUnique0) &&
                true_count > 1u) {
              ctx.log.qualifier_warnings.push_back(SimWriteLog::StagedWarning{
                  .proc = ctx.pid,
                  .text = fmt::format(
                      "Warning: {} if overlap violation ({} conditions true) at line {} t={}\n",
                      qname, true_count, stmt.loc.line, ctx.now),
              });
            } else if ((node.qualifier == ir::IrBranchQualifier::kUnique ||
                        node.qualifier == ir::IrBranchQualifier::kPriority) &&
                       true_count == 0u && !has_final_else && !any_unknown) {
              ctx.log.qualifier_warnings.push_back(SimWriteLog::StagedWarning{
                  .proc = ctx.pid,
                  .text = fmt::format("Warning: {} if no-match violation at line {} t={}\n", qname,
                                      stmt.loc.line, ctx.now),
              });
            }
          }
          if (ctx.record_branches) {
            ctx.log.branch_decisions.push_back(SimWriteLog::StagedBranch{
                .proc = ctx.pid,
                .decision =
                    BranchDecision{
                        .time = ctx.now,
                        .delta = ctx.current_delta,
                        .process = ctx.pid,
                        .loc = stmt.loc,
                        .kind = "if",
                        .condition = node.cond_text,
                        .evaluated = c.FormatCompactSv(),
                        .taken = taken,
                        .arm_index = taken ? 0 : (node.else_branch != nullptr ? 1 : -1),
                    },
            });
          }
          if (ctx.record_cov) {
            ctx.log.cov_branch_hits.push_back(
                SimWriteLog::StagedCovBranch{.ir_node = &stmt, .arm_index = taken ? 0u : 1u});
            if (c.IsKnown() || taken) {
              StagePureConditionDecision(ctx, node.cond.get(), taken);
            }
          }
          if (taken) {
            if (node.then_branch != nullptr) {
              EvalPureStmt(ctx, *node.then_branch);
            }
          } else if (node.else_branch != nullptr) {
            EvalPureStmt(ctx, *node.else_branch);
          }
        } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          const PureTypeInfo sel_info = InferPureTypeInfo(ctx, *node.selector);
          uint32_t ctx_w = sel_info.width;
          bool all_signed = sel_info.is_signed;
          for (const ir::CaseIrItem& item : node.items) {
            if (item.is_default) {
              continue;
            }
            for (const ir::IrExprPtr& pat : item.patterns) {
              if (const auto* rp = std::get_if<ir::InsideIrExpr>(&pat->node);
                  rp != nullptr && rp->value == nullptr) {
                for (const ir::InsideIrRange& r : rp->ranges) {
                  if (r.is_tol_plus_minus || r.is_tol_plus_pct) {
                    continue;
                  }
                  if (r.low != nullptr) {
                    const PureTypeInfo li = InferPureTypeInfo(ctx, *r.low);
                    ctx_w = std::max(ctx_w, li.width);
                    all_signed = all_signed && li.is_signed;
                  }
                  if (r.high != nullptr) {
                    const PureTypeInfo hi = InferPureTypeInfo(ctx, *r.high);
                    ctx_w = std::max(ctx_w, hi.width);
                    all_signed = all_signed && hi.is_signed;
                  }
                }
                continue;
              }
              const PureTypeInfo pi = InferPureTypeInfo(ctx, *pat);
              ctx_w = std::max(ctx_w, pi.width);
              all_signed = all_signed && pi.is_signed;
            }
          }
          const Logic4 sel_raw = (node.kind == ir::IrCaseKind::kCaseInside)
                                     ? EvalPureExpr(ctx, *node.selector)
                                     : EvalPureExpr(ctx, *node.selector, ctx_w, all_signed);
          const Logic4 sel_cmp = sel_raw.Resize(std::max(ctx_w, sel_raw.Width()), all_signed);

          const bool check_qual =
              (node.qualifier != ir::IrBranchQualifier::kNone && !ctx.in_pure_func);
          bool has_match = false;
          const ir::IrStmt* chosen = nullptr;
          int32_t matched_arm = -1;
          int32_t matched_item_idx = -1;
          const ir::CaseIrItem* def_item = nullptr;
          int32_t def_item_idx = -1;
          int32_t arm_idx = 0;
          uint32_t match_count = 0;

          for (size_t ii = 0; ii < node.items.size() && (!has_match || check_qual); ++ii) {
            const ir::CaseIrItem& item = node.items[ii];
            if (item.is_default) {
              def_item = &item;
              def_item_idx = static_cast<int32_t>(ii);
              continue;
            }
            bool item_matched = false;
            for (const ir::IrExprPtr& pat : item.patterns) {
              bool eq = false;
              if (node.kind == ir::IrCaseKind::kCaseInside) {
                if (const auto* rp = std::get_if<ir::InsideIrExpr>(&pat->node);
                    rp != nullptr && rp->value == nullptr) {
                  for (const ir::InsideIrRange& r : rp->ranges) {
                    if (r.low == nullptr || r.high == nullptr) {
                      continue;
                    }
                    if (r.is_tol_plus_minus || r.is_tol_plus_pct) {
                      const Logic4 val = EvalPureExpr(ctx, *r.low);
                      const Logic4 tol = EvalPureExpr(ctx, *r.high);
                      if (EvalTolRangeLogic4(sel_raw, val, tol, r.is_tol_plus_pct).IsTrue()) {
                        eq = true;
                        break;
                      }
                      continue;
                    }
                    const Logic4 lo = EvalPureExpr(ctx, *r.low, ctx_w, all_signed);
                    const Logic4 hi = EvalPureExpr(ctx, *r.high, ctx_w, all_signed);
                    const uint32_t w = std::max({sel_cmp.Width(), lo.Width(), hi.Width()});
                    const Logic4 ge = EvalBinary(ir::IrBinaryOp::kGe, sel_cmp.Resize(w, all_signed),
                                                 lo.Resize(w, all_signed));
                    const Logic4 le = EvalBinary(ir::IrBinaryOp::kLe, sel_cmp.Resize(w, all_signed),
                                                 hi.Resize(w, all_signed));
                    if (EvalBinary(ir::IrBinaryOp::kLogAnd, ge, le).IsTrue()) {
                      eq = true;
                      break;
                    }
                  }
                } else {
                  Logic4 pv = EvalPureExpr(ctx, *pat, ctx_w, all_signed);
                  pv = pv.Resize(std::max(ctx_w, pv.Width()), all_signed);
                  eq = EvalWildEq(sel_cmp, pv, false).IsTrue();
                }
              } else {
                Logic4 pv = EvalPureExpr(ctx, *pat, ctx_w, all_signed);
                pv = pv.Resize(std::max(ctx_w, pv.Width()), all_signed);
                if (node.kind == ir::IrCaseKind::kCase) {
                  eq = EvalCaseEq(sel_cmp, pv, false).IsTrue();
                } else if (node.kind == ir::IrCaseKind::kCasez) {
                  eq = EvalCaseZEq(sel_cmp, pv).IsTrue();
                } else {
                  eq = EvalCaseXEq(sel_cmp, pv).IsTrue();
                }
              }
              if (eq) {
                item_matched = true;
                break;
              }
            }
            if (item_matched) {
              ++match_count;
              if (!has_match) {
                has_match = true;
                chosen = item.body.get();
                matched_arm = arm_idx;
                matched_item_idx = static_cast<int32_t>(ii);
              }
            }
            ++arm_idx;
          }
          if (check_qual && (sel_cmp.IsKnown() || ctx.xprop_mode == XPropMode::kOff)) {
            const std::string_view qname = PureQualifierName(node.qualifier);
            if ((node.qualifier == ir::IrBranchQualifier::kUnique ||
                 node.qualifier == ir::IrBranchQualifier::kUnique0) &&
                match_count > 1u) {
              ctx.log.qualifier_warnings.push_back(SimWriteLog::StagedWarning{
                  .proc = ctx.pid,
                  .text = fmt::format(
                      "Warning: {} case overlap violation ({} items matched) at line {} t={}\n",
                      qname, match_count, stmt.loc.line, ctx.now),
              });
            } else if ((node.qualifier == ir::IrBranchQualifier::kUnique ||
                        node.qualifier == ir::IrBranchQualifier::kPriority) &&
                       match_count == 0u && def_item == nullptr) {
              ctx.log.qualifier_warnings.push_back(SimWriteLog::StagedWarning{
                  .proc = ctx.pid,
                  .text = fmt::format("Warning: {} case no-match violation at line {} t={}\n",
                                      qname, stmt.loc.line, ctx.now),
              });
            }
          }
          if (!has_match && def_item != nullptr) {
            has_match = true;
            chosen = def_item->body.get();
            matched_arm = -1;
            matched_item_idx = def_item_idx;
          }
          if (ctx.record_cov && matched_item_idx >= 0) {
            ctx.log.cov_branch_hits.push_back(SimWriteLog::StagedCovBranch{
                .ir_node = &stmt, .arm_index = static_cast<uint32_t>(matched_item_idx)});
          }
          if (ctx.record_branches) {
            const char* ckind = "case";
            if (node.kind == ir::IrCaseKind::kCasex) {
              ckind = "casex";
            } else if (node.kind == ir::IrCaseKind::kCasez) {
              ckind = "casez";
            } else if (node.kind == ir::IrCaseKind::kCaseInside) {
              ckind = "case_inside";
            }
            ctx.log.branch_decisions.push_back(SimWriteLog::StagedBranch{
                .proc = ctx.pid,
                .decision =
                    BranchDecision{
                        .time = ctx.now,
                        .delta = ctx.current_delta,
                        .process = ctx.pid,
                        .loc = stmt.loc,
                        .kind = ckind,
                        .condition = node.selector_text,
                        .evaluated = sel_cmp.FormatCompactSv(),
                        .taken = has_match,
                        .arm_index = matched_arm,
                    },
            });
          }
          if (chosen != nullptr) {
            EvalPureStmt(ctx, *chosen);
          }
        } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
          for (const ir::IrStmtPtr& init : node.init) {
            if (init != nullptr) {
              EvalPureStmt(ctx, *init);
              if (ctx.log.worker_error.has_value() || ctx.func_returned || ctx.loop_broke ||
                  ctx.loop_continued) {
                return;
              }
            }
          }
          while (!ctx.log.worker_error.has_value() && !ctx.func_returned) {
            if (node.cond != nullptr) {
              const Logic4 fc = EvalPureExpr(ctx, *node.cond);
              const bool ftrue = fc.IsTrue();
              if (ctx.record_cov) {
                ctx.log.cov_branch_hits.push_back(
                    SimWriteLog::StagedCovBranch{.ir_node = &stmt, .arm_index = ftrue ? 0u : 1u});
                if (fc.IsKnown() || ftrue) {
                  StagePureConditionDecision(ctx, node.cond.get(), ftrue);
                }
              }
              if (!ftrue) {
                break;
              }
            } else if (ctx.record_cov) {
              ctx.log.cov_branch_hits.push_back(
                  SimWriteLog::StagedCovBranch{.ir_node = &stmt, .arm_index = 0u});
            }
            ++ctx.loop_iters;
            if (ctx.max_loop_iters > 0u && ctx.loop_iters > ctx.max_loop_iters) {
              ctx.log.worker_error = std::make_pair(
                  ctx.pid,
                  Error::Make(ErrorCode::kWatchdogTimeout,
                              fmt::format("loop iteration limit ({}) exceeded in parallel worker",
                                          ctx.max_loop_iters),
                              stmt.loc));
              return;
            }
            if (node.body != nullptr) {
              EvalPureStmt(ctx, *node.body);
            }
            if (ctx.log.worker_error.has_value() || ctx.func_returned) {
              return;
            }
            if (ctx.loop_broke) {
              ctx.loop_broke = false;
              break;
            }
            ctx.loop_continued = false;
            for (const ir::IrStmtPtr& st : node.step) {
              if (st != nullptr && !ctx.log.worker_error.has_value() && !ctx.func_returned) {
                EvalPureStmt(ctx, *st);
              }
            }
          }
        } else if constexpr (std::is_same_v<T, ir::ReturnIrStmt>) {
          if (node.value != nullptr && ctx.locals != nullptr &&
              ctx.return_slot < ctx.locals->size()) {
            Logic4 rv = EvalPureExpr(ctx, *node.value, ctx.return_width);
            rv = rv.Resize(ctx.return_width, ctx.return_signed);
            if (!ctx.return_4s) {
              rv = rv.ToTwoState();
            }
            (*ctx.locals)[ctx.return_slot] = std::move(rv);
          }
          ctx.func_returned = true;
        } else if constexpr (std::is_same_v<T, ir::BreakIrStmt>) {
          ctx.loop_broke = true;
        } else if constexpr (std::is_same_v<T, ir::ContinueIrStmt>) {
          ctx.loop_continued = true;
        }
      },
      stmt.node);
}

void EvalPureProcessIntoLog(PureEvalCtx& ctx, const ir::SimProcess& proc) {
  ctx.pid = proc.id;
  ctx.sig_overlay.clear();
  ctx.arr_overlay.clear();
  if (proc.kind == ir::SimProcessKind::kGatePrimitive && proc.gate_spec.has_value()) {
    const ir::GateEvalSpec& spec = *proc.gate_spec;
    Logic4 val = EvalPureGate(ctx, spec);
    if (spec.net_target.has_value()) {
      ctx.log.net_writes.push_back(SimWriteLog::NetDriverWrite{
          .proc = proc.id,
          .net = spec.net_target->net,
          .driver = spec.net_target->driver,
          .value = std::move(val),
      });
    } else if (spec.direct_target.has_value()) {
      StagePureLvalueWrite(ctx, *spec.direct_target, val, false);
    }
    return;
  }
  if (proc.kind == ir::SimProcessKind::kContinuousAssign) {
    if (ctx.record_cov && proc.loc.IsKnown()) {
      ctx.log.cov_line_hits.push_back(
          SimWriteLog::StagedCovLine{.scope = proc.scope, .loc = proc.loc});
    }
    if (proc.cont_net_target.has_value() && proc.cont_rhs != nullptr) {
      Logic4 rv = EvalPureExpr(ctx, *proc.cont_rhs, proc.cont_net_target->width);
      ctx.log.net_writes.push_back(SimWriteLog::NetDriverWrite{
          .proc = proc.id,
          .net = proc.cont_net_target->net,
          .driver = proc.cont_net_target->driver,
          .value = std::move(rv),
      });
    } else if (proc.body != nullptr) {
      EvalPureStmt(ctx, *proc.body);
    }
    return;
  }
  if (proc.kind == ir::SimProcessKind::kAlwaysComb && proc.body != nullptr) {
    EvalPureStmt(ctx, *proc.body);
    return;
  }
  if (proc.kind == ir::SimProcessKind::kAlways && proc.body != nullptr) {
    if (const auto* ew = std::get_if<ir::EventWaitIrStmt>(&proc.body->node);
        ew != nullptr && ew->body != nullptr) {
      EvalPureStmt(ctx, *ew->body);
    }
  }
}

}  // namespace svpp::sim::detail
