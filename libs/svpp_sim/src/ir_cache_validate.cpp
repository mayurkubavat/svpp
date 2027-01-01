// =============================================================================
// svpp_sim/src/ir_cache_validate.cpp — Post-Load Template & Slot Validation
// =============================================================================

/// @file ir_cache_validate.cpp
/// @brief Exhaustive post-deserialization bounds and tag validation for `.ircache` v8
///        `ProcessTemplate` tables, tagged signal/array slots, processes, and subprograms.

#include <fmt/format.h>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <unordered_set>

#include "ir_cache_internal.hpp"

namespace svpp::sim::ir_cache_detail {

namespace {

template <class... Ts>
struct Overloaded : Ts... {
  using Ts::operator()...;
};
template <class... Ts>
Overloaded(Ts...) -> Overloaded<Ts...>;

struct TemplateSlotValidator {
  const ir::SimDesign& d;
  const std::unordered_set<uint32_t>* allowed_sigs = nullptr;
  const std::unordered_set<uint32_t>* allowed_arrs = nullptr;
  bool ok = true;

  void CheckSig(SignalId s) noexcept {
    if (!ok || !s.IsValid()) {
      return;
    }
    if (ir::IsTemplateSignalSlot(s)) {
      if (allowed_sigs == nullptr || !allowed_sigs->contains(ir::TemplateSignalSlotIndex(s))) {
        ok = false;
      }
      return;
    }
    if (s.Index() >= d.signals.size()) {
      ok = false;
    }
  }

  void CheckArr(ArrayId a) noexcept {
    if (!ok || !a.IsValid()) {
      return;
    }
    if (ir::IsTemplateArraySlot(a)) {
      if (allowed_arrs == nullptr || !allowed_arrs->contains(ir::TemplateArraySlotIndex(a))) {
        ok = false;
      }
      return;
    }
    if (a.Index() >= d.arrays.size()) {
      ok = false;
    }
  }

  void WalkSlice(const ir::BitSliceTarget* sl, uint32_t depth) noexcept {
    for (const ir::BitSliceTarget* cur = sl; ok && cur != nullptr; cur = cur->parent.get()) {
      WalkExpr(cur->lsb_expr.get(), depth + 1u);
    }
  }

  void WalkLval(const ir::IrLvalue& lv, uint32_t depth) noexcept {
    if (!ok || depth > kMaxCacheDepth) {
      ok = false;
      return;
    }
    std::visit(Overloaded{
                   [&](const ir::SignalLval& t) {
                     CheckSig(t.signal);
                     WalkSlice(t.slice.get(), depth);
                     if (t.clocking != nullptr && t.clocking->net_id.IsValid()) {
                       if (t.clocking->net_id.Index() >= d.nets.size() ||
                           !t.clocking->net_driver.IsValid() ||
                           t.clocking->net_driver.Index() >=
                               d.nets[t.clocking->net_id.Index()].drivers.size()) {
                         ok = false;
                       }
                     }
                   },
                   [&](const std::unique_ptr<ir::ArrayLval>& t) {
                     if (!t) {
                       return;
                     }
                     CheckArr(t->array);
                     for (const auto& i : t->indices) {
                       WalkExpr(i.get(), depth + 1u);
                     }
                     WalkSlice(t->slice.get(), depth);
                   },
                   [&](const ir::LocalLval& t) { WalkSlice(t.slice.get(), depth); },
                   [&](const ir::ConcatLval& t) {
                     for (const auto& p : t.parts) {
                       WalkLval(p, depth + 1u);
                     }
                   },
                   [&](const std::unique_ptr<ir::HvlIndexLval>& t) {
                     if (!t) {
                       return;
                     }
                     CheckSig(t->handle_sig);
                     WalkExpr(t->handle_expr.get(), depth + 1u);
                     WalkExpr(t->key_expr.get(), depth + 1u);
                     WalkSlice(t->slice.get(), depth);
                   },
                   [&](const std::unique_ptr<ir::ObjFieldLval>& t) {
                     if (!t) {
                       return;
                     }
                     WalkExpr(t->obj_expr.get(), depth + 1u);
                     WalkSlice(t->slice.get(), depth);
                   },
                   [&](const ir::ArrayRefLval& t) { CheckArr(t.array); },
                   [&](const std::unique_ptr<ir::StreamLval>& t) {
                     if (!t) {
                       return;
                     }
                     WalkExpr(t->slice_size_expr.get(), depth + 1u);
                     for (const auto& it : t->items) {
                       CheckArr(it.fixed_array);
                       if (it.lval) {
                         WalkLval(*it.lval, depth + 1u);
                       }
                     }
                   },
               },
               lv.target);
  }

  void WalkArgs(const std::vector<ir::IrExprPtr>& args,
                const std::vector<std::optional<ir::IrLvalue>>& lvals, uint32_t depth) noexcept {
    for (const auto& a : args) {
      WalkExpr(a.get(), depth + 1u);
    }
    for (const auto& lv : lvals) {
      if (lv.has_value()) {
        WalkLval(*lv, depth + 1u);
      }
    }
  }

  void WalkRandomize(const ir::RandomizeIrExpr& n, uint32_t depth) noexcept {
    WalkExpr(n.receiver.get(), depth + 1u);
    for (const auto& lv : n.std_targets) {
      WalkLval(lv, depth + 1u);
    }
    for (const auto& [k, e] : n.captured_state) {
      (void)k;
      WalkExpr(e.get(), depth + 1u);
    }
  }

  void WalkExpr(const ir::IrExpr* expr, uint32_t depth) noexcept {
    if (!ok || expr == nullptr) {
      return;
    }
    if (depth > kMaxCacheDepth) {
      ok = false;
      return;
    }
    std::visit(
        Overloaded{
            [&](const ir::SignalReadExpr& n) { CheckSig(n.signal); },
            [&](const ir::ArrayReadExpr& n) {
              CheckArr(n.array);
              for (const auto& i : n.indices) {
                WalkExpr(i.get(), depth + 1u);
              }
            },
            [&](const ir::AssignmentIrExpr& n) {
              if (n.lhs) {
                WalkLval(*n.lhs, depth + 1u);
              }
              WalkExpr(n.rhs.get(), depth + 1u);
            },
            [&](const ir::UnaryIrExpr& n) {
              WalkExpr(n.operand.get(), depth + 1u);
              if (n.incdec_lval) {
                WalkLval(*n.incdec_lval, depth + 1u);
              }
            },
            [&](const ir::BinaryIrExpr& n) {
              WalkExpr(n.lhs.get(), depth + 1u);
              WalkExpr(n.rhs.get(), depth + 1u);
            },
            [&](const ir::TernaryIrExpr& n) {
              WalkExpr(n.cond.get(), depth + 1u);
              WalkExpr(n.then_expr.get(), depth + 1u);
              WalkExpr(n.else_expr.get(), depth + 1u);
            },
            [&](const ir::ConcatIrExpr& n) {
              for (const auto& p : n.parts) {
                WalkExpr(p.get(), depth + 1u);
              }
            },
            [&](const ir::ReplicateIrExpr& n) {
              WalkExpr(n.dyn_count.get(), depth + 1u);
              for (const auto& p : n.parts) {
                WalkExpr(p.get(), depth + 1u);
              }
            },
            [&](const ir::SliceIrExpr& n) {
              WalkExpr(n.base.get(), depth + 1u);
              WalkExpr(n.lsb_expr.get(), depth + 1u);
            },
            [&](const ir::CastIrExpr& n) { WalkExpr(n.operand.get(), depth + 1u); },
            [&](const ir::SysFuncIrExpr& n) {
              CheckArr(n.array_target);
              CheckSig(n.clock_sig);
              WalkArgs(n.args, n.arg_lvals, depth);
            },
            [&](const ir::FuncCallIrExpr& n) { WalkArgs(n.args, n.arg_lvals, depth); },
            [&](const std::unique_ptr<ir::HvlNewIrExpr>& n) {
              if (!n) {
                return;
              }
              WalkExpr(n->size_or_bound.get(), depth + 1u);
              for (const auto& a : n->args) {
                WalkExpr(a.get(), depth + 1u);
              }
            },
            [&](const std::unique_ptr<ir::HvlMethodCallIrExpr>& n) {
              if (!n) {
                return;
              }
              if (n->static_subprogram_id.has_value() &&
                  *n->static_subprogram_id >= d.subprograms.size()) {
                ok = false;
                return;
              }
              WalkExpr(n->receiver.get(), depth + 1u);
              WalkArgs(n->args, n->arg_lvals, depth);
            },
            [&](const ir::HvlIndexReadIrExpr& n) {
              CheckSig(n.handle_sig);
              WalkExpr(n.handle_expr.get(), depth + 1u);
              WalkExpr(n.key_expr.get(), depth + 1u);
            },
            [&](const ir::ObjFieldReadIrExpr& n) { WalkExpr(n.obj_expr.get(), depth + 1u); },
            [&](const ir::ScopeArrayIndexIrExpr& n) { WalkExpr(n.index_expr.get(), depth + 1u); },
            [&](const std::unique_ptr<ir::RandomizeIrExpr>& n) {
              if (n) {
                WalkRandomize(*n, depth);
              }
            },
            [&](const ir::CrvModeIrExpr& n) { WalkExpr(n.obj_expr.get(), depth + 1u); },
            [&](const ir::StreamIrExpr& n) {
              WalkExpr(n.slice_size_expr.get(), depth + 1u);
              for (const auto& it : n.items) {
                CheckArr(it.fixed_array);
                WalkExpr(it.expr.get(), depth + 1u);
              }
            },
            [&](const ir::ArrayMethodIrExpr& n) {
              CheckArr(n.fixed_array);
              WalkExpr(n.collection_expr.get(), depth + 1u);
              WalkExpr(n.with_expr.get(), depth + 1u);
            },
            [&](const std::unique_ptr<ir::CollectionLitIrExpr>& n) {
              if (n) {
                for (const auto& e : n->elems) {
                  WalkExpr(e.get(), depth + 1u);
                }
              }
            },
            [&](const ir::InsideIrExpr& n) {
              WalkExpr(n.value.get(), depth + 1u);
              for (const auto& r : n.ranges) {
                WalkExpr(r.low.get(), depth + 1u);
                WalkExpr(r.high.get(), depth + 1u);
              }
            },
            [&](const auto&) {},
        },
        expr->node);
  }

  void WalkStmt(const ir::IrStmt* stmt, uint32_t depth) noexcept {
    if (!ok || stmt == nullptr) {
      return;
    }
    if (depth > kMaxCacheDepth) {
      ok = false;
      return;
    }
    std::visit(Overloaded{
                   [&](const ir::BlockIrStmt& n) {
                     for (const auto& s : n.stmts) {
                       WalkStmt(s.get(), depth + 1u);
                     }
                   },
                   [&](const ir::AssignIrStmt& n) {
                     WalkLval(n.lhs, depth + 1u);
                     WalkExpr(n.rhs.get(), depth + 1u);
                     if (n.intra) {
                       CheckSig(n.intra->cycle_clk);
                       WalkExpr(n.intra->delay.get(), depth + 1u);
                       WalkExpr(n.intra->cycle_delay.get(), depth + 1u);
                     }
                   },
                   [&](const ir::ForceReleaseIrStmt& n) {
                     CheckSig(n.signal);
                     WalkSlice(n.slice.get(), depth);
                     WalkExpr(n.rhs.get(), depth + 1u);
                     for (SignalId rs : n.rhs_reads) {
                       CheckSig(rs);
                     }
                   },
                   [&](const ir::IfIrStmt& n) {
                     WalkExpr(n.cond.get(), depth + 1u);
                     WalkStmt(n.then_branch.get(), depth + 1u);
                     WalkStmt(n.else_branch.get(), depth + 1u);
                   },
                   [&](const ir::CaseIrStmt& n) {
                     WalkExpr(n.selector.get(), depth + 1u);
                     for (const auto& it : n.items) {
                       for (const auto& p : it.patterns) {
                         WalkExpr(p.get(), depth + 1u);
                       }
                       WalkStmt(it.body.get(), depth + 1u);
                     }
                   },
                   [&](const ir::ForIrStmt& n) {
                     for (const auto& s : n.init) {
                       WalkStmt(s.get(), depth + 1u);
                     }
                     WalkExpr(n.cond.get(), depth + 1u);
                     for (const auto& s : n.step) {
                       WalkStmt(s.get(), depth + 1u);
                     }
                     WalkStmt(n.body.get(), depth + 1u);
                   },
                   [&](const ir::WhileIrStmt& n) {
                     WalkExpr(n.cond.get(), depth + 1u);
                     WalkStmt(n.body.get(), depth + 1u);
                   },
                   [&](const ir::WaitCondIrStmt& n) {
                     WalkExpr(n.cond.get(), depth + 1u);
                     WalkStmt(n.body.get(), depth + 1u);
                   },
                   [&](const ir::RepeatIrStmt& n) {
                     WalkExpr(n.count.get(), depth + 1u);
                     WalkStmt(n.body.get(), depth + 1u);
                   },
                   [&](const ir::ForeverIrStmt& n) { WalkStmt(n.body.get(), depth + 1u); },
                   [&](const ir::WaitEventHandleIrStmt& n) {
                     CheckSig(n.event_sig);
                     WalkStmt(n.body.get(), depth + 1u);
                   },
                   [&](const ir::DelayIrStmt& n) {
                     WalkExpr(n.delay.get(), depth + 1u);
                     WalkStmt(n.body.get(), depth + 1u);
                   },
                   [&](const ir::EventWaitIrStmt& n) {
                     for (const auto& ev : n.events) {
                       CheckSig(ev.signal);
                       WalkExpr(ev.iff_expr.get(), depth + 1u);
                     }
                     for (ArrayId aid : n.array_events) {
                       if (!aid.IsValid()) {
                         ok = false;
                       } else {
                         CheckArr(aid);
                       }
                     }
                     for (const auto& de : n.dynamic_events) {
                       WalkExpr(de.target_expr.get(), depth + 1u);
                       WalkExpr(de.iff_expr.get(), depth + 1u);
                     }
                     WalkStmt(n.body.get(), depth + 1u);
                   },
                   [&](const ir::TaskCallIrStmt& n) { WalkArgs(n.args, n.arg_lvals, depth); },
                   [&](const ir::ReturnIrStmt& n) { WalkExpr(n.value.get(), depth + 1u); },
                   [&](const ir::DisplayIrStmt& n) {
                     for (const auto& a : n.args) {
                       WalkExpr(a.get(), depth + 1u);
                     }
                   },
                   [&](const ir::TimeSysTaskIrStmt& n) {
                     for (const auto& a : n.args) {
                       WalkExpr(a.get(), depth + 1u);
                     }
                   },
                   [&](const ir::ReadMemIrStmt& n) {
                     CheckArr(n.array);
                     WalkExpr(n.filename_expr.get(), depth + 1u);
                     WalkExpr(n.start_expr.get(), depth + 1u);
                     WalkExpr(n.finish_expr.get(), depth + 1u);
                   },
                   [&](const ir::FinishIrStmt& n) { WalkExpr(n.diag_level.get(), depth + 1u); },
                   [&](const std::unique_ptr<ir::AssertIrStmt>& n) {
                     if (!n) {
                       return;
                     }
                     WalkExpr(n->cond.get(), depth + 1u);
                     WalkStmt(n->pass_stmt.get(), depth + 1u);
                     WalkStmt(n->fail_stmt.get(), depth + 1u);
                   },
                   [&](const ir::AssertControlIrStmt& n) {
                     WalkExpr(n.control_type.get(), depth + 1u);
                     WalkExpr(n.assertion_type.get(), depth + 1u);
                     WalkExpr(n.directive_type.get(), depth + 1u);
                     WalkExpr(n.levels.get(), depth + 1u);
                   },
                   [&](const ir::ExpectIrStmt& n) {
                     WalkStmt(n.pass_stmt.get(), depth + 1u);
                     WalkStmt(n.fail_stmt.get(), depth + 1u);
                   },
                   [&](const ir::ForkIrStmt& n) {
                     for (const auto& b : n.branches) {
                       WalkStmt(b.get(), depth + 1u);
                     }
                   },
                   [&](const std::unique_ptr<ir::CastIrStmt>& n) {
                     if (!n) {
                       return;
                     }
                     WalkLval(n->dest, depth + 1u);
                     WalkExpr(n->src.get(), depth + 1u);
                   },
                   [&](const ir::FileIoIrStmt& n) {
                     CheckArr(n.array_target);
                     WalkExpr(n.fd_expr.get(), depth + 1u);
                     WalkArgs(n.args, n.arg_lvals, depth);
                   },
                   [&](const ir::TriggerEventIrStmt& n) {
                     CheckSig(n.event_sig);
                     WalkExpr(n.event_expr.get(), depth + 1u);
                     WalkExpr(n.delay.get(), depth + 1u);
                   },
                   [&](const ir::WaitOrderIrStmt& n) {
                     for (const auto& e : n.events) {
                       WalkExpr(e.get(), depth + 1u);
                     }
                     WalkStmt(n.pass_stmt.get(), depth + 1u);
                     WalkStmt(n.fail_stmt.get(), depth + 1u);
                   },
                   [&](const std::unique_ptr<ir::HvlMethodCallIrStmt>& n) {
                     if (!n) {
                       return;
                     }
                     if (n->static_subprogram_id.has_value() &&
                         *n->static_subprogram_id >= d.subprograms.size()) {
                       ok = false;
                       return;
                     }
                     WalkExpr(n->receiver.get(), depth + 1u);
                     if (n->receiver_lval) {
                       WalkLval(*n->receiver_lval, depth + 1u);
                     }
                     WalkArgs(n->args, n->arg_lvals, depth);
                   },
                   [&](const ir::CycleDelayIrStmt& n) {
                     CheckSig(n.clock_sig);
                     WalkExpr(n.cycles.get(), depth + 1u);
                     WalkStmt(n.body.get(), depth + 1u);
                   },
                   [&](const ir::RandomizeIrStmt& n) {
                     if (n.expr) {
                       WalkRandomize(*n.expr, depth);
                     }
                   },
                   [&](const ir::CrvModeIrStmt& n) {
                     WalkExpr(n.obj_expr.get(), depth + 1u);
                     WalkExpr(n.value_expr.get(), depth + 1u);
                   },
                   [&](const ir::CovDbIrStmt& n) { WalkExpr(n.path_expr.get(), depth + 1u); },
                   [&](const ir::ArrayMethodIrStmt& n) {
                     CheckArr(n.fixed_array);
                     WalkExpr(n.collection_expr.get(), depth + 1u);
                     WalkExpr(n.with_expr.get(), depth + 1u);
                   },
                   [&](const ir::DumpControlIrStmt& n) {
                     WalkExpr(n.path_or_stream_expr.get(), depth + 1u);
                     WalkExpr(n.level_or_limit_or_id_expr.get(), depth + 1u);
                     WalkExpr(n.label_or_status_expr.get(), depth + 1u);
                   },
                   [&](const ir::HdlXmrOpIrStmt& n) {
                     if (n.caller_scope.IsValid() && n.caller_scope.Index() >= d.scopes.size()) {
                       ok = false;
                     }
                     WalkExpr(n.arg0.get(), depth + 1u);
                     WalkExpr(n.arg1.get(), depth + 1u);
                   },
                   [&](const auto&) {},
               },
               stmt->node);
  }

  void WalkSvaSeq(const ir::SvaSeqNode* seq, uint32_t depth) noexcept {
    if (!ok || seq == nullptr) {
      return;
    }
    if (depth > kMaxCacheDepth) {
      ok = false;
      return;
    }
    CheckSig(seq->clock.sig);
    WalkExpr(seq->expr.get(), depth + 1u);
    WalkSvaSeq(seq->lhs.get(), depth + 1u);
    WalkSvaSeq(seq->rhs.get(), depth + 1u);
    for (const auto& mi : seq->match_items) {
      WalkExpr(mi.rhs.get(), depth + 1u);
      WalkStmt(mi.call_stmt.get(), depth + 1u);
    }
  }

  void WalkSvaProp(const ir::SvaPropNode* prop, uint32_t depth) noexcept {
    if (!ok || prop == nullptr) {
      return;
    }
    if (depth > kMaxCacheDepth) {
      ok = false;
      return;
    }
    CheckSig(prop->clock.sig);
    WalkSvaSeq(prop->seq.get(), depth + 1u);
    WalkExpr(prop->cond.get(), depth + 1u);
    WalkSvaProp(prop->lhs.get(), depth + 1u);
    WalkSvaProp(prop->rhs.get(), depth + 1u);
  }
};

}  // namespace

Status ValidateDeserializedTemplateSlots(const ir::SimDesign& d) {
  auto valid_hvl = [](ir::HvlKind k) noexcept { return static_cast<uint8_t>(k) <= kMaxHvlKindRaw; };
  for (const ir::SimSignal& s : d.signals) {
    if (!valid_hvl(s.hvl_kind) || !valid_hvl(s.hvl_elem_kind) ||
        !std::ranges::all_of(s.embedded_handle_kinds, valid_hvl)) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "signal HvlKind out of range in IR cache"));
    }
    if (s.embedded_handle_kinds.size() > s.embedded_handle_offsets.size()) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "signal embedded_handle_kinds exceeds offsets in IR cache"));
    }
    const uint64_t bound_w = (s.hvl_kind != ir::HvlKind::kNone) ? s.hvl_elem_width : s.width;
    for (uint32_t off : s.embedded_handle_offsets) {
      if (static_cast<uint64_t>(off) + 64u > bound_w) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "signal embedded_handle_offset out of bounds in IR cache"));
      }
    }
  }
  for (const ir::SimArray& a : d.arrays) {
    if (!valid_hvl(a.hvl_elem_kind)) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "array hvl_elem_kind out of range in IR cache"));
    }
  }
  for (const ir::SimScope& sc : d.scopes) {
    for (SignalId sid : sc.template_sig_table) {
      if (sid.IsValid() && (ir::IsTemplateSignalSlot(sid) || sid.Index() >= d.signals.size())) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "template_sig_table signal out of bounds in IR cache"));
      }
    }
    for (ArrayId aid : sc.template_arr_table) {
      if (aid.IsValid() && (ir::IsTemplateArraySlot(aid) || aid.Index() >= d.arrays.size())) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "template_arr_table array out of bounds in IR cache"));
      }
    }
  }
  for (const ir::ProcessTemplate& tmpl : d.process_templates) {
    std::unordered_set<uint32_t> sig_slots;
    sig_slots.reserve(tmpl.sig_slots.size());
    for (const auto& m : tmpl.sig_slots) {
      sig_slots.insert(m.slot);
    }
    std::unordered_set<uint32_t> arr_slots;
    arr_slots.reserve(tmpl.arr_slots.size());
    for (const auto& m : tmpl.arr_slots) {
      arr_slots.insert(m.slot);
    }
    TemplateSlotValidator v{.d = d, .allowed_sigs = &sig_slots, .allowed_arrs = &arr_slots};
    v.WalkStmt(tmpl.body.get(), 0u);
    v.WalkExpr(tmpl.cont_rhs.get(), 0u);
    if (!v.ok) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "process template IR references invalid or undeclared slot"));
    }
  }
  TemplateSlotValidator plain_v{.d = d};
  for (const ir::SimProcess& p : d.processes) {
    if (p.template_id.IsValid()) {
      if (p.template_id.Index() >= d.process_templates.size() || !p.scope.IsValid() ||
          p.scope.Index() >= d.scopes.size()) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "process template_id or scope out of bounds in IR cache"));
      }
      const auto& tmpl = d.process_templates[p.template_id.Index()];
      const auto& sc = d.scopes[p.scope.Index()];
      auto bad_s = [&](uint32_t s) {
        return s >= sc.template_sig_table.size() || !sc.template_sig_table[s].IsValid();
      };
      auto bad_a = [&](uint32_t a) {
        return a >= sc.template_arr_table.size() || !sc.template_arr_table[a].IsValid();
      };
      if ((tmpl.cont_net_width > 0u && bad_s(tmpl.cont_net_target_slot)) ||
          std::ranges::any_of(tmpl.sig_slots, [&](const auto& m) { return bad_s(m.slot); }) ||
          std::ranges::any_of(tmpl.arr_slots, [&](const auto& m) { return bad_a(m.slot); }) ||
          std::ranges::any_of(tmpl.read_sig_slots, bad_s) ||
          std::ranges::any_of(tmpl.write_sig_slots, bad_s) ||
          std::ranges::any_of(tmpl.read_arr_slots, bad_a) ||
          std::ranges::any_of(tmpl.write_arr_slots, bad_a)) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "process template slot invalid or OOB in IR cache"));
      }
    }
    plain_v.WalkStmt(p.body.get(), 0u);
    plain_v.WalkExpr(p.cont_rhs.get(), 0u);
    for (const auto& ev : p.sensitivity) {
      plain_v.CheckSig(ev.signal);
      plain_v.WalkExpr(ev.iff_expr.get(), 0u);
    }
    for (SignalId sid : p.read_signals) {
      plain_v.CheckSig(sid);
    }
    for (SignalId sid : p.write_signals) {
      plain_v.CheckSig(sid);
    }
    for (ArrayId aid : p.read_arrays) {
      plain_v.CheckArr(aid);
    }
    if (p.gate_spec.has_value()) {
      plain_v.WalkExpr(p.gate_spec->data_expr.get(), 0u);
      plain_v.WalkExpr(p.gate_spec->ctrl_expr.get(), 0u);
      for (const auto& ex : p.gate_spec->extra_inputs) {
        plain_v.WalkExpr(ex.get(), 0u);
      }
      if (p.gate_spec->direct_target.has_value()) {
        plain_v.WalkLval(*p.gate_spec->direct_target, 0u);
      }
    }
    if (!plain_v.ok) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "tagged template slot or OOB ID in non-templated process"));
    }
  }
  for (const ir::SimSubprogram& sub : d.subprograms) {
    for (const auto& st : sub.body) {
      plain_v.WalkStmt(st.get(), 0u);
    }
    if (!plain_v.ok) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "tagged template slot or OOB ID in subprogram"));
    }
  }
  for (const ir::SimClockingBlock& cb : d.clockings) {
    plain_v.CheckSig(cb.clock_sig);
    plain_v.WalkExpr(cb.iff_expr.get(), 0u);
    for (const auto& [k, sid] : cb.signals) { (void)k; plain_v.CheckSig(sid); }
    for (const auto& [k, aid] : cb.arrays) { (void)k; if (!aid.IsValid()) plain_v.ok = false; else plain_v.CheckArr(aid); }
    for (const auto& [k, nd] : cb.output_net_drivers) {
      (void)k;
      if (!nd.first.IsValid() || nd.first.Index() >= d.nets.size() || !nd.second.IsValid() ||
          nd.second.Index() >= d.nets[nd.first.Index()].drivers.size()) plain_v.ok = false;
    }
    if (!plain_v.ok)
      return std::unexpected(Error::Make(ErrorCode::kIo, "tagged template slot or OOB ID in clocking block"));
  }
  for (const ir::SimCovergroup& cg : d.covergroups) {
    for (const auto& ev : cg.event_sensitivity) {
      plain_v.CheckSig(ev.signal);
      plain_v.WalkExpr(ev.iff_expr.get(), 0u);
    }
    for (const auto& cp : cg.runtime_coverpoints) {
      plain_v.WalkExpr(cp.expr.get(), 0u);
      plain_v.WalkExpr(cp.iff_expr.get(), 0u);
      for (const auto& biff : cp.bin_iff_exprs) {
        plain_v.WalkExpr(biff.get(), 0u);
      }
    }
    for (const auto& cr : cg.runtime_crosses) {
      plain_v.WalkExpr(cr.iff_expr.get(), 0u);
      for (const auto& biff : cr.bin_iff_exprs) {
        plain_v.WalkExpr(biff.get(), 0u);
      }
    }
    if (!plain_v.ok) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "tagged template slot or OOB ID in covergroup"));
    }
  }
  for (const ir::SimConcurrentAssert& a : d.assertions) {
    plain_v.CheckSig(a.clock_sig);
    for (const auto& ec : a.extra_clocks) {
      plain_v.CheckSig(ec.sig);
    }
    plain_v.WalkExpr(a.disable_iff.get(), 0u);
    for (SignalId sid : a.disable_signals) {
      plain_v.CheckSig(sid);
    }
    for (SignalId sid : a.async_abort_signals) {
      plain_v.CheckSig(sid);
    }
    for (const auto& st : a.antecedent) {
      plain_v.WalkExpr(st.expr.get(), 0u);
    }
    for (const auto& st : a.consequent) {
      plain_v.WalkExpr(st.expr.get(), 0u);
    }
    plain_v.WalkSvaProp(a.root_prop.get(), 0u);
    plain_v.WalkSvaSeq(a.event_sequence.get(), 0u);
    plain_v.WalkStmt(a.pass_stmt.get(), 0u);
    plain_v.WalkStmt(a.fail_stmt.get(), 0u);
    if (!plain_v.ok) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "tagged template slot or OOB ID in concurrent assertion"));
    }
  }
  return ValidateDeserializedGlsAndGateSwitch(d);
}

Status WriteIrCacheFileAtomic(const std::filesystem::path& path, std::span<const uint8_t> header,
                              std::span<const uint8_t> payload) {
  std::error_code ec;
  if (path.has_parent_path()) {
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo, fmt::format("failed to create IR cache parent directory '{}': {}",
                                      path.parent_path().string(), ec.message())));
    }
  }
  static std::atomic<uint64_t> tmp_seq{0u};
  const uint64_t seq = tmp_seq.fetch_add(1u, std::memory_order_relaxed);
#ifdef _WIN32
  const auto pid = static_cast<uint64_t>(::_getpid());
#else
  const auto pid = static_cast<uint64_t>(::getpid());
#endif
  std::filesystem::path tmp_path = path;
  tmp_path += fmt::format(".tmp.{}.{}", pid, seq);
  auto io_err = [](std::string_view verb, const std::filesystem::path& p, int err) {
    return Error::Make(ErrorCode::kIo,
                       err != 0 ? fmt::format("{} '{}': {}", verb, p.string(), std::strerror(err))
                                : fmt::format("{} '{}'", verb, p.string()));
  };
  {
    errno = 0;
    std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
      return std::unexpected(io_err("failed to open IR cache", tmp_path, errno));
    }
    auto write_span = [&](std::span<const uint8_t> sp) {
      if (!sp.empty()) {
        ofs.write(reinterpret_cast<const char*>(sp.data()), static_cast<std::streamsize>(sp.size()));
      }
    };
    write_span(header);
    write_span(payload);
    ofs.flush();
    const bool write_ok = ofs.good();
    const int write_err = errno;
    ofs.close();
    if (!write_ok || ofs.fail()) {
      std::filesystem::remove(tmp_path, ec);
      return std::unexpected(io_err("failed writing IR cache", path, write_err));
    }
  }
  ec.clear();
  std::filesystem::rename(tmp_path, path, ec);
#ifdef _WIN32
  if (ec) {
    std::error_code rm_ec;
    std::filesystem::remove(path, rm_ec);
    ec.clear();
    std::filesystem::rename(tmp_path, path, ec);
  }
#endif
  if (ec) {
    std::error_code rm_ec;
    std::filesystem::remove(tmp_path, rm_ec);
    return std::unexpected(Error::Make(
        ErrorCode::kIo,
        fmt::format("failed atomically installing IR cache '{}': {}", path.string(), ec.message())));
  }
  return OkStatus();
}

}  // namespace svpp::sim::ir_cache_detail
