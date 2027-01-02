// =============================================================================
// svpp_sim/src/ir_native_codegen_template.cpp — Shared ProcessTemplate Native
// C++20 Codegen Analysis, Compact Slot Tables & Parameterized Function Emitter
// =============================================================================

/// @file ir_native_codegen_template.cpp
/// @brief Groups `ProcessTemplate`-backed processes into O(1) shared native
///        C++20 functions parameterized by `(StateView*, const uint32_t*)`.

#include <fmt/format.h>

#include <algorithm>
#include <cstdint>
#include <sstream>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

#include "ir_native_codegen_internal.hpp"

namespace svpp::sim::native_detail {

namespace {

struct TemplateScanState {
  const ir::SimDesign& design;
  const ir::ProcessTemplate& tmpl;
  bool in_ff = false;
  bool has_blocking_sig_write = false;
  std::unordered_set<uint32_t> used_slots;
  std::unordered_set<uint32_t> write_slots;
  std::unordered_set<uint32_t> write_concrete;

  bool RecordSignalRef(SignalId sig, bool is_write) {
    if (!sig.IsValid()) {
      return false;
    }
    if (ir::IsTemplateSignalSlot(sig)) {
      const uint32_t slot = ir::TemplateSignalSlotIndex(sig);
      used_slots.insert(slot);
      if (is_write) {
        write_slots.insert(slot);
      }
      return true;
    }
    if (!IsNativeSignalSupported(design, sig)) {
      return false;
    }
    if (is_write) {
      write_concrete.insert(static_cast<uint32_t>(sig.Index()));
    }
    return true;
  }

  bool ScanSlice(const ir::BitSliceTarget* sl) {
    for (const ir::BitSliceTarget* cur = sl; cur != nullptr; cur = cur->parent.get()) {
      if (cur->width > 64u || (cur->lsb_expr != nullptr && !ScanExpr(*cur->lsb_expr))) {
        return false;
      }
    }
    return true;
  }

  bool ScanExpr(const ir::IrExpr& expr) {
    return std::visit(
        [&](const auto& n) -> bool {
          using T = std::decay_t<decltype(n)>;
          if constexpr (std::is_same_v<T, ir::ConstExpr>) {
            return !n.is_real && (n.is_unsized_fill || n.value.Width() <= 64u);
          } else if constexpr (std::is_same_v<T, ir::SignalReadExpr>) {
            return RecordSignalRef(n.signal, false);
          } else if constexpr (std::is_same_v<T, ir::LocalReadExpr>) {
            return n.slot < tmpl.locals.size() && n.width > 0u && n.width <= 64u;
          } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
            return IsSupportedUnaryOp(n.op) && n.operand != nullptr && ScanExpr(*n.operand);
          } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
            return n.op != ir::IrBinaryOp::kPow && n.lhs != nullptr && n.rhs != nullptr &&
                   ScanExpr(*n.lhs) && ScanExpr(*n.rhs);
          } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
            return n.cond != nullptr && n.then_expr != nullptr && n.else_expr != nullptr &&
                   ScanExpr(*n.cond) && ScanExpr(*n.then_expr) && ScanExpr(*n.else_expr);
          } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
            return !n.is_real && !n.is_string && n.hvl_kind == ir::HvlKind::kNone &&
                   n.tag_check == nullptr && n.width > 0u && n.width <= 64u && n.base != nullptr &&
                   n.lsb_expr != nullptr && ScanExpr(*n.base) && ScanExpr(*n.lsb_expr);
          } else if constexpr (std::is_same_v<T, ir::ConcatIrExpr>) {
            return std::ranges::all_of(
                n.parts, [&](const ir::IrExprPtr& p) { return p != nullptr && ScanExpr(*p); });
          } else if constexpr (std::is_same_v<T, ir::ReplicateIrExpr>) {
            return n.dyn_count == nullptr &&
                   std::ranges::all_of(n.parts, [&](const ir::IrExprPtr& p) {
                     return p != nullptr && ScanExpr(*p);
                   });
          } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
            return !n.to_real && !n.to_string && !n.to_string_id && !n.from_real_to_int &&
                   n.target_width <= 64u && n.operand != nullptr && ScanExpr(*n.operand);
          } else {
            return false;
          }
        },
        expr.node);
  }

  bool ScanLval(const ir::IrLvalue& lv, bool non_blocking) {
    if (lv.is_real || lv.hvl_kind != ir::HvlKind::kNone || lv.width == 0u || lv.width > 64u) {
      return false;
    }
    return std::visit(
        [&](const auto& t) -> bool {
          using T = std::decay_t<decltype(t)>;
          if constexpr (std::is_same_v<T, ir::SignalLval>) {
            if (t.clocking != nullptr) {
              return false;
            }
            if (in_ff && !non_blocking) {
              has_blocking_sig_write = true;
            }
            return RecordSignalRef(t.signal, true) &&
                   (!t.slice.has_value() || ScanSlice(t.slice.get()));
          } else if constexpr (std::is_same_v<T, ir::LocalLval>) {
            return t.slot < tmpl.locals.size() && t.width > 0u && t.width <= 64u &&
                   (!t.slice.has_value() || ScanSlice(t.slice.get()));
          } else if constexpr (std::is_same_v<T, ir::ConcatLval>) {
            uint32_t total = 0u;
            for (const ir::IrLvalue& part : t.parts) {
              if (!ScanLval(part, non_blocking)) {
                return false;
              }
              total += part.width;
            }
            return total == lv.width;
          } else {
            return false;
          }
        },
        lv.target);
  }

  bool ScanStmt(const ir::IrStmt* stmt) {
    if (stmt == nullptr) {
      return true;
    }
    return std::visit(
        [&](const auto& n) -> bool {
          using T = std::decay_t<decltype(n)>;
          if constexpr (std::is_same_v<T, ir::NopStmt> || std::is_same_v<T, ir::BreakIrStmt> ||
                        std::is_same_v<T, ir::ContinueIrStmt>) {
            return true;
          } else if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
            return std::ranges::all_of(
                n.stmts, [&](const ir::IrStmtPtr& s) { return ScanStmt(s.get()); });
          } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
            return n.cond != nullptr && ScanExpr(*n.cond) && ScanStmt(n.then_branch.get()) &&
                   ScanStmt(n.else_branch.get());
          } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
            if (n.kind == ir::IrCaseKind::kCaseInside || n.selector == nullptr ||
                !ScanExpr(*n.selector)) {
              return false;
            }
            for (const auto& it : n.items) {
              for (const auto& pat : it.patterns) {
                if (pat == nullptr || !ScanExpr(*pat)) {
                  return false;
                }
              }
              if (!ScanStmt(it.body.get())) {
                return false;
              }
            }
            return true;
          } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
            auto ok_vec = [&](const std::vector<ir::IrStmtPtr>& v) {
              return std::ranges::all_of(
                  v, [&](const ir::IrStmtPtr& s) { return ScanStmt(s.get()); });
            };
            return ok_vec(n.init) && (n.cond == nullptr || ScanExpr(*n.cond)) && ok_vec(n.step) &&
                   ScanStmt(n.body.get());
          } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
            return !n.is_deposit && !n.HasIntraTiming() && n.rhs != nullptr &&
                   ScanLval(n.lhs, n.non_blocking) && ScanExpr(*n.rhs);
          } else {
            return false;
          }
        },
        stmt->node);
  }
};

}  // namespace

NativeTemplateAnalysis AnalyzeProcessTemplates(const ir::SimDesign& design) {
  NativeTemplateAnalysis result;

  std::vector<std::vector<uint32_t>> cand_by_tmpl(design.process_templates.size());
  for (size_t pi = 0u; pi < design.processes.size(); ++pi) {
    const ir::SimProcess& proc = design.processes[pi];
    if (!proc.template_id.IsValid() ||
        proc.template_id.Index() >= design.process_templates.size() || proc.is_reactive ||
        proc.is_var_init || proc.gate_spec.has_value()) {
      continue;
    }
    if (proc.kind == ir::SimProcessKind::kContinuousAssign ||
        proc.kind == ir::SimProcessKind::kAlwaysComb ||
        proc.kind == ir::SimProcessKind::kAlwaysFf || proc.kind == ir::SimProcessKind::kAlways) {
      cand_by_tmpl[proc.template_id.Index()].push_back(static_cast<uint32_t>(pi));
    }
  }

  for (size_t ti = 0u; ti < design.process_templates.size(); ++ti) {
    if (cand_by_tmpl[ti].empty()) {
      continue;
    }
    const ir::ProcessTemplate& tmpl = design.process_templates[ti];
    if (!tmpl.arr_slots.empty() ||
        !std::ranges::all_of(tmpl.locals, [](const ir::LocalSlotMeta& lm) {
          return lm.hvl_kind == ir::HvlKind::kNone && !lm.is_real && lm.width > 0u &&
                 lm.width <= 64u;
        })) {
      continue;
    }

    SharedTemplatePlan plan;
    plan.template_index = static_cast<uint32_t>(ti);
    const ir::IrStmt* scan_stmt = nullptr;
    if (tmpl.kind == ir::SimProcessKind::kContinuousAssign ||
        tmpl.kind == ir::SimProcessKind::kAlwaysComb) {
      plan.phase = NativeTmplPhase::kComb;
      if (tmpl.kind == ir::SimProcessKind::kContinuousAssign && tmpl.cont_net_width > 0u) {
        if (tmpl.cont_rhs == nullptr || tmpl.cont_net_width > 64u) {
          continue;
        }
        plan.is_cont_net = true;
      } else {
        if (tmpl.body == nullptr) {
          continue;
        }
        scan_stmt = tmpl.body.get();
      }
    } else if (tmpl.kind == ir::SimProcessKind::kAlwaysFf ||
               tmpl.kind == ir::SimProcessKind::kAlways) {
      plan.phase = NativeTmplPhase::kFf;
      if (tmpl.body == nullptr) {
        continue;
      }
      const auto* ew = std::get_if<ir::EventWaitIrStmt>(&tmpl.body->node);
      if (ew == nullptr || ew->body == nullptr || !ew->dynamic_events.empty() ||
          ew->sequence_monitor.has_value() ||
          !std::ranges::all_of(ew->events, [](const ir::Sensitivity& ev) {
            return ev.iff_expr == nullptr && !ev.clocking_block_id.has_value();
          })) {
        continue;
      }
      scan_stmt = ew->body.get();
    } else {
      continue;
    }

    TemplateScanState scan{
        .design = design, .tmpl = tmpl, .in_ff = (plan.phase == NativeTmplPhase::kFf)};
    const bool ast_ok =
        plan.is_cont_net
            ? (scan.RecordSignalRef(ir::MakeTemplateSignalSlot(tmpl.cont_net_target_slot), true) &&
               scan.ScanExpr(*tmpl.cont_rhs))
            : scan.ScanStmt(scan_stmt);
    if (!ast_ok) {
      continue;
    }

    plan.has_blocking_sig_write = scan.has_blocking_sig_write;
    plan.used_template_slots.assign(scan.used_slots.begin(), scan.used_slots.end());
    std::ranges::sort(plan.used_template_slots);
    plan.slot_to_local.reserve(plan.used_template_slots.size());
    for (size_t k = 0u; k < plan.used_template_slots.size(); ++k) {
      plan.slot_to_local.emplace(plan.used_template_slots[k], static_cast<uint32_t>(k));
    }
    plan.slot_specs.resize(plan.used_template_slots.size());
    plan.write_template_slots.assign(scan.write_slots.begin(), scan.write_slots.end());
    std::ranges::sort(plan.write_template_slots);
    plan.write_concrete_signals.assign(scan.write_concrete.begin(), scan.write_concrete.end());
    std::ranges::sort(plan.write_concrete_signals);

    bool first_inst = true;
    for (const uint32_t pi : cand_by_tmpl[ti]) {
      const ir::SimProcess& proc = design.processes[pi];
      if (proc.kind != tmpl.kind) {
        continue;
      }
      const std::span<const SignalId> sig_map = design.ProcessSigTable(proc);
      if (plan.is_cont_net) {
        if (!proc.cont_net_target.has_value() ||
            !IsSingleDriverNativeNet(design, proc.cont_net_target->net) ||
            proc.cont_net_target->slice_lsb != tmpl.cont_net_slice_lsb ||
            proc.cont_net_target->width != tmpl.cont_net_width ||
            tmpl.cont_net_target_slot >= sig_map.size() ||
            sig_map[tmpl.cont_net_target_slot] !=
                design.nets[proc.cont_net_target->net.Index()].signal) {
          continue;
        }
      } else if (proc.cont_net_target.has_value()) {
        continue;
      }

      std::vector<uint32_t> row;
      row.reserve(plan.used_template_slots.size());
      bool inst_ok = true;
      for (const uint32_t tslot : plan.used_template_slots) {
        if (tslot >= sig_map.size() || !IsNativeSignalSupported(design, sig_map[tslot])) {
          inst_ok = false;
          break;
        }
        row.push_back(static_cast<uint32_t>(sig_map[tslot].Index()));
      }
      for (const uint32_t wslot : plan.write_template_slots) {
        if (!inst_ok) {
          break;
        }
        const ir::SimSignal& ws = design.signals[sig_map[wslot].Index()];
        if (ws.backing_net.IsValid() && !IsSingleDriverNativeNet(design, ws.backing_net)) {
          inst_ok = false;
        }
      }
      if (!inst_ok) {
        continue;
      }

      for (size_t k = 0u; k < row.size(); ++k) {
        const ir::SimSignal& s = design.signals[row[k]];
        SlotTypeSpec& spec = plan.slot_specs[k];
        if (first_inst) {
          spec = {.uniform = true, .width = s.width, .is_signed = s.is_signed, .four_state = s.four_state};
        } else if (spec.width != s.width || spec.is_signed != s.is_signed ||
                   spec.four_state != s.four_state) {
          spec.uniform = false;
          result.need_sig_meta_tables = true;
        }
      }
      first_inst = false;
      const uint32_t inst_ord = static_cast<uint32_t>(plan.instance_procs.size());
      plan.proc_to_inst.emplace(pi, inst_ord);
      plan.instance_procs.push_back(pi);
      plan.instance_sig_indices.push_back(std::move(row));
    }

    if (plan.instance_procs.empty()) {
      continue;
    }
    const size_t plan_idx = result.templates.size();
    result.tmpl_idx_to_plan.emplace(static_cast<uint32_t>(ti), plan_idx);
    for (const uint32_t pi : plan.instance_procs) {
      result.proc_to_plan.emplace(pi, plan_idx);
    }
    result.templates.push_back(std::move(plan));
  }

  // Multi-driver / order safety check across comb and FF phases.
  std::vector<uint32_t> comb_writers(design.signals.size(), 0u);
  std::vector<uint32_t> ff_writers(design.signals.size(), 0u);
  for (size_t pi = 0u; pi < design.processes.size(); ++pi) {
    const ir::SimProcess& proc = design.processes[pi];
    const auto pit = result.proc_to_plan.find(static_cast<uint32_t>(pi));
    if (pit != result.proc_to_plan.end()) {
      const SharedTemplatePlan& plan = result.templates[pit->second];
      const auto it_inst = plan.proc_to_inst.find(static_cast<uint32_t>(pi));
      if (it_inst == plan.proc_to_inst.end()) {
        continue;
      }
      auto& writers = (plan.phase == NativeTmplPhase::kComb) ? comb_writers : ff_writers;
      for (const uint32_t wslot : plan.write_template_slots) {
        const auto it_lslot = plan.slot_to_local.find(wslot);
        if (it_lslot != plan.slot_to_local.end()) {
          const uint32_t sig_idx = plan.instance_sig_indices[it_inst->second][it_lslot->second];
          if (sig_idx < writers.size()) {
            ++writers[sig_idx];
          }
        }
      }
      for (const uint32_t sig_idx : plan.write_concrete_signals) {
        if (sig_idx < writers.size()) {
          ++writers[sig_idx];
        }
      }
      continue;
    }

    std::unordered_set<uint32_t> written;
    if (proc.kind == ir::SimProcessKind::kContinuousAssign ||
        proc.kind == ir::SimProcessKind::kAlwaysComb) {
      if (proc.cont_net_target.has_value() &&
          (IsSingleDriverNativeNet(design, proc.cont_net_target->net) ||
           IsSingleDriverPullOrSupplyNet(design, proc.cont_net_target->net))) {
        written.insert(
            static_cast<uint32_t>(design.nets[proc.cont_net_target->net.Index()].signal.Index()));
      } else if (const ir::IrStmt* pbody = design.ProcessBody(proc); pbody != nullptr) {
        CollectInlineStmtWrites(pbody, design.ProcessSigTable(proc), written);
      }
      for (const uint32_t idx : written) {
        if (idx < comb_writers.size()) {
          ++comb_writers[idx];
        }
      }
    } else if (proc.kind == ir::SimProcessKind::kAlwaysFf ||
               proc.kind == ir::SimProcessKind::kAlways) {
      if (const ir::IrStmt* pbody = design.ProcessBody(proc); pbody != nullptr) {
        if (const auto* ew = std::get_if<ir::EventWaitIrStmt>(&pbody->node);
            ew != nullptr && ew->body != nullptr) {
          CollectInlineStmtWrites(ew->body.get(), design.ProcessSigTable(proc), written);
        }
      }
      for (const uint32_t idx : written) {
        if (idx < ff_writers.size()) {
          ++ff_writers[idx];
        }
      }
    }
  }

  for (SharedTemplatePlan& plan : result.templates) {
    if (plan.phase == NativeTmplPhase::kFf && plan.has_blocking_sig_write) {
      plan.can_batch = false;
      continue;
    }
    const auto& writers = (plan.phase == NativeTmplPhase::kComb) ? comb_writers : ff_writers;
    bool disjoint = true;
    for (size_t inst_ord = 0u; inst_ord < plan.instance_sig_indices.size() && disjoint;
         ++inst_ord) {
      for (const uint32_t wslot : plan.write_template_slots) {
        const auto it_lslot = plan.slot_to_local.find(wslot);
        if (it_lslot != plan.slot_to_local.end()) {
          const uint32_t sig_idx = plan.instance_sig_indices[inst_ord][it_lslot->second];
          if (sig_idx < writers.size() && writers[sig_idx] > 1u) {
            disjoint = false;
            break;
          }
        }
      }
    }
    for (const uint32_t sig_idx : plan.write_concrete_signals) {
      if (sig_idx < writers.size() && writers[sig_idx] > 1u) {
        disjoint = false;
      }
    }
    plan.can_batch = disjoint;
  }

  // Group single-writer whole-signal continuous wire copies into compact O(1)-dispatch tables.
  std::map<uint32_t, std::vector<std::pair<uint32_t, uint32_t>>> copies_by_key;
  for (size_t pi = 0u; pi < design.processes.size(); ++pi) {
    const uint32_t proc_idx = static_cast<uint32_t>(pi);
    if (result.proc_to_plan.contains(proc_idx)) {
      continue;
    }
    const auto cand = TryExtractWireCopy(design, design.processes[pi]);
    if (!cand.has_value() || cand->dst_sig >= comb_writers.size() ||
        comb_writers[cand->dst_sig] != 1u) {
      continue;
    }
    result.wire_copy_procs.insert(proc_idx);
    const uint32_t key = cand->width | (cand->force_2s ? 0x100u : 0u);
    copies_by_key[key].emplace_back(cand->dst_sig, cand->src_sig);
  }
  for (const auto& [key, pairs] : copies_by_key) {
    const uint32_t begin = static_cast<uint32_t>(result.wire_copy_pairs.size());
    result.wire_copy_pairs.insert(result.wire_copy_pairs.end(), pairs.begin(), pairs.end());
    const uint32_t end = static_cast<uint32_t>(result.wire_copy_pairs.size());
    result.wire_copy_groups.push_back(
        WireCopyGroup{.begin = begin, .end = end, .width_flags = key});
  }

  return result;
}

void EmitTemplateFunctionDef(const ir::SimDesign& design, const SharedTemplatePlan& plan,
                             bool two_state, std::string_view fn_qual_and_name,
                             std::ostringstream& os) {
  const uint32_t tid = plan.template_index;
  const ir::ProcessTemplate& tmpl = design.process_templates[tid];
  const size_t k_slots = plan.used_template_slots.size();

  os << fn_qual_and_name << "(StateView* st, const uint32_t* sig_slots) noexcept {\n"
     << "  (void)st;\n";
  if (k_slots == 0u) {
    os << "  (void)sig_slots;\n";
  }
  EmitLocalsInit(tmpl.locals, two_state, "  ", os);

  CodegenCtx ctx{
      .design = design,
      .two_state = two_state,
      .in_ff = (plan.phase == NativeTmplPhase::kFf),
      .template_mode = true,
      .locals = &tmpl.locals,
      .sig_map = {},
      .tmpl_plan = &plan,
  };

  if (plan.is_cont_net) {
    const std::string rhs = ctx.EmitExpr(*tmpl.cont_rhs, tmpl.cont_net_width);
    const SignalId target_sig = ir::MakeTemplateSignalSlot(tmpl.cont_net_target_slot);
    const auto it_lslot = plan.slot_to_local.find(tmpl.cont_net_target_slot);
    const bool whole_uniform =
        (it_lslot != plan.slot_to_local.end() && plan.slot_specs[it_lslot->second].uniform &&
         tmpl.cont_net_slice_lsb == 0u &&
         tmpl.cont_net_width == plan.slot_specs[it_lslot->second].width);
    if (whole_uniform) {
      ctx.EmitSignalWrite(target_sig, nullptr, rhs, false, os, 1u);
    } else {
      ir::BitSliceTarget st{};
      st.lsb = tmpl.cont_net_slice_lsb;
      st.width = tmpl.cont_net_width;
      ctx.EmitSignalWrite(target_sig, &st, rhs, false, os, 1u);
    }
  } else if (plan.phase == NativeTmplPhase::kFf) {
    if (const auto* ew = std::get_if<ir::EventWaitIrStmt>(&tmpl.body->node);
        ew != nullptr && ew->body != nullptr) {
      ctx.EmitStmt(ew->body.get(), os, 1u);
    }
  } else {
    ctx.EmitStmt(tmpl.body.get(), os, 1u);
  }
  os << "}\n\n";
}

void EmitInlineProcessBody(const ir::SimDesign& design, const ir::SimProcess& proc,
                           NativeTmplPhase phase, bool emit_2s, std::ostringstream& os) {
  CodegenCtx inline_ctx{
      .design = design,
      .two_state = emit_2s,
      .in_ff = (phase == NativeTmplPhase::kFf),
      .template_mode = false,
  };
  if (phase == NativeTmplPhase::kComb) {
    if (proc.kind != ir::SimProcessKind::kContinuousAssign &&
        proc.kind != ir::SimProcessKind::kAlwaysComb) {
      return;
    }
    if (proc.kind == ir::SimProcessKind::kContinuousAssign && proc.cont_net_target.has_value()) {
      const ir::IrExpr* rhs_expr = design.ProcessContRhs(proc);
      const NetId net_id = proc.cont_net_target->net;
      const bool is_wire_net = IsSingleDriverNativeNet(design, net_id);
      const bool is_ps_net = !is_wire_net && IsSingleDriverPullOrSupplyNet(design, net_id);
      if (rhs_expr != nullptr && (is_wire_net || is_ps_net)) {
        const ir::SimNet& net = design.nets[net_id.Index()];
        const ir::SimSignal& ts = design.signals[net.signal.Index()];
        const uint32_t tw = proc.cont_net_target->width;
        inline_ctx.locals = nullptr;
        inline_ctx.sig_map = design.ProcessSigTable(proc);
        std::string rhs_str;
        if (net.kind == NetKind::kSupply0) {
          rhs_str = emit_2s ? fmt::format("V2{{0ULL, {}u, false}}", tw)
                            : fmt::format("V4{{0ULL, 0ULL, {}u, false}}", tw);
        } else if (net.kind == NetKind::kSupply1) {
          rhs_str = emit_2s ? fmt::format("V2{{{}ULL, {}u, false}}", Mask64(tw), tw)
                            : fmt::format("V4{{{}ULL, 0ULL, {}u, false}}", Mask64(tw), tw);
        } else {
          rhs_str = inline_ctx.EmitExpr(*rhs_expr, tw);
          if (!emit_2s && (net.kind == NetKind::kTri0 || net.kind == NetKind::kTri1)) {
            const char* rfn = (net.kind == NetKind::kTri0) ? "v_resolve_tri0" : "v_resolve_tri1";
            rhs_str = fmt::format("{}(v_assign({}, {}u, false, true))", rfn, rhs_str, tw);
          }
        }
        if (proc.cont_net_target->slice_lsb == 0u && tw == ts.width) {
          inline_ctx.EmitSignalWrite(net.signal, nullptr, rhs_str, false, os, 1u);
        } else {
          ir::BitSliceTarget sl{};
          sl.lsb = proc.cont_net_target->slice_lsb;
          sl.width = tw;
          inline_ctx.EmitSignalWrite(net.signal, &sl, rhs_str, false, os, 1u);
        }
      }
      return;
    }
    const ir::IrStmt* pbody = design.ProcessBody(proc);
    if (pbody == nullptr) {
      return;
    }
    const auto& proc_locals = design.ProcessLocals(proc);
    os << "  {\n";
    EmitLocalsInit(proc_locals, emit_2s, "    ", os);
    inline_ctx.locals = &proc_locals;
    inline_ctx.sig_map = design.ProcessSigTable(proc);
    inline_ctx.EmitStmt(pbody, os, 2u);
    os << "  }\n";
  } else if (proc.kind == ir::SimProcessKind::kAlwaysFf ||
             proc.kind == ir::SimProcessKind::kAlways) {
    if (const ir::IrStmt* pbody = design.ProcessBody(proc); pbody != nullptr) {
      if (const auto* ew = std::get_if<ir::EventWaitIrStmt>(&pbody->node);
          ew != nullptr && ew->body != nullptr) {
        const auto& proc_locals = design.ProcessLocals(proc);
        os << "  {\n";
        EmitLocalsInit(proc_locals, emit_2s, "    ", os);
        inline_ctx.locals = &proc_locals;
        inline_ctx.sig_map = design.ProcessSigTable(proc);
        inline_ctx.EmitStmt(ew->body.get(), os, 2u);
        os << "  }\n";
      }
    }
  }
}

void EmitSharedTemplateDecls(const ir::SimDesign& design, const NativeTemplateAnalysis& analysis,
                             bool two_state, std::ostringstream& os, bool emit_template_bodies) {
  if (analysis.templates.empty() && analysis.wire_copy_pairs.empty()) {
    return;
  }

  if (analysis.need_sig_meta_tables) {
    std::vector<uint8_t> widths;
    std::vector<uint8_t> flags;
    widths.reserve(design.signals.size());
    flags.reserve(design.signals.size());
    for (const ir::SimSignal& s : design.signals) {
      widths.push_back(static_cast<uint8_t>(std::min<uint32_t>(64u, s.width)));
      flags.push_back(
          static_cast<uint8_t>((s.is_signed ? 1u : 0u) | (s.four_state ? 2u : 0u)));
    }
    EmitByteArray("kSigWidth", widths, os);
    EmitByteArray("kSigFlags", flags, os);
    os << "\n";
  }

  for (const SharedTemplatePlan& plan : analysis.templates) {
    const uint32_t tid = plan.template_index;
    const size_t n_inst = plan.instance_sig_indices.size();
    const size_t k_slots = plan.used_template_slots.size();

    if (k_slots > 0u) {
      os << "static constexpr uint32_t kTmplInstSlots_" << tid << "[" << n_inst << "][" << k_slots
         << "] = {\n";
      for (size_t inst = 0u; inst < n_inst; ++inst) {
        if ((inst % 4u) == 0u) {
          os << "  ";
        }
        os << "{";
        for (size_t k = 0u; k < k_slots; ++k) {
          if (k > 0u) {
            os << ",";
          }
          os << plan.instance_sig_indices[inst][k];
        }
        os << "},";
        if ((inst % 4u) == 3u || inst + 1u == n_inst) {
          os << "\n";
        }
      }
      os << "};\n";
    }

    if (emit_template_bodies) {
      EmitTemplateFunctionDef(design, plan, two_state, fmt::format("static void eval_tmpl_{}", tid),
                              os);
    } else {
      os << "SVPP_NATIVE_HIDDEN void svpp_eval_tmpl_" << tid
         << "(StateView* st, const uint32_t* sig_slots) noexcept;\n";
    }
  }
  if (!emit_template_bodies && !analysis.templates.empty()) {
    os << "\n";
  }

  if (!analysis.wire_copy_pairs.empty()) {
    os << "static constexpr uint32_t kWireCopies[" << analysis.wire_copy_pairs.size()
       << "][2] = {\n";
    for (size_t i = 0u; i < analysis.wire_copy_pairs.size(); ++i) {
      if ((i % 10u) == 0u) {
        os << "  ";
      }
      os << "{" << analysis.wire_copy_pairs[i].first << "," << analysis.wire_copy_pairs[i].second
         << "},";
      if ((i % 10u) == 9u || i + 1u == analysis.wire_copy_pairs.size()) {
        os << "\n";
      }
    }
    os << "};\nstatic constexpr uint32_t kWireCopyGroups[" << analysis.wire_copy_groups.size()
       << "][3] = {\n";
    for (const WireCopyGroup& g : analysis.wire_copy_groups) {
      os << "  {" << g.begin << "u," << g.end << "u," << g.width_flags << "u},\n";
    }
    os << "};\nstatic void eval_wire_copies(StateView* st) noexcept {\n"
       << "  for (const auto& g : kWireCopyGroups) {\n"
       << "    const uint64_t m = mask64(g[2] & 0xFFu);\n";
    if (two_state) {
      os << "    for (uint32_t i = g[0]; i < g[1]; ++i) {\n"
         << "      st->a[kWireCopies[i][0]] = st->a[kWireCopies[i][1]] & m;\n"
         << "    }\n";
    } else {
      os << "    const bool to_2s = (g[2] & 0x100u) != 0u;\n"
         << "    for (uint32_t i = g[0]; i < g[1]; ++i) {\n"
         << "      const uint32_t d = kWireCopies[i][0]; const uint32_t s = kWireCopies[i][1];\n"
         << "      if (to_2s) { st->a[d] = (st->a[s] & ~st->b[s]) & m; st->b[d] = 0ULL; }\n"
         << "      else { st->a[d] = st->a[s] & m; st->b[d] = st->b[s] & m; }\n"
         << "    }\n";
    }
    os << "  }\n}\n\n";
  }
}

void EmitPhaseDispatch(const ir::SimDesign& design, const NativeTemplateAnalysis& analysis,
                       NativeTmplPhase phase, bool emit_2s, std::ostringstream& os,
                       std::string_view tmpl_fn_prefix,
                       const std::unordered_set<uint32_t>* external_inline_procs) {
  std::vector<bool> emitted_batched(analysis.templates.size(), false);
  bool emitted_wire_copies = false;

  for (size_t pi = 0u; pi < design.processes.size(); ++pi) {
    const uint32_t proc_idx = static_cast<uint32_t>(pi);
    if (phase == NativeTmplPhase::kComb && analysis.wire_copy_procs.contains(proc_idx)) {
      if (!emitted_wire_copies) {
        emitted_wire_copies = true;
        os << "  eval_wire_copies(st);\n";
      }
      continue;
    }
    if (const auto pit = analysis.proc_to_plan.find(proc_idx); pit != analysis.proc_to_plan.end()) {
      const size_t plan_idx = pit->second;
      const SharedTemplatePlan& plan = analysis.templates[plan_idx];
      if (plan.phase != phase) {
        continue;
      }
      const uint32_t tid = plan.template_index;
      const bool has_slots = !plan.used_template_slots.empty();
      if (plan.can_batch) {
        if (!emitted_batched[plan_idx]) {
          emitted_batched[plan_idx] = true;
          const size_t n_inst = plan.instance_procs.size();
          if (n_inst == 1u) {
            os << "  " << tmpl_fn_prefix << tid << "(st, "
               << (has_slots ? fmt::format("kTmplInstSlots_{}[0u]", tid) : std::string("nullptr"))
               << ");\n";
          } else {
            os << "  for (uint32_t inst = 0u; inst < " << n_inst << "u; ++inst) {\n"
               << "    " << tmpl_fn_prefix << tid << "(st, "
               << (has_slots ? fmt::format("kTmplInstSlots_{}[inst]", tid) : std::string("nullptr"))
               << ");\n"
               << "  }\n";
          }
        }
        continue;
      }

      const auto it_start = plan.proc_to_inst.find(proc_idx);
      if (it_start == plan.proc_to_inst.end()) {
        continue;
      }
      const uint32_t inst_start = it_start->second;
      uint32_t inst_end = inst_start + 1u;
      while (pi + 1u < design.processes.size()) {
        const uint32_t next_pi = static_cast<uint32_t>(pi + 1u);
        const auto nit = analysis.proc_to_plan.find(next_pi);
        if (nit == analysis.proc_to_plan.end() || nit->second != plan_idx) {
          break;
        }
        const auto it_next = plan.proc_to_inst.find(next_pi);
        if (it_next == plan.proc_to_inst.end() || it_next->second != inst_end) {
          break;
        }
        ++inst_end;
        ++pi;
      }
      if (inst_end == inst_start + 1u) {
        os << "  " << tmpl_fn_prefix << tid << "(st, "
           << (has_slots ? fmt::format("kTmplInstSlots_{}[{}u]", tid, inst_start)
                         : std::string("nullptr"))
           << ");\n";
      } else {
        os << "  for (uint32_t inst = " << inst_start << "u; inst < " << inst_end
           << "u; ++inst) {\n"
           << "    " << tmpl_fn_prefix << tid << "(st, "
           << (has_slots ? fmt::format("kTmplInstSlots_{}[inst]", tid) : std::string("nullptr"))
           << ");\n"
           << "  }\n";
      }
      continue;
    }

    if (external_inline_procs != nullptr && external_inline_procs->contains(proc_idx)) {
      const ir::SimProcess& proc = design.processes[pi];
      const bool matches_phase =
          (phase == NativeTmplPhase::kComb &&
           (proc.kind == ir::SimProcessKind::kContinuousAssign ||
            proc.kind == ir::SimProcessKind::kAlwaysComb)) ||
          (phase == NativeTmplPhase::kFf && (proc.kind == ir::SimProcessKind::kAlwaysFf ||
                                             proc.kind == ir::SimProcessKind::kAlways));
      if (matches_phase) {
        os << "  svpp_eval_inline_" << proc_idx << "(st);\n";
      }
      continue;
    }

    EmitInlineProcessBody(design, design.processes[pi], phase, emit_2s, os);
  }
}

}  // namespace svpp::sim::native_detail
