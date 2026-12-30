/**
 * @file lower_behavior_sens.cpp
 * @brief Pass 5 transitive read/write sensitivity collection across expressions, statements, and
 * subprograms.
 */
#include <algorithm>
#include <unordered_set>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

void Lowerer::FinalizeProcessSensitivities() {
  // 1. Collect signals & unpacked arrays directly read by every subprogram.
  std::vector<std::vector<SignalId>> sub_reads(design_.subprograms.size());
  std::vector<std::vector<ArrayId>> sub_array_reads(design_.subprograms.size());
  for (size_t i = 0; i < design_.subprograms.size(); ++i) {
    for (const ir::IrStmtPtr& st : design_.subprograms[i].body) {
      CollectStmtReads(*st, sub_reads[i], nullptr, &sub_array_reads[i], nullptr);
    }
  }

  // 1b. Collect template-relative read/write slots ONCE per `ProcessTemplate`.
  for (ir::ProcessTemplate& tmpl : design_.process_templates) {
    std::vector<SignalId> raw_reads;
    std::vector<ArrayId> raw_arr_reads;
    std::vector<SignalId> raw_writes;
    std::vector<ArrayId> raw_arr_writes;
    if (tmpl.cont_rhs != nullptr) {
      CollectExprReads(*tmpl.cont_rhs, raw_reads, &sub_reads, &raw_arr_reads, &sub_array_reads);
    }
    if (tmpl.body != nullptr) {
      CollectStmtReads(*tmpl.body, raw_reads, &sub_reads, &raw_arr_reads, &sub_array_reads);
      CollectStmtWrites(*tmpl.body, raw_writes, &raw_arr_writes);
    }
    tmpl.read_sig_slots.clear();
    for (SignalId s : raw_reads) {
      if (ir::IsTemplateSignalSlot(s)) {
        tmpl.read_sig_slots.push_back(ir::TemplateSignalSlotIndex(s));
      }
    }
    std::ranges::sort(tmpl.read_sig_slots);
    tmpl.read_sig_slots.erase(std::ranges::unique(tmpl.read_sig_slots).begin(),
                              tmpl.read_sig_slots.end());

    tmpl.read_arr_slots.clear();
    for (ArrayId a : raw_arr_reads) {
      if (ir::IsTemplateArraySlot(a)) {
        tmpl.read_arr_slots.push_back(ir::TemplateArraySlotIndex(a));
      }
    }
    std::ranges::sort(tmpl.read_arr_slots);
    tmpl.read_arr_slots.erase(std::ranges::unique(tmpl.read_arr_slots).begin(),
                              tmpl.read_arr_slots.end());

    tmpl.write_sig_slots.clear();
    if (tmpl.cont_net_width > 0u) {
      tmpl.write_sig_slots.push_back(tmpl.cont_net_target_slot);
    }
    for (SignalId s : raw_writes) {
      if (ir::IsTemplateSignalSlot(s)) {
        tmpl.write_sig_slots.push_back(ir::TemplateSignalSlotIndex(s));
      }
    }
    std::ranges::sort(tmpl.write_sig_slots);
    tmpl.write_sig_slots.erase(std::ranges::unique(tmpl.write_sig_slots).begin(),
                               tmpl.write_sig_slots.end());

    tmpl.write_arr_slots.clear();
    for (ArrayId a : raw_arr_writes) {
      if (ir::IsTemplateArraySlot(a)) {
        tmpl.write_arr_slots.push_back(ir::TemplateArraySlotIndex(a));
      }
    }
    std::ranges::sort(tmpl.write_arr_slots);
    tmpl.write_arr_slots.erase(std::ranges::unique(tmpl.write_arr_slots).begin(),
                               tmpl.write_arr_slots.end());
  }

  // 2. Populate `read_signals`, `read_arrays`, `write_signals`, and sensitivity lists for
  // continuous assigns, gates, and always_comb.
  for (ir::SimProcess& proc : design_.processes) {
    std::vector<SignalId> reads;
    std::vector<ArrayId> array_reads;
    std::vector<SignalId> writes;
    std::vector<ArrayId> array_writes;
    if (proc.template_id.IsValid() && proc.template_id.Index() < design_.process_templates.size()) {
      const ir::ProcessTemplate& tmpl = design_.process_templates[proc.template_id.Index()];
      const auto sig_tbl = design_.ProcessSigTable(proc);
      const auto arr_tbl = design_.ProcessArrTable(proc);
      reads.reserve(tmpl.read_sig_slots.size());
      for (uint32_t slot : tmpl.read_sig_slots) {
        if (slot < sig_tbl.size() && sig_tbl[slot].IsValid()) {
          reads.push_back(sig_tbl[slot]);
        }
      }
      array_reads.reserve(tmpl.read_arr_slots.size());
      for (uint32_t slot : tmpl.read_arr_slots) {
        if (slot < arr_tbl.size() && arr_tbl[slot].IsValid()) {
          array_reads.push_back(arr_tbl[slot]);
        }
      }
      writes.reserve(tmpl.write_sig_slots.size());
      for (uint32_t slot : tmpl.write_sig_slots) {
        if (slot < sig_tbl.size() && sig_tbl[slot].IsValid()) {
          writes.push_back(sig_tbl[slot]);
        }
      }
      array_writes.reserve(tmpl.write_arr_slots.size());
      for (uint32_t slot : tmpl.write_arr_slots) {
        if (slot < arr_tbl.size() && arr_tbl[slot].IsValid()) {
          array_writes.push_back(arr_tbl[slot]);
        }
      }
    } else {
      if (proc.cont_rhs != nullptr) {
        CollectExprReads(*proc.cont_rhs, reads, &sub_reads, &array_reads, &sub_array_reads);
      }
      if (proc.cont_net_target.has_value() && proc.cont_net_target->net.IsValid() &&
          proc.cont_net_target->net.Index() < design_.nets.size()) {
        const SignalId s = design_.nets[proc.cont_net_target->net.Index()].signal;
        if (s.IsValid()) {
          writes.push_back(s);
        }
      }
      if (proc.gate_spec.has_value()) {
        const auto& gs = *proc.gate_spec;
        if (gs.data_expr != nullptr) {
          CollectExprReads(*gs.data_expr, reads, &sub_reads, &array_reads, &sub_array_reads);
        }
        if (gs.ctrl_expr != nullptr) {
          CollectExprReads(*gs.ctrl_expr, reads, &sub_reads, &array_reads, &sub_array_reads);
        }
        for (const ir::IrExprPtr& ex : gs.extra_inputs) {
          CollectExprReads(*ex, reads, &sub_reads, &array_reads, &sub_array_reads);
        }
        if (const auto& dt = gs.direct_target; dt.has_value()) {
          CollectLvalWrites(*dt, writes);
        }
        if (const auto& nt = gs.net_target; nt.has_value()) {
          if (nt->net.IsValid() && nt->net.Index() < design_.nets.size()) {
            const SignalId s = design_.nets[nt->net.Index()].signal;
            if (s.IsValid()) {
              writes.push_back(s);
            }
          }
        }
      }
      if (proc.body != nullptr) {
        CollectStmtReads(*proc.body, reads, &sub_reads, &array_reads, &sub_array_reads);
        CollectStmtWrites(*proc.body, writes, &array_writes);
      }
    }
    std::ranges::sort(reads);
    reads.erase(std::ranges::unique(reads).begin(), reads.end());
    proc.read_signals = reads;

    std::ranges::sort(array_writes);
    array_writes.erase(std::ranges::unique(array_writes).begin(), array_writes.end());
    std::ranges::sort(array_reads);
    array_reads.erase(std::ranges::unique(array_reads).begin(), array_reads.end());
    if ((proc.kind == ir::SimProcessKind::kAlwaysComb ||
         proc.kind == ir::SimProcessKind::kAlwaysLatch) &&
        !array_writes.empty()) {
      // IEEE 1800-2023 §9.2.2.2.1(b) / §9.2.2.3: exclude unpacked arrays written within the same
      // `always_comb` or `always_latch`.
      std::erase_if(array_reads,
                    [&](ArrayId aid) { return std::ranges::binary_search(array_writes, aid); });
    }
    proc.read_arrays = array_reads;

    std::ranges::sort(writes);
    writes.erase(std::ranges::unique(writes).begin(), writes.end());
    proc.write_signals = writes;

    if (proc.kind == ir::SimProcessKind::kContinuousAssign ||
        proc.kind == ir::SimProcessKind::kGatePrimitive ||
        proc.kind == ir::SimProcessKind::kAlwaysComb ||
        proc.kind == ir::SimProcessKind::kAlwaysLatch) {
      proc.sensitivity.clear();
      for (SignalId sid : proc.read_signals) {
        // IEEE 1800-2023 §9.2.2.2.1(b) / §9.2.2.3: exclude signals written within the same block.
        if ((proc.kind == ir::SimProcessKind::kAlwaysComb ||
             proc.kind == ir::SimProcessKind::kAlwaysLatch) &&
            std::ranges::binary_search(proc.write_signals, sid)) {
          continue;
        }
        proc.sensitivity.push_back(ir::Sensitivity{.signal = sid, .edge = ir::IrEdge::kLevel});
      }
    }
  }
}

void Lowerer::CollectExprReads(const ir::IrExpr& e, std::vector<SignalId>& out,
                               const std::vector<std::vector<SignalId>>* sub_reads,
                               std::vector<ArrayId>* out_arrays,
                               const std::vector<std::vector<ArrayId>>* sub_array_reads) const {
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::SignalReadExpr>) {
          out.push_back(node.signal);
        } else if constexpr (std::is_same_v<T, ir::ArrayReadExpr>) {
          if (out_arrays != nullptr && node.array.IsValid()) {
            out_arrays->push_back(node.array);
          }
          for (const ir::IrExprPtr& idx : node.indices) {
            CollectExprReads(*idx, out, sub_reads, out_arrays, sub_array_reads);
          }
        } else if constexpr (std::is_same_v<T, ir::AssignmentIrExpr>) {
          CollectExprReads(*node.rhs, out, sub_reads, out_arrays, sub_array_reads);
        } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
          CollectExprReads(*node.operand, out, sub_reads, out_arrays, sub_array_reads);
        } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
          CollectExprReads(*node.lhs, out, sub_reads, out_arrays, sub_array_reads);
          CollectExprReads(*node.rhs, out, sub_reads, out_arrays, sub_array_reads);
        } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
          CollectExprReads(*node.cond, out, sub_reads, out_arrays, sub_array_reads);
          CollectExprReads(*node.then_expr, out, sub_reads, out_arrays, sub_array_reads);
          CollectExprReads(*node.else_expr, out, sub_reads, out_arrays, sub_array_reads);
        } else if constexpr (std::is_same_v<T, ir::ConcatIrExpr> ||
                             std::is_same_v<T, ir::ReplicateIrExpr>) {
          for (const ir::IrExprPtr& p : node.parts) {
            CollectExprReads(*p, out, sub_reads, out_arrays, sub_array_reads);
          }
        } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
          CollectExprReads(*node.base, out, sub_reads, out_arrays, sub_array_reads);
          if (node.lsb_expr != nullptr) {
            CollectExprReads(*node.lsb_expr, out, sub_reads, out_arrays, sub_array_reads);
          }
        } else if constexpr (std::is_same_v<T, ir::ScopeArrayIndexIrExpr>) {
          if (node.index_expr != nullptr) {
            CollectExprReads(*node.index_expr, out, sub_reads, out_arrays, sub_array_reads);
          }
        } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
          CollectExprReads(*node.operand, out, sub_reads, out_arrays, sub_array_reads);
        } else if constexpr (std::is_same_v<T, ir::SysFuncIrExpr>) {
          for (const ir::IrExprPtr& a : node.args) {
            CollectExprReads(*a, out, sub_reads, out_arrays, sub_array_reads);
          }
        } else if constexpr (std::is_same_v<T, ir::StreamIrExpr>) {
          if (node.slice_size_expr != nullptr) {
            CollectExprReads(*node.slice_size_expr, out, sub_reads, out_arrays, sub_array_reads);
          }
          for (const ir::StreamIrItem& it : node.items) {
            if (it.fixed_array.IsValid() && out_arrays != nullptr) {
              out_arrays->push_back(it.fixed_array);
            }
            if (it.expr != nullptr) {
              CollectExprReads(*it.expr, out, sub_reads, out_arrays, sub_array_reads);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::ArrayMethodIrExpr>) {
          if (node.fixed_array.IsValid() && out_arrays != nullptr) {
            out_arrays->push_back(node.fixed_array);
          }
          if (node.collection_expr != nullptr) {
            CollectExprReads(*node.collection_expr, out, sub_reads, out_arrays, sub_array_reads);
          }
          if (node.with_expr != nullptr) {
            CollectExprReads(*node.with_expr, out, sub_reads, out_arrays, sub_array_reads);
          }
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::CollectionLitIrExpr>>) {
          if (node != nullptr) {
            for (const ir::IrExprPtr& el : node->elems) {
              if (el != nullptr) {
                CollectExprReads(*el, out, sub_reads, out_arrays, sub_array_reads);
              }
            }
          }
        } else if constexpr (std::is_same_v<T, ir::InsideIrExpr>) {
          if (node.value != nullptr) {
            CollectExprReads(*node.value, out, sub_reads, out_arrays, sub_array_reads);
          }
          for (const ir::InsideIrRange& r : node.ranges) {
            if (r.low != nullptr) {
              CollectExprReads(*r.low, out, sub_reads, out_arrays, sub_array_reads);
            }
            if (r.high != nullptr) {
              CollectExprReads(*r.high, out, sub_reads, out_arrays, sub_array_reads);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::FuncCallIrExpr>) {
          for (const ir::IrExprPtr& a : node.args) {
            CollectExprReads(*a, out, sub_reads, out_arrays, sub_array_reads);
          }
          if (sub_reads != nullptr && node.subprogram_id < sub_reads->size()) {
            for (SignalId sr : (*sub_reads)[node.subprogram_id]) {
              out.push_back(sr);
            }
          }
          if (out_arrays != nullptr && sub_array_reads != nullptr &&
              node.subprogram_id < sub_array_reads->size()) {
            for (ArrayId ar : (*sub_array_reads)[node.subprogram_id]) {
              out_arrays->push_back(ar);
            }
          }
        }
      },
      e.node);
}

void Lowerer::CollectStmtReads(const ir::IrStmt& s, std::vector<SignalId>& out,
                               const std::vector<std::vector<SignalId>>* sub_reads,
                               std::vector<ArrayId>* out_arrays,
                               const std::vector<std::vector<ArrayId>>* sub_array_reads) const {
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          for (const ir::IrStmtPtr& st : node.stmts)
            CollectStmtReads(*st, out, sub_reads, out_arrays, sub_array_reads);
        } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
          CollectExprReads(*node.rhs, out, sub_reads, out_arrays, sub_array_reads);
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          CollectExprReads(*node.cond, out, sub_reads, out_arrays, sub_array_reads);
          CollectStmtReads(*node.then_branch, out, sub_reads, out_arrays, sub_array_reads);
          if (node.else_branch != nullptr)
            CollectStmtReads(*node.else_branch, out, sub_reads, out_arrays, sub_array_reads);
        } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          CollectExprReads(*node.selector, out, sub_reads, out_arrays, sub_array_reads);
          for (const ir::CaseIrItem& ci : node.items) {
            for (const ir::IrExprPtr& p : ci.patterns)
              CollectExprReads(*p, out, sub_reads, out_arrays, sub_array_reads);
            CollectStmtReads(*ci.body, out, sub_reads, out_arrays, sub_array_reads);
          }
        } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
          for (const ir::IrStmtPtr& st : node.init)
            CollectStmtReads(*st, out, sub_reads, out_arrays, sub_array_reads);
          if (node.cond != nullptr)
            CollectExprReads(*node.cond, out, sub_reads, out_arrays, sub_array_reads);
          for (const ir::IrStmtPtr& st : node.step)
            CollectStmtReads(*st, out, sub_reads, out_arrays, sub_array_reads);
          CollectStmtReads(*node.body, out, sub_reads, out_arrays, sub_array_reads);
        } else if constexpr (std::is_same_v<T, ir::WhileIrStmt>) {
          CollectExprReads(*node.cond, out, sub_reads, out_arrays, sub_array_reads);
          CollectStmtReads(*node.body, out, sub_reads, out_arrays, sub_array_reads);
        } else if constexpr (std::is_same_v<T, ir::RepeatIrStmt>) {
          CollectExprReads(*node.count, out, sub_reads, out_arrays, sub_array_reads);
          CollectStmtReads(*node.body, out, sub_reads, out_arrays, sub_array_reads);
        } else if constexpr (std::is_same_v<T, ir::ForeverIrStmt>) {
          CollectStmtReads(*node.body, out, sub_reads, out_arrays, sub_array_reads);
        } else if constexpr (std::is_same_v<T, ir::DelayIrStmt>) {
          CollectStmtReads(*node.body, out, sub_reads, out_arrays, sub_array_reads);
        } else if constexpr (std::is_same_v<T, ir::EventWaitIrStmt>) {
          CollectStmtReads(*node.body, out, sub_reads, out_arrays, sub_array_reads);
        } else if constexpr (std::is_same_v<T, ir::ReturnIrStmt>) {
          if (node.value != nullptr)
            CollectExprReads(*node.value, out, sub_reads, out_arrays, sub_array_reads);
        } else if constexpr (std::is_same_v<T, ir::DisplayIrStmt>) {
          for (const ir::IrExprPtr& a : node.args)
            CollectExprReads(*a, out, sub_reads, out_arrays, sub_array_reads);
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::AssertIrStmt>>) {
          if (node != nullptr) {
            if (node->cond != nullptr)
              CollectExprReads(*node->cond, out, sub_reads, out_arrays, sub_array_reads);
            // IEEE 1800-2023 §9.2.2.2 & §16.4: deferred assertion action blocks execute in
            // Observed/Postponed and must not add combinational feedback to `always_comb`.
            if (node->defer_kind == ir::AssertDeferKind::kImmediate) {
              if (node->pass_stmt != nullptr)
                CollectStmtReads(*node->pass_stmt, out, sub_reads, out_arrays, sub_array_reads);
              if (node->fail_stmt != nullptr)
                CollectStmtReads(*node->fail_stmt, out, sub_reads, out_arrays, sub_array_reads);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::ExpectIrStmt>) {
          if (node.pass_stmt != nullptr)
            CollectStmtReads(*node.pass_stmt, out, sub_reads, out_arrays, sub_array_reads);
          if (node.fail_stmt != nullptr)
            CollectStmtReads(*node.fail_stmt, out, sub_reads, out_arrays, sub_array_reads);
        } else if constexpr (std::is_same_v<T, ir::AssertControlIrStmt>) {
          if (node.control_type != nullptr)
            CollectExprReads(*node.control_type, out, sub_reads, out_arrays, sub_array_reads);
          if (node.assertion_type != nullptr)
            CollectExprReads(*node.assertion_type, out, sub_reads, out_arrays, sub_array_reads);
          if (node.directive_type != nullptr)
            CollectExprReads(*node.directive_type, out, sub_reads, out_arrays, sub_array_reads);
          if (node.levels != nullptr)
            CollectExprReads(*node.levels, out, sub_reads, out_arrays, sub_array_reads);
        } else if constexpr (std::is_same_v<T, ir::TaskCallIrStmt>) {
          for (const ir::IrExprPtr& a : node.args)
            CollectExprReads(*a, out, sub_reads, out_arrays, sub_array_reads);
          if (sub_reads != nullptr && node.subprogram_id < sub_reads->size()) {
            for (SignalId sr : (*sub_reads)[node.subprogram_id]) {
              out.push_back(sr);
            }
          }
          if (out_arrays != nullptr && sub_array_reads != nullptr &&
              node.subprogram_id < sub_array_reads->size()) {
            for (ArrayId ar : (*sub_array_reads)[node.subprogram_id]) {
              out_arrays->push_back(ar);
            }
          }
        }
      },
      s.node);
}

void Lowerer::CollectLvalWrites(const ir::IrLvalue& lv, std::vector<SignalId>& out,
                                std::vector<ArrayId>* out_arrays) const {
  std::visit(
      [&](const auto& t) {
        using T = std::decay_t<decltype(t)>;
        if constexpr (std::is_same_v<T, ir::SignalLval>) {
          if (t.signal.IsValid()) {
            out.push_back(t.signal);
          }
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::ArrayLval>>) {
          if (out_arrays != nullptr && t != nullptr && t->array.IsValid()) {
            out_arrays->push_back(t->array);
          }
        } else if constexpr (std::is_same_v<T, ir::ArrayRefLval>) {
          if (out_arrays != nullptr && t.array.IsValid()) {
            out_arrays->push_back(t.array);
          }
        } else if constexpr (std::is_same_v<T, ir::ConcatLval>) {
          for (const ir::IrLvalue& p : t.parts) {
            CollectLvalWrites(p, out, out_arrays);
          }
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::StreamLval>>) {
          if (t != nullptr) {
            for (const ir::StreamLvalItem& it : t->items) {
              if (it.lval != nullptr) {
                CollectLvalWrites(*it.lval, out, out_arrays);
              }
            }
          }
        }
      },
      lv.target);
}

void Lowerer::CollectStmtWrites(const ir::IrStmt& s, std::vector<SignalId>& out,
                                std::vector<ArrayId>* out_arrays) const {
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          for (const ir::IrStmtPtr& st : node.stmts) {
            CollectStmtWrites(*st, out, out_arrays);
          }
        } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
          CollectLvalWrites(node.lhs, out, out_arrays);
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          CollectStmtWrites(*node.then_branch, out, out_arrays);
          if (node.else_branch != nullptr) {
            CollectStmtWrites(*node.else_branch, out, out_arrays);
          }
        } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          for (const ir::CaseIrItem& ci : node.items) {
            CollectStmtWrites(*ci.body, out, out_arrays);
          }
        } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
          for (const ir::IrStmtPtr& st : node.init) {
            CollectStmtWrites(*st, out, out_arrays);
          }
          for (const ir::IrStmtPtr& st : node.step) {
            CollectStmtWrites(*st, out, out_arrays);
          }
          CollectStmtWrites(*node.body, out, out_arrays);
        } else if constexpr (std::is_same_v<T, ir::WhileIrStmt> ||
                             std::is_same_v<T, ir::RepeatIrStmt> ||
                             std::is_same_v<T, ir::ForeverIrStmt> ||
                             std::is_same_v<T, ir::DelayIrStmt> ||
                             std::is_same_v<T, ir::EventWaitIrStmt>) {
          CollectStmtWrites(*node.body, out, out_arrays);
        }
      },
      s.node);
}

}  // namespace svpp::frontend::detail
