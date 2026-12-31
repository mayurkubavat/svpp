// =============================================================================
// kernel_sample_clock_init.cpp — Statement / SVA Scan & SVA Runtime Init
// =============================================================================

/// @file kernel_sample_clock_init.cpp
/// @brief Exhaustive IR statement / SVA property-sequence visitors, transitive
///        subprogram array-read precomputation, and `InitProgramAndSvaRuntime`.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <variant>
#include <vector>

#include "kernel_sample_clock_scan.hpp"

namespace svpp::sim {

using namespace detail;

namespace {

template <typename>
inline constexpr bool kAlwaysFalse = false;

void ScanStmtSampleClocks(const ir::IrStmt* stmt, SampleClockScanCtx& ctx, SignalId cur_clk,
                          ir::IrEdge cur_edge, bool hist_mode = false, size_t hist_off = 0u,
                          bool sampled_mode = false) {
  if (stmt == nullptr) {
    return;
  }
  const SampleClockScanState base_st{.clk = cur_clk,
                                     .edge = cur_edge,
                                     .sampled = sampled_mode || hist_mode,
                                     .hist = hist_mode,
                                     .hist_off = hist_off};
  auto se = [&](const auto& e) { ScanExprSampleClocks(e.get(), ctx, base_st); };
  auto ss = [&](const ir::IrStmtPtr& s) {
    ScanStmtSampleClocks(s.get(), ctx, cur_clk, cur_edge, hist_mode, hist_off, sampled_mode);
  };
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          for (const ir::IrStmtPtr& s : node.stmts) {
            ss(s);
          }
        } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
          ScanLvalSampleClocks(&node.lhs, ctx, base_st);
          se(node.rhs);
          if (node.intra != nullptr) {
            se(node.intra->delay);
            se(node.intra->cycle_delay);
          }
        } else if constexpr (std::is_same_v<T, ir::ForceReleaseIrStmt>) {
          if (node.slice.has_value()) {
            ScanBitSliceSampleClocks(&*node.slice, ctx, base_st);
          }
          se(node.rhs);
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          se(node.cond);
          ss(node.then_branch);
          ss(node.else_branch);
        } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          se(node.selector);
          for (const ir::CaseIrItem& it : node.items) {
            for (const ir::IrExprPtr& e : it.patterns) {
              se(e);
            }
            ss(it.body);
          }
        } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
          for (const ir::IrStmtPtr& s : node.init) {
            ss(s);
          }
          se(node.cond);
          for (const ir::IrStmtPtr& s : node.step) {
            ss(s);
          }
          ss(node.body);
        } else if constexpr (std::is_same_v<T, ir::WhileIrStmt> ||
                             std::is_same_v<T, ir::WaitCondIrStmt>) {
          se(node.cond);
          ss(node.body);
        } else if constexpr (std::is_same_v<T, ir::RepeatIrStmt>) {
          se(node.count);
          ss(node.body);
        } else if constexpr (std::is_same_v<T, ir::DelayIrStmt>) {
          se(node.delay);
          ss(node.body);
        } else if constexpr (std::is_same_v<T, ir::CycleDelayIrStmt>) {
          se(node.cycles);
          ss(node.body);
        } else if constexpr (std::is_same_v<T, ir::ForeverIrStmt> ||
                             std::is_same_v<T, ir::WaitEventHandleIrStmt>) {
          ss(node.body);
        } else if constexpr (std::is_same_v<T, ir::EventWaitIrStmt>) {
          SignalId next_clk = cur_clk;
          ir::IrEdge next_edge = cur_edge;
          for (const ir::Sensitivity& ev : node.events) {
            const SignalId esig = ir::ResolveTemplateSignal(ev.signal, ctx.active_sig_map);
            if (ev.edge == ir::IrEdge::kPosedge || ev.edge == ir::IrEdge::kNegedge ||
                ev.edge == ir::IrEdge::kEdge) {
              RecordCandidateClock(ctx, esig, ev.edge);
              next_clk = esig;
              next_edge = ev.edge;
            }
            se(ev.iff_expr);
          }
          for (const ir::DynamicSensitivity& dev : node.dynamic_events) {
            se(dev.target_expr);
            se(dev.iff_expr);
          }
          ScanStmtSampleClocks(node.body.get(), ctx, next_clk, next_edge, hist_mode, hist_off,
                               sampled_mode);
        } else if constexpr (std::is_same_v<T, ir::DisplayIrStmt> ||
                             std::is_same_v<T, ir::TimeSysTaskIrStmt>) {
          for (const ir::IrExprPtr& a : node.args) {
            se(a);
          }
        } else if constexpr (std::is_same_v<T, ir::ReadMemIrStmt>) {
          se(node.filename_expr);
          se(node.start_expr);
          se(node.finish_expr);
        } else if constexpr (std::is_same_v<T, ir::FinishIrStmt>) {
          se(node.diag_level);
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::AssertIrStmt>>) {
          if (node != nullptr) {
            if (node->defer_kind != ir::AssertDeferKind::kImmediate && !ctx.probe_array_mode) {
              ctx.needs_preponed_signals = true;
            }
            se(node->cond);
            ss(node->pass_stmt);
            ss(node->fail_stmt);
          }
        } else if constexpr (std::is_same_v<T, ir::AssertControlIrStmt>) {
          se(node.control_type);
          se(node.assertion_type);
          se(node.directive_type);
          se(node.levels);
        } else if constexpr (std::is_same_v<T, ir::ExpectIrStmt>) {
          if (!ctx.probe_array_mode) {
            ctx.needs_preponed_signals = true;
          }
          ss(node.pass_stmt);
          ss(node.fail_stmt);
        } else if constexpr (std::is_same_v<T, ir::TaskCallIrStmt>) {
          if (ctx.probe_array_mode && ctx.probe_callees != nullptr) {
            ctx.probe_callees->push_back(node.subprogram_id);
          } else if (!ctx.probe_array_mode) {
            if (sampled_mode) {
              ScanSubprogramPreponedBody(node.subprogram_id, ctx, base_st);
            }
            if (hist_mode) {
              ScanSubprogramHistoryBody(node.subprogram_id, ctx, base_st);
            }
          }
          for (const ir::IrExprPtr& a : node.args) {
            se(a);
          }
          ScanOptLvalsSampleClocks(node.arg_lvals, ctx, base_st);
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::HvlMethodCallIrStmt>>) {
          if (node != nullptr) {
            if (ctx.probe_array_mode) {
              ctx.probe_saw_dynamic_call = true;
            } else {
              const bool may_arr =
                  ctx.has_arrays && (ctx.array_reading_vtable_methods.contains(node->method) ||
                                     ctx.any_scope_sub_reads_array);
              if (sampled_mode) {
                ctx.preponed_all_signals = true;
                ctx.preponed_all_arrays = ctx.preponed_all_arrays || may_arr;
              }
              if (hist_mode) {
                ctx.needs_full_history_signals = true;
                ctx.needs_full_history_arrays = ctx.needs_full_history_arrays || may_arr;
              }
            }
            se(node->receiver);
            if (node->receiver_lval.has_value()) {
              ScanLvalSampleClocks(&*node->receiver_lval, ctx, base_st);
            }
            for (const ir::IrExprPtr& a : node->args) {
              se(a);
            }
            ScanOptLvalsSampleClocks(node->arg_lvals, ctx, base_st);
          }
        } else if constexpr (std::is_same_v<T, ir::ReturnIrStmt>) {
          se(node.value);
        } else if constexpr (std::is_same_v<T, ir::ForkIrStmt>) {
          for (const ir::IrStmtPtr& b : node.branches) {
            ss(b);
          }
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::CastIrStmt>>) {
          if (node != nullptr) {
            ScanLvalSampleClocks(&node->dest, ctx, base_st);
            se(node->src);
          }
        } else if constexpr (std::is_same_v<T, ir::FileIoIrStmt>) {
          se(node.fd_expr);
          for (const ir::IrExprPtr& a : node.args) {
            se(a);
          }
          ScanOptLvalsSampleClocks(node.arg_lvals, ctx, base_st);
        } else if constexpr (std::is_same_v<T, ir::TriggerEventIrStmt>) {
          se(node.event_expr);
          se(node.delay);
        } else if constexpr (std::is_same_v<T, ir::WaitOrderIrStmt>) {
          for (const ir::IrExprPtr& ev : node.events) {
            se(ev);
          }
          ss(node.pass_stmt);
          ss(node.fail_stmt);
        } else if constexpr (std::is_same_v<T, ir::RandomizeIrStmt>) {
          if (node.expr != nullptr) {
            ScanRandomizePayloadSampleClocks(*node.expr, ctx, base_st);
          }
        } else if constexpr (std::is_same_v<T, ir::CrvModeIrStmt>) {
          se(node.obj_expr);
          se(node.value_expr);
        } else if constexpr (std::is_same_v<T, ir::CovDbIrStmt>) {
          se(node.path_expr);
        } else if constexpr (std::is_same_v<T, ir::ArrayMethodIrStmt>) {
          if (ctx.probe_array_mode && ctx.has_arrays &&
              (node.fixed_array.IsValid() || node.collection_kind == ir::HvlKind::kFixedArrayRef)) {
            ctx.probe_saw_array = true;
          } else if (!ctx.probe_array_mode && (sampled_mode || hist_mode)) {
            if (node.fixed_array.IsValid()) {
              if (sampled_mode) ctx.preponed_arr_set.insert(node.fixed_array.raw);
              if (hist_mode) ctx.history_arr_set.insert(node.fixed_array.raw);
            } else if (node.collection_kind == ir::HvlKind::kFixedArrayRef && ctx.has_arrays) {
              if (sampled_mode) ctx.preponed_all_arrays = true;
              if (hist_mode) ctx.needs_full_history_arrays = true;
            }
          }
          se(node.collection_expr);
          se(node.with_expr);
        } else if constexpr (std::is_same_v<T, ir::DumpControlIrStmt>) {
          se(node.path_or_stream_expr);
          se(node.level_or_limit_or_id_expr);
          se(node.label_or_status_expr);
        } else if constexpr (std::is_same_v<T, ir::HdlXmrOpIrStmt>) {
          if (!ctx.probe_array_mode) {
            if (sampled_mode) {
              ctx.preponed_all_signals = true;
              ctx.preponed_all_arrays = ctx.preponed_all_arrays || ctx.has_arrays;
            }
            if (hist_mode) {
              ctx.needs_full_history_signals = true;
              ctx.needs_full_history_arrays = ctx.needs_full_history_arrays || ctx.has_arrays;
            }
          }
          se(node.arg0);
          se(node.arg1);
        } else if constexpr (std::is_same_v<T, ir::NopStmt> || std::is_same_v<T, ir::BreakIrStmt> ||
                             std::is_same_v<T, ir::ContinueIrStmt> ||
                             std::is_same_v<T, ir::WaitForkIrStmt> ||
                             std::is_same_v<T, ir::DisableForkIrStmt> ||
                             std::is_same_v<T, ir::DisableBlockIrStmt>) {
          // Leaf statement.
        } else {
          static_assert(kAlwaysFalse<T>, "Unhandled IrStmt node in ScanStmtSampleClocks");
        }
      },
      stmt->node);
}

void ScanSvaSeqSampleClocks(const ir::SvaSeqNode* seq, SampleClockScanCtx& ctx, SignalId cur_clk,
                            ir::IrEdge cur_edge) {
  if (seq == nullptr) {
    return;
  }
  if (seq->kind == ir::SvaSeqNode::Kind::kClocked && seq->clock.sig.IsValid()) {
    cur_clk = seq->clock.sig;
    cur_edge = seq->clock.edge;
  }
  const SampleClockScanState sampled_st{.clk = cur_clk, .edge = cur_edge, .sampled = true};
  ScanExprSampleClocks(seq->expr.get(), ctx, sampled_st);
  for (const ir::SvaLocalAssignIr& mi : seq->match_items) {
    ScanExprSampleClocks(mi.rhs.get(), ctx, sampled_st);
    ScanStmtSampleClocks(mi.call_stmt.get(), ctx, cur_clk, cur_edge);
  }
  ScanSvaSeqSampleClocks(seq->lhs.get(), ctx, cur_clk, cur_edge);
  ScanSvaSeqSampleClocks(seq->rhs.get(), ctx, cur_clk, cur_edge);
}

void ScanSvaPropSampleClocks(const ir::SvaPropNode* prop, SampleClockScanCtx& ctx, SignalId cur_clk,
                             ir::IrEdge cur_edge) {
  if (prop == nullptr) {
    return;
  }
  if (prop->kind == ir::SvaPropNode::Kind::kClocked && prop->clock.sig.IsValid()) {
    cur_clk = prop->clock.sig;
    cur_edge = prop->clock.edge;
  }
  ScanSvaSeqSampleClocks(prop->seq.get(), ctx, cur_clk, cur_edge);
  ScanExprSampleClocks(prop->cond.get(), ctx,
                       SampleClockScanState{.clk = cur_clk, .edge = cur_edge, .sampled = true});
  ScanSvaPropSampleClocks(prop->lhs.get(), ctx, cur_clk, cur_edge);
  ScanSvaPropSampleClocks(prop->rhs.get(), ctx, cur_clk, cur_edge);
}

void ScanSensitivityList(const std::vector<ir::Sensitivity>& events, SampleClockScanCtx& ctx,
                         SignalId& cur_clk, ir::IrEdge& cur_edge) {
  for (const ir::Sensitivity& ev : events) {
    if (ev.edge == ir::IrEdge::kPosedge || ev.edge == ir::IrEdge::kNegedge ||
        ev.edge == ir::IrEdge::kEdge) {
      RecordCandidateClock(ctx, ev.signal, ev.edge);
      cur_clk = ev.signal;
      cur_edge = ev.edge;
    }
    ScanExprSampleClocks(ev.iff_expr.get(), ctx,
                         SampleClockScanState{.clk = cur_clk, .edge = cur_edge});
  }
}

void PrecomputeSubprogramArrayReads(const ir::SimDesign& design, SampleClockScanCtx& ctx) {
  for (const ir::SimClassDef& cdef : design.classes) {
    for (const auto& [mname, sid] : cdef.vtable) {
      (void)sid;
      ctx.vtable_method_names.insert(mname);
    }
  }
  if (!ctx.has_arrays || design.subprograms.empty()) {
    return;
  }
  const size_t nsubs = design.subprograms.size();
  ctx.sub_reads_array.assign(nsubs, false);
  std::vector<std::vector<uint32_t>> callees(nsubs);
  std::vector<bool> has_dyn(nsubs, false);
  ctx.probe_array_mode = true;
  for (size_t i = 0; i < nsubs; ++i) {
    if (design.subprograms[i].is_dpi_import) {
      ctx.sub_reads_array[i] = true;
      continue;
    }
    ctx.cur_sub = &design.subprograms[i];
    ctx.probe_saw_array = false;
    ctx.probe_saw_dynamic_call = false;
    ctx.probe_callees = &callees[i];
    for (const ir::IrStmtPtr& st : design.subprograms[i].body) {
      ScanStmtSampleClocks(st.get(), ctx, SignalId::Invalid(), ir::IrEdge::kPosedge);
    }
    ctx.sub_reads_array[i] = ctx.probe_saw_array;
    has_dyn[i] = ctx.probe_saw_dynamic_call;
  }
  ctx.cur_sub = nullptr;
  ctx.probe_callees = nullptr;
  ctx.probe_array_mode = false;
  const bool any_arr = std::ranges::any_of(ctx.sub_reads_array, [](bool b) { return b; });
  for (bool changed = true; changed;) {
    changed = false;
    for (size_t i = 0; i < nsubs; ++i) {
      if (ctx.sub_reads_array[i]) {
        continue;
      }
      if ((has_dyn[i] && any_arr) || std::ranges::any_of(callees[i], [&](uint32_t c) {
            return c < nsubs && ctx.sub_reads_array[c];
          })) {
        ctx.sub_reads_array[i] = true;
        changed = true;
      }
    }
  }
  for (const ir::SimClassDef& cdef : design.classes) {
    for (const auto& [mname, sid] : cdef.vtable) {
      if (sid < nsubs && ctx.sub_reads_array[sid]) {
        ctx.array_reading_vtable_methods.insert(mname);
      }
    }
  }
  for (const ir::SimScope& sc : design.scopes) {
    for (const auto& [sname, sid] : sc.subprograms) {
      (void)sname;
      if (sid < nsubs && ctx.sub_reads_array[sid]) {
        ctx.any_scope_sub_reads_array = true;
        break;
      }
    }
  }
}

}  // namespace

namespace detail {

void ScanSubprogramHistoryBody(uint32_t sub_id, SampleClockScanCtx& ctx, SampleClockScanState st) {
  if (sub_id >= ctx.design.subprograms.size()) {
    ctx.needs_full_history_signals = true;
    ctx.needs_full_history_arrays = ctx.needs_full_history_arrays || ctx.has_arrays;
    return;
  }
  const ir::SimSubprogram& sub = ctx.design.subprograms[sub_id];
  if (sub.is_dpi_import) {
    ctx.needs_full_history_signals = true;
    ctx.needs_full_history_arrays = ctx.needs_full_history_arrays || ctx.has_arrays;
    return;
  }
  if (ctx.in_progress_hist_subs.contains(sub_id)) {
    return;
  }
  const uint64_t clk_key = st.clk.IsValid() ? MakeSampleClockKeyScan(st.clk, st.edge) : UINT64_MAX;
  const std::pair<uint32_t, uint64_t> memo_key{sub_id, clk_key};
  if (const auto mit = ctx.hist_sub_max_off.find(memo_key);
      mit != ctx.hist_sub_max_off.end() && st.hist_off <= mit->second) {
    return;
  }
  ctx.hist_sub_max_off[memo_key] = st.hist_off;
  ctx.in_progress_hist_subs.insert(sub_id);
  const ir::SimSubprogram* prev_sub = ctx.cur_sub;
  ctx.cur_sub = &sub;
  for (const ir::IrStmtPtr& body_stmt : sub.body) {
    ScanStmtSampleClocks(body_stmt.get(), ctx, st.clk, st.edge, /*hist_mode=*/true, st.hist_off);
  }
  ctx.cur_sub = prev_sub;
  ctx.in_progress_hist_subs.erase(sub_id);
}

void ScanSubprogramPreponedBody(uint32_t sub_id, SampleClockScanCtx& ctx, SampleClockScanState st) {
  if (sub_id >= ctx.design.subprograms.size()) {
    ctx.preponed_all_signals = true;
    ctx.preponed_all_arrays = ctx.preponed_all_arrays || ctx.has_arrays;
    return;
  }
  const ir::SimSubprogram& sub = ctx.design.subprograms[sub_id];
  if (sub.is_dpi_import) {
    ctx.preponed_all_signals = true;
    ctx.preponed_all_arrays = ctx.preponed_all_arrays || ctx.has_arrays;
    return;
  }
  if (!ctx.visited_preponed_subs.insert(sub_id).second) {
    return;
  }
  const ir::SimSubprogram* prev_sub = ctx.cur_sub;
  ctx.cur_sub = &sub;
  for (const ir::IrStmtPtr& body_stmt : sub.body) {
    ScanStmtSampleClocks(body_stmt.get(), ctx, st.clk, st.edge, /*hist_mode=*/false, 0u,
                         /*sampled_mode=*/true);
  }
  ctx.cur_sub = prev_sub;
}

}  // namespace detail

void Kernel::Impl::InitProgramAndSvaRuntime(const ir::SimDesign& design) {
  program_scope_exited.assign(design.scopes.size(), false);
  all_program_scopes.clear();
  for (const ir::SimScope& sc : design.scopes) {
    if (sc.is_program) {
      all_program_scopes.push_back(sc.id);
    }
  }
  for (size_t i = 0; i < design.processes.size() && i < procs.size(); ++i) {
    const ir::SimProcess& proc = design.processes[i];
    procs[i].is_reactive = proc.is_reactive;
    if (proc.scope.IsValid() && proc.scope.Index() < design.scopes.size() &&
        design.scopes[proc.scope.Index()].is_program) {
      procs[i].program_scope = proc.scope;
    }
  }

  sva_by_async_abort.assign(design.signals.size(), {});
  sva_by_async_abort_array.assign(design.arrays.size(), {});
  string_signal_ids_.clear();
  for (uint32_t si = 0u; si < design.signals.size(); ++si) {
    if (design.signals[si].hvl_kind == ir::HvlKind::kString) {
      string_signal_ids_.push_back(si);
    }
  }
  tracked_sample_clocks.assign(design.signals.size(), {});
  clock_history_depth_.clear();
  sva_history_signals_.clear();
  sva_history_arrays_.clear();
  sva_initial_snapshot.reset();
  sva_read_overlay_ = nullptr;
  sva_history_shift_ = 0u;
  needs_sampled_history_ = false;
  sva_history_needs_full_signals_ = false;
  sva_history_needs_full_arrays_ = false;
  gated_past_sites.clear();
  gated_past_by_clock.clear();
  gated_past_by_node.clear();
  SampleClockScanCtx scan_ctx{
      .design = design,
      .table = tracked_sample_clocks,
      .clock_history_depth = clock_history_depth_,
      .gated_sites = gated_past_sites,
      .gated_by_clock = gated_past_by_clock,
      .gated_by_node = gated_past_by_node,
      .has_arrays = !design.arrays.empty(),
      .needs_preponed_signals = !design.assertions.empty() || !design.clockings.empty(),
      .needs_preponed_arrays = false,
  };
  PrecomputeSubprogramArrayReads(design, scan_ctx);

  for (uint32_t i = 0; i < design.assertions.size(); ++i) {
    const ir::SimConcurrentAssert& a = design.assertions[i];
    RecordCandidateClock(scan_ctx, a.clock_sig, a.clock_edge);
    for (const ir::SvaClockEvent& ec : a.extra_clocks) {
      RecordCandidateClock(scan_ctx, ec.sig, ec.edge);
    }
    const SampleClockScanState ast{.clk = a.clock_sig, .edge = a.clock_edge, .sampled = true};
    ScanExprSampleClocks(a.disable_iff.get(), scan_ctx,
                         SampleClockScanState{.clk = a.clock_sig, .edge = a.clock_edge, .sampled = false});
    for (const ir::SimSvaSeqStep& stp : a.antecedent) {
      ScanExprSampleClocks(stp.expr.get(), scan_ctx, ast);
    }
    for (const ir::SimSvaSeqStep& stp : a.consequent) {
      ScanExprSampleClocks(stp.expr.get(), scan_ctx, ast);
    }
    ScanSvaPropSampleClocks(a.root_prop.get(), scan_ctx, a.clock_sig, a.clock_edge);
    ScanSvaSeqSampleClocks(a.event_sequence.get(), scan_ctx, a.clock_sig, a.clock_edge);
    ScanStmtSampleClocks(a.pass_stmt.get(), scan_ctx, a.clock_sig, a.clock_edge);
    ScanStmtSampleClocks(a.fail_stmt.get(), scan_ctx, a.clock_sig, a.clock_edge);
    auto reg_abort = [&](SignalId s) {
      if (s.IsValid() && s.Index() < sva_by_async_abort.size()) {
        auto& vec = sva_by_async_abort[s.Index()];
        if (vec.empty() || vec.back() != i) {
          vec.push_back(i);
        }
      }
    };
    for (SignalId s : a.disable_signals) {
      reg_abort(s);
    }
    for (SignalId s : a.async_abort_signals) {
      reg_abort(s);
    }
    auto reg_abort_arr = [&](ArrayId aid) {
      if (aid.IsValid() && aid.Index() < sva_by_async_abort_array.size()) {
        auto& vec = sva_by_async_abort_array[aid.Index()];
        if (vec.empty() || vec.back() != i) {
          vec.push_back(i);
        }
      }
    };
    auto walk_abort_expr_arrs = [&](auto&& self, const ir::IrExpr* e) -> void {
      if (e == nullptr) {
        return;
      }
      std::visit(
          [&](const auto& nd) {
            using T = std::decay_t<decltype(nd)>;
            if constexpr (std::is_same_v<T, ir::ArrayReadExpr>) {
              reg_abort_arr(nd.array);
              for (const auto& ix : nd.indices) {
                self(self, ix.get());
              }
            } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
              self(self, nd.operand.get());
            } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
              self(self, nd.lhs.get());
              self(self, nd.rhs.get());
            } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
              self(self, nd.cond.get());
              self(self, nd.then_expr.get());
              self(self, nd.else_expr.get());
            } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
              self(self, nd.base.get());
              self(self, nd.lsb_expr.get());
            } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
              self(self, nd.operand.get());
            } else if constexpr (std::is_same_v<T, ir::ConcatIrExpr> ||
                                 std::is_same_v<T, ir::ReplicateIrExpr>) {
              for (const auto& p : nd.parts) {
                self(self, p.get());
              }
            } else if constexpr (std::is_same_v<T, ir::SysFuncIrExpr> ||
                                 std::is_same_v<T, ir::FuncCallIrExpr>) {
              for (const auto& arg : nd.args) {
                self(self, arg.get());
              }
            } else if constexpr (std::is_same_v<T, ir::InsideIrExpr>) {
              self(self, nd.value.get());
              for (const auto& rg : nd.ranges) {
                self(self, rg.low.get());
                self(self, rg.high.get());
              }
            }
          },
          e->node);
    };
    auto walk_abort_prop_arrs = [&](auto&& self, const ir::SvaPropNode* pn) -> void {
      if (pn == nullptr) {
        return;
      }
      if (pn->kind == ir::SvaPropNode::Kind::kAcceptOn ||
          pn->kind == ir::SvaPropNode::Kind::kRejectOn) {
        walk_abort_expr_arrs(walk_abort_expr_arrs, pn->cond.get());
      }
      self(self, pn->lhs.get());
      self(self, pn->rhs.get());
    };
    walk_abort_expr_arrs(walk_abort_expr_arrs, a.disable_iff.get());
    walk_abort_prop_arrs(walk_abort_prop_arrs, a.root_prop.get());
  }

  for (const ir::SimClockingBlock& cb : design.clockings) {
    RecordCandidateClock(scan_ctx, cb.clock_sig, cb.clock_edge);
    for (const auto& [sname, csig] : cb.signals) { (void)sname; RecordPreponedSignal(scan_ctx, csig); }
    for (const auto& [aname, aid] : cb.arrays) {
      (void)aname;
      if (aid.IsValid() && aid.Index() < design.arrays.size()) {
        scan_ctx.needs_preponed_arrays = true;
        scan_ctx.preponed_arr_set.insert(aid.raw);
      }
    }
    if (cb.owner_scope.IsValid() && cb.owner_scope.Index() < design.scopes.size()) {
      for (ArrayId aid : design.scopes[cb.owner_scope.Index()].arrays) {
        if (!aid.IsValid() || aid.Index() >= design.arrays.size()) continue;
        const std::string& aname = design.arrays[aid.Index()].name;
        if (!cb.arrays.contains(aname) && (cb.input_skews.contains(aname) || cb.output_skews.contains(aname))) {
          scan_ctx.needs_preponed_arrays = true;
          scan_ctx.preponed_arr_set.insert(aid.raw);
        }
      }
    }
    ScanExprSampleClocks(cb.iff_expr.get(), scan_ctx, {cb.clock_sig, cb.clock_edge});
  }
  for (const ir::SimProcess& proc : design.processes) {
    scan_ctx.active_sig_map = design.ProcessSigTable(proc);
    scan_ctx.active_arr_map = design.ProcessArrTable(proc);
    SignalId proc_clk = SignalId::Invalid();
    ir::IrEdge proc_edge = ir::IrEdge::kPosedge;
    ScanSensitivityList(proc.sensitivity, scan_ctx, proc_clk, proc_edge);
    ScanStmtSampleClocks(design.ProcessBody(proc), scan_ctx, proc_clk, proc_edge);
    const SampleClockScanState pst{.clk = proc_clk, .edge = proc_edge};
    ScanExprSampleClocks(design.ProcessContRhs(proc), scan_ctx, pst);
    if (proc.gate_spec.has_value()) {
      const ir::GateEvalSpec& gs = *proc.gate_spec;
      ScanExprSampleClocks(gs.data_expr.get(), scan_ctx, pst);
      ScanExprSampleClocks(gs.ctrl_expr.get(), scan_ctx, pst);
      for (const ir::IrExprPtr& ex : gs.extra_inputs) {
        ScanExprSampleClocks(ex.get(), scan_ctx, pst);
      }
      if (gs.direct_target.has_value()) {
        ScanLvalSampleClocks(&*gs.direct_target, scan_ctx, pst);
      }
    }
  }
  scan_ctx.active_sig_map = {};
  scan_ctx.active_arr_map = {};
  for (const ir::SimSubprogram& sub : design.subprograms) {
    scan_ctx.cur_sub = &sub;
    for (const ir::IrStmtPtr& st : sub.body) {
      ScanStmtSampleClocks(st.get(), scan_ctx, SignalId::Invalid(), ir::IrEdge::kPosedge);
    }
    scan_ctx.cur_sub = nullptr;
  }
  for (const ir::SimCovergroup& cg : design.covergroups) {
    SignalId cg_clk = SignalId::Invalid();
    ir::IrEdge cg_edge = ir::IrEdge::kPosedge;
    ScanSensitivityList(cg.event_sensitivity, scan_ctx, cg_clk, cg_edge);
    const SampleClockScanState cst{.clk = cg_clk, .edge = cg_edge};
    for (const ir::SimCoverpointRuntime& cp : cg.runtime_coverpoints) {
      ScanExprSampleClocks(cp.expr.get(), scan_ctx, cst);
      ScanExprSampleClocks(cp.iff_expr.get(), scan_ctx, cst);
      for (const ir::IrExprPtr& biff : cp.bin_iff_exprs) {
        ScanExprSampleClocks(biff.get(), scan_ctx, cst);
      }
    }
    for (const ir::SimCrossRuntime& cr : cg.runtime_crosses) {
      ScanExprSampleClocks(cr.iff_expr.get(), scan_ctx, cst);
      for (const ir::IrExprPtr& biff : cr.bin_iff_exprs) {
        ScanExprSampleClocks(biff.get(), scan_ctx, cst);
      }
    }
  }
  if (scan_ctx.unclocked_history_depth > 0u) {
    for (const auto& [csig, cedge] : scan_ctx.candidate_clocks) {
      RecordClockHistoryDemand(scan_ctx, csig, cedge, scan_ctx.unclocked_history_depth);
    }
  }
  sva_history_signals_.reserve(scan_ctx.history_sig_set.size());
  for (uint32_t raw : scan_ctx.history_sig_set) {
    sva_history_signals_.push_back(SignalId(raw));
  }
  std::ranges::sort(sva_history_signals_, [](SignalId a, SignalId b) { return a.raw < b.raw; });
  sva_tracked_sig_to_slot_.clear();
  sva_tracked_sig_to_slot_.reserve(sva_history_signals_.size());
  for (size_t idx = 0; idx < sva_history_signals_.size(); ++idx) {
    sva_tracked_sig_to_slot_.emplace(sva_history_signals_[idx].raw, static_cast<uint32_t>(idx));
  }
  sva_history_arrays_.reserve(scan_ctx.history_arr_set.size());
  for (uint32_t raw : scan_ctx.history_arr_set) {
    sva_history_arrays_.push_back(ArrayId(raw));
  }
  std::ranges::sort(sva_history_arrays_, [](ArrayId a, ArrayId b) { return a.raw < b.raw; });
  sva_history_needs_full_signals_ = scan_ctx.needs_full_history_signals;
  sva_history_needs_full_arrays_ = scan_ctx.needs_full_history_arrays;
  needs_sampled_history_ = !clock_history_depth_.empty() || !gated_past_sites.empty() ||
                           scan_ctx.unclocked_history_depth > 0u;
  needs_preponed_signals = scan_ctx.needs_preponed_signals;
  needs_preponed_arrays = scan_ctx.needs_preponed_arrays || scan_ctx.needs_full_history_arrays ||
                          !sva_history_arrays_.empty();
  needs_preponed_hvl_containers = scan_ctx.needs_preponed_hvl_containers;

  for (uint32_t raw : scan_ctx.history_sig_set) RecordPreponedSignal(scan_ctx, SignalId(raw));
  for (uint32_t raw : scan_ctx.history_arr_set) scan_ctx.preponed_arr_set.insert(raw);
  // Ensure GC-traced HVL handle signals stay synchronized when Preponed state is captured.
  if (needs_preponed_signals) {
    for (const ir::SimSignal& s : design.signals) {
      if (detail::IsGcTracedHvlKind(s.hvl_kind) || !s.embedded_handle_offsets.empty())
        RecordPreponedSignal(scan_ctx, s.id);
    }
  }
  preponed_all_signals_ = scan_ctx.preponed_all_signals || scan_ctx.needs_full_history_signals;
  preponed_all_arrays_ = scan_ctx.preponed_all_arrays || scan_ctx.needs_full_history_arrays ||
                         (needs_preponed_arrays && scan_ctx.preponed_arr_set.empty());
  preponed_needed_signals_.clear();
  preponed_needed_signals_.reserve(scan_ctx.preponed_sig_set.size());
  for (uint32_t raw : scan_ctx.preponed_sig_set) {
    if (raw < design.signals.size()) preponed_needed_signals_.push_back(SignalId(raw));
  }
  std::ranges::sort(preponed_needed_signals_, [](SignalId a, SignalId b) { return a.raw < b.raw; });
  preponed_needed_arrays_.clear();
  preponed_needed_arrays_.reserve(scan_ctx.preponed_arr_set.size());
  for (uint32_t raw : scan_ctx.preponed_arr_set) {
    if (raw < design.arrays.size()) preponed_needed_arrays_.push_back(ArrayId(raw));
  }
  std::ranges::sort(preponed_needed_arrays_, [](ArrayId a, ArrayId b) { return a.raw < b.raw; });
  BuildSvaFastMeta(design);
}

void Kernel::Impl::InitParallelUniqueWriterMask(const ir::SimDesign& design) {
  const size_t nsigs = design.signals.size();
  signal_unique_writer_flags_.assign(nsigs, 0u);
  if (nsigs == 0u) {
    return;
  }
  detail::UniqueWriterScan scan{.nsigs = nsigs, .disable_ff_global = !design.dpi_exports.empty()};
  std::vector<uint8_t> ff_cnt(nsigs, 0u), comb_cnt(nsigs, 0u), other_cnt(nsigs, 0u),
      sub_wr(nsigs, 0u);
  detail::UniqueWriteVec scratch;
  scratch.reserve(16u);
  for (const ir::SimSubprogram& sub : design.subprograms) {
    if (sub.is_dpi_import) {
      scan.disable_ff_global = true;
    }
    scratch.clear();
    for (const auto& st : sub.body) {
      scan.WalkStmt(st.get(), {}, scratch, true);
    }
    for (const auto& [k, v] : scratch) {
      if (v > 0u && k < nsigs) {
        sub_wr[k] = 1u;
        detail::UniqueWriterScan::AddSat(other_cnt[k], 2u);
      }
    }
  }
  for (const ir::SimConcurrentAssert& a : design.assertions) {
    scratch.clear();
    scan.WalkStmt(a.pass_stmt.get(), {}, scratch, true);
    scan.WalkStmt(a.fail_stmt.get(), {}, scratch, true);
    scan.WalkSvaSeq(a.event_sequence.get(), scratch);
    scan.WalkSvaProp(a.root_prop.get(), scratch);
    for (const auto& [k, v] : scratch) {
      if (v > 0u && k < nsigs) {
        detail::UniqueWriterScan::AddSat(other_cnt[k], 2u);
      }
    }
  }
  for (size_t i = 0u; i < design.processes.size(); ++i) {
    const bool is_ff = (i < plan.parallel_ff_eligible.size() && plan.parallel_ff_eligible[i]);
    const bool is_comb =
        (i < plan.parallel_comb_eligible.size() && plan.parallel_comb_eligible[i]) ||
        (i < plan.parallel_level_comb.size() && plan.parallel_level_comb[i]) ||
        (i < plan.parallel_eligible.size() && plan.parallel_eligible[i]);
    const ir::SimProcess& proc = design.processes[i];
    scratch.clear();
    scan.WalkProcess(design, proc, scratch);
    for (const auto& [k, v] : scratch) {
      if (is_ff) {
        detail::UniqueWriterScan::AddSat(ff_cnt[k], v);
      }
      if (is_comb) {
        detail::UniqueWriterScan::AddSat(comb_cnt[k], v);
      }
      if (!is_ff || is_comb) {
        detail::UniqueWriterScan::AddSat(other_cnt[k], v);
      }
    }
  }
  for (size_t i = 0u; i < nsigs; ++i) {
    const ir::SimSignal& m = design.signals[i];
    if (sub_wr[i] != 0u || m.net_kind != NetKind::kVar || m.backing_net.IsValid() ||
        m.is_user_nettype || m.hvl_kind != ir::HvlKind::kNone ||
        !m.embedded_handle_offsets.empty()) {
      continue;
    }
    const uint8_t ff_flag =
        (!scan.disable_ff_global && ff_cnt[i] == 1u && other_cnt[i] == 0u) ? kUniqueFfWriter : 0u;
    const uint8_t comb_flag = (comb_cnt[i] == 1u) ? kUniqueCombWriter : 0u;
    signal_unique_writer_flags_[i] = static_cast<uint8_t>(ff_flag | comb_flag);
  }
}

}  // namespace svpp::sim
