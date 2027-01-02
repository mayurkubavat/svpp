// =============================================================================
// svpp_sim/src/kernel_template_bc_build.cpp — Bytecode Eligibility, Binder &
//                                             Standalone Per-Process Fallback
// =============================================================================

/// @file kernel_template_bc_build.cpp
/// @brief Implements extended bytecode eligibility certification (supporting
///        `>64b -> <=64b` signal slices, pure `SysFuncIrExpr`, `InsideIrExpr`,
///        and fixed `ArrayReadExpr`), per-instance signal/wide/array binding,
///        and `TemplateBytecodeRuntime::Build` with standalone fallback.

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <span>
#include <type_traits>
#include <variant>
#include <vector>

#include "kernel_fastpath_4s.hpp"
#include "kernel_template_bc.hpp"
#include "kernel_template_bc_internal.hpp"

namespace svpp::sim::detail {

namespace {

struct BcCheckCtx {
  const ir::SimDesign& design;
  const std::vector<bool>& forced_sigs;
  const std::vector<ir::LocalSlotMeta>& locals;
  std::span<const SignalId> sig_map;
  std::span<const ArrayId> arr_map;
};

[[nodiscard]] bool IsBcNarrowSignal(const BcCheckCtx& fc, SignalId sig,
                                    bool for_write = false) noexcept {
  sig = ir::ResolveTemplateSignal(sig, fc.sig_map);
  if (!sig.IsValid() || sig.Index() >= fc.design.signals.size()) return false;
  if (sig.Index() < fc.forced_sigs.size() && fc.forced_sigs[sig.Index()]) return false;
  const ir::SimSignal& s = fc.design.signals[sig.Index()];
  if (s.hvl_kind != ir::HvlKind::kNone || !s.embedded_handle_offsets.empty() || s.is_real ||
      s.width == 0u || s.width > 64u) {
    return false;
  }
  return !(for_write && s.backing_net.IsValid());
}

[[nodiscard]] bool IsBcWideReadSignal(const BcCheckCtx& fc, SignalId sig) noexcept {
  sig = ir::ResolveTemplateSignal(sig, fc.sig_map);
  if (!sig.IsValid() || sig.Index() >= fc.design.signals.size()) return false;
  if (sig.Index() < fc.forced_sigs.size() && fc.forced_sigs[sig.Index()]) return false;
  const ir::SimSignal& s = fc.design.signals[sig.Index()];
  return s.hvl_kind == ir::HvlKind::kNone && s.embedded_handle_offsets.empty() && !s.is_real &&
         s.width > 64u;
}

[[nodiscard]] bool IsBcContNetTarget(const ir::SimDesign& design,
                                     const std::vector<bool>& forced_sigs,
                                     const ir::NetDriverTarget& nt) noexcept {
  if (!nt.net.IsValid() || nt.net.Index() >= design.nets.size() || nt.width == 0u ||
      nt.width > 64u) {
    return false;
  }
  const ir::SimNet& net = design.nets[nt.net.Index()];
  if (net.is_real || !net.signal.IsValid() || net.signal.Index() >= design.signals.size()) {
    return false;
  }
  if (net.signal.Index() < forced_sigs.size() && forced_sigs[net.signal.Index()]) return false;
  const ir::SimSignal& s = design.signals[net.signal.Index()];
  return s.hvl_kind == ir::HvlKind::kNone && !s.is_real;
}

[[nodiscard]] bool IsStaticBcBitSlice(const ir::BitSliceTarget& slice) noexcept {
  size_t depth = 0u;
  for (const ir::BitSliceTarget* cur = &slice; cur != nullptr; cur = cur->parent.get()) {
    if (++depth > 64u || cur->lsb_expr != nullptr || cur->width == 0u || cur->width > 64u) {
      return false;
    }
  }
  return depth > 0u;
}

[[nodiscard]] bool IsConstSliceIndexExpr(const ir::IrExpr* expr) noexcept {
  if (expr == nullptr) return true;
  const auto* ce = std::get_if<ir::ConstExpr>(&expr->node);
  return ce != nullptr && !ce->is_unsized_fill && !ce->is_real && ce->value.IsKnown() &&
         ce->value.Width() >= 1u && ce->value.Width() <= 64u;
}

[[nodiscard]] uint32_t CheckBcExpr(const BcCheckCtx& fc, const ir::IrExpr& expr) noexcept;

[[nodiscard]] bool CheckBcWideSignalSlice(const BcCheckCtx& fc,
                                          const ir::SliceIrExpr& outer) noexcept {
  if (outer.tag_check != nullptr || outer.is_real || outer.is_string ||
      outer.hvl_kind != ir::HvlKind::kNone || outer.width == 0u || outer.width > 64u ||
      outer.base == nullptr) {
    return false;
  }
  const ir::IrExpr* cur_base = outer.base.get();
  size_t depth = 1u;
  while (cur_base != nullptr && cur_base->node.index() == kExprIdx<ir::SliceIrExpr>) {
    if (++depth > 16u) return false;
    const auto& st = std::get<ir::SliceIrExpr>(cur_base->node);
    if (st.tag_check != nullptr || st.is_real || st.is_string ||
        st.hvl_kind != ir::HvlKind::kNone || st.width == 0u || st.four_state != outer.four_state ||
        !IsConstSliceIndexExpr(st.lsb_expr.get())) {
      return false;
    }
    cur_base = st.base.get();
  }
  if (cur_base == nullptr || cur_base->node.index() != kExprIdx<ir::SignalReadExpr>) {
    return false;
  }
  const auto& sr = std::get<ir::SignalReadExpr>(cur_base->node);
  if (!IsBcWideReadSignal(fc, sr.signal)) return false;
  if (outer.lsb_expr != nullptr && CheckBcExpr(fc, *outer.lsb_expr) == 0u) return false;
  return true;
}

[[nodiscard]] uint32_t CheckBcExpr(const BcCheckCtx& fc, const ir::IrExpr& expr) noexcept {
  return std::visit(
      [&](const auto& node) -> uint32_t {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::ConstExpr>) {
          if (node.is_real) return 0u;
          if (node.is_unsized_fill) {
            return (node.value.Width() >= 1u && node.value.Width() <= 64u) ? 1u : 0u;
          }
          const uint32_t w = node.value.Width();
          return (w >= 1u && w <= 64u) ? w : 0u;
        } else if constexpr (std::is_same_v<T, ir::SignalReadExpr>) {
          const SignalId rs = ir::ResolveTemplateSignal(node.signal, fc.sig_map);
          return IsBcNarrowSignal(fc, rs) ? fc.design.signals[rs.Index()].width : 0u;
        } else if constexpr (std::is_same_v<T, ir::LocalReadExpr>) {
          if (node.width == 0u || node.width > 64u) return 0u;
          if (node.slot < fc.locals.size()) {
            const uint32_t lw = fc.locals[node.slot].width;
            return (lw >= 1u && lw <= 64u) ? lw : 0u;
          }
          return node.width;
        } else if constexpr (std::is_same_v<T, ir::ArrayReadExpr>) {
          const ArrayId ra = ir::ResolveTemplateArray(node.array, fc.arr_map);
          if (!ra.IsValid() || ra.Index() >= fc.design.arrays.size()) return 0u;
          const ir::SimArray& arr = fc.design.arrays[ra.Index()];
          if (arr.hvl_elem_kind != ir::HvlKind::kNone || !arr.embedded_handle_offsets.empty() ||
              arr.elem_is_real || arr.elem_width == 0u || arr.elem_width > 64u ||
              arr.dims.empty() || arr.dims.size() > BcArrReadMeta::kMaxDims ||
              node.indices.size() != arr.dims.size()) {
            return 0u;
          }
          for (const ir::ArrayDimInfo& d : arr.dims) {
            if (d.count == 0u) return 0u;
          }
          for (const ir::IrExprPtr& idx : node.indices) {
            if (idx == nullptr || CheckBcExpr(fc, *idx) == 0u) return 0u;
          }
          return arr.elem_width;
        } else if constexpr (std::is_same_v<T, ir::InsideIrExpr>) {
          if (node.value == nullptr || CheckBcExpr(fc, *node.value) == 0u) return 0u;
          for (const ir::InsideIrRange& r : node.ranges) {
            if (r.is_tol_plus_minus || r.is_tol_plus_pct) return 0u;
            if (r.low != nullptr && CheckBcExpr(fc, *r.low) == 0u) return 0u;
            if (r.high != nullptr && CheckBcExpr(fc, *r.high) == 0u) return 0u;
          }
          return 1u;
        } else if constexpr (std::is_same_v<T, ir::SysFuncIrExpr>) {
          if (node.args.size() != 1u || node.args[0] == nullptr) return 0u;
          const uint32_t aw = CheckBcExpr(fc, *node.args[0]);
          if (aw == 0u) return 0u;
          switch (node.kind) {
            case ir::SysFuncKind::kOneHot:
            case ir::SysFuncKind::kOneHot0:
            case ir::SysFuncKind::kIsUnknown:
              return 1u;
            case ir::SysFuncKind::kCountOnes:
            case ir::SysFuncKind::kClog2:
              return 32u;
            case ir::SysFuncKind::kSigned:
            case ir::SysFuncKind::kUnsigned:
              return aw;
            default:
              return 0u;
          }
        } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
          if (node.op == ir::IrUnaryOp::kPostInc || node.op == ir::IrUnaryOp::kPreInc ||
              node.op == ir::IrUnaryOp::kPostDec || node.op == ir::IrUnaryOp::kPreDec ||
              node.operand == nullptr) {
            return 0u;
          }
          const uint32_t ow = CheckBcExpr(fc, *node.operand);
          if (ow == 0u) return 0u;
          return (node.op == ir::IrUnaryOp::kPlus || node.op == ir::IrUnaryOp::kMinus ||
                  node.op == ir::IrUnaryOp::kBitNot)
                     ? ow
                     : 1u;
        } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
          if (node.op == ir::IrBinaryOp::kDiv || node.op == ir::IrBinaryOp::kMod ||
              node.op == ir::IrBinaryOp::kPow || node.lhs == nullptr || node.rhs == nullptr) {
            return 0u;
          }
          const uint32_t lw = CheckBcExpr(fc, *node.lhs);
          const uint32_t rw = CheckBcExpr(fc, *node.rhs);
          if (lw == 0u || rw == 0u) return 0u;
          switch (node.op) {
            case ir::IrBinaryOp::kLogAnd:
            case ir::IrBinaryOp::kLogOr:
            case ir::IrBinaryOp::kImplies:
            case ir::IrBinaryOp::kIff:
            case ir::IrBinaryOp::kEq:
            case ir::IrBinaryOp::kNeq:
            case ir::IrBinaryOp::kCaseEq:
            case ir::IrBinaryOp::kCaseNeq:
            case ir::IrBinaryOp::kWildEq:
            case ir::IrBinaryOp::kWildNeq:
            case ir::IrBinaryOp::kLt:
            case ir::IrBinaryOp::kLe:
            case ir::IrBinaryOp::kGt:
            case ir::IrBinaryOp::kGe:
              return 1u;
            case ir::IrBinaryOp::kShl:
            case ir::IrBinaryOp::kShr:
            case ir::IrBinaryOp::kAShl:
            case ir::IrBinaryOp::kAShr:
              return lw;
            default:
              return std::max(lw, rw);
          }
        } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
          if (node.cond == nullptr || node.then_expr == nullptr || node.else_expr == nullptr) {
            return 0u;
          }
          const uint32_t cw = CheckBcExpr(fc, *node.cond);
          const uint32_t tw = CheckBcExpr(fc, *node.then_expr);
          const uint32_t ew = CheckBcExpr(fc, *node.else_expr);
          return (cw > 0u && tw > 0u && ew > 0u) ? std::max(tw, ew) : 0u;
        } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
          if (node.tag_check != nullptr || node.is_real || node.is_string ||
              node.hvl_kind != ir::HvlKind::kNone || node.width == 0u || node.width > 64u ||
              node.base == nullptr) {
            return 0u;
          }
          if (CheckBcExpr(fc, *node.base) > 0u) {
            if (node.lsb_expr != nullptr && CheckBcExpr(fc, *node.lsb_expr) == 0u) return 0u;
            return node.width;
          }
          return CheckBcWideSignalSlice(fc, node) ? node.width : 0u;
        } else if constexpr (std::is_same_v<T, ir::ConcatIrExpr>) {
          if (node.parts.empty()) return 0u;
          uint32_t sum = 0u;
          for (const ir::IrExprPtr& p : node.parts) {
            if (p == nullptr) return 0u;
            if (const auto* rep = std::get_if<ir::ReplicateIrExpr>(&p->node);
                rep != nullptr && rep->count == 0u) {
              return 0u;
            }
            const uint32_t pw = CheckBcExpr(fc, *p);
            if (pw == 0u || pw > 64u - sum) return 0u;
            sum += pw;
          }
          return (sum >= 1u && sum <= 64u) ? sum : 0u;
        } else if constexpr (std::is_same_v<T, ir::ReplicateIrExpr>) {
          if (node.dyn_count != nullptr || node.count == 0u || node.count > 64u ||
              node.parts.empty()) {
            return 0u;
          }
          uint32_t unit_w = 0u;
          const uint32_t max_unit = 64u / node.count;
          for (const ir::IrExprPtr& p : node.parts) {
            if (p == nullptr) return 0u;
            const uint32_t pw = CheckBcExpr(fc, *p);
            if (pw == 0u || pw > max_unit - unit_w) return 0u;
            unit_w += pw;
          }
          const uint32_t total = unit_w * node.count;
          return (total >= 1u && total <= 64u) ? total : 0u;
        } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
          if (node.to_real || node.from_real_to_int || node.to_string || node.to_string_id ||
              node.target_width > 64u || node.operand == nullptr) {
            return 0u;
          }
          const uint32_t ow = CheckBcExpr(fc, *node.operand);
          return (ow == 0u) ? 0u : ((node.target_width > 0u) ? node.target_width : ow);
        } else {
          return 0u;
        }
      },
      expr.node);
}

[[nodiscard]] bool CheckBcSliceTarget(const BcCheckCtx& fc,
                                      const ir::BitSliceTarget& slice) noexcept {
  if (IsStaticBcBitSlice(slice)) return true;
  return slice.parent == nullptr && slice.lsb_expr != nullptr && slice.width >= 1u &&
         slice.width <= 64u && CheckBcExpr(fc, *slice.lsb_expr) > 0u;
}

[[nodiscard]] bool CheckBcLval(const BcCheckCtx& fc, const ir::IrLvalue& lval) noexcept {
  if (lval.hvl_kind != ir::HvlKind::kNone || lval.is_real || lval.width == 0u ||
      lval.width > 64u) {
    return false;
  }
  if (const auto* sl = std::get_if<ir::SignalLval>(&lval.target); sl != nullptr) {
    if (sl->ClockingSkew() != 0u || sl->ClockingBlockId().has_value() ||
        !IsBcNarrowSignal(fc, sl->signal, /*for_write=*/true)) {
      return false;
    }
    return !sl->slice.has_value() || CheckBcSliceTarget(fc, *sl->slice);
  }
  if (const auto* ll = std::get_if<ir::LocalLval>(&lval.target); ll != nullptr) {
    return ll->width >= 1u && ll->width <= 64u &&
           (!ll->slice.has_value() || CheckBcSliceTarget(fc, *ll->slice));
  }
  if (const auto* cat = std::get_if<ir::ConcatLval>(&lval.target); cat != nullptr) {
    if (cat->parts.empty()) return false;
    uint32_t sum = 0u;
    for (const ir::IrLvalue& part : cat->parts) {
      if (!CheckBcLval(fc, part) || part.width > 64u - sum) return false;
      sum += part.width;
    }
    return sum == lval.width;
  }
  return false;
}

[[nodiscard]] bool CheckBcStmt(const BcCheckCtx& fc, const ir::IrStmt& stmt,
                               bool in_loop = false) noexcept {
  return std::visit(
      [&](const auto& node) -> bool {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::NopStmt>) {
          return true;
        } else if constexpr (std::is_same_v<T, ir::BreakIrStmt> ||
                             std::is_same_v<T, ir::ContinueIrStmt>) {
          return in_loop;
        } else if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          for (const ir::IrStmtPtr& s : node.stmts) {
            if (s != nullptr && !CheckBcStmt(fc, *s, in_loop)) return false;
          }
          return true;
        } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
          return !node.HasIntraTiming() && node.rhs != nullptr && CheckBcLval(fc, node.lhs) &&
                 CheckBcExpr(fc, *node.rhs) > 0u;
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          if (node.qualifier != ir::IrBranchQualifier::kNone || node.cond == nullptr ||
              CheckBcExpr(fc, *node.cond) == 0u) {
            return false;
          }
          if (node.then_branch != nullptr && !CheckBcStmt(fc, *node.then_branch, in_loop)) {
            return false;
          }
          if (node.else_branch != nullptr && !CheckBcStmt(fc, *node.else_branch, in_loop)) {
            return false;
          }
          return true;
        } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          if (node.qualifier != ir::IrBranchQualifier::kNone ||
              node.kind == ir::IrCaseKind::kCaseInside || node.selector == nullptr ||
              CheckBcExpr(fc, *node.selector) == 0u) {
            return false;
          }
          for (const ir::CaseIrItem& item : node.items) {
            for (const ir::IrExprPtr& pat : item.patterns) {
              if (pat == nullptr || CheckBcExpr(fc, *pat) == 0u) return false;
            }
            if (item.body != nullptr && !CheckBcStmt(fc, *item.body, in_loop)) return false;
          }
          return true;
        } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
          for (const ir::IrStmtPtr& init : node.init) {
            if (init != nullptr && !CheckBcStmt(fc, *init, in_loop)) return false;
          }
          if (node.cond != nullptr && CheckBcExpr(fc, *node.cond) == 0u) return false;
          for (const ir::IrStmtPtr& st : node.step) {
            if (st != nullptr && !CheckBcStmt(fc, *st, in_loop)) return false;
          }
          return node.body == nullptr || CheckBcStmt(fc, *node.body, /*in_loop=*/true);
        } else {
          return false;
        }
      },
      stmt.node);
}

[[nodiscard]] bool IsExtendedBytecodeConeEligible(const ir::SimDesign& design,
                                                  const ir::PartitionPlan& plan,
                                                  size_t proc_idx) noexcept {
  const ir::SimProcess& proc = design.processes[proc_idx];
  if (proc.is_reactive || proc.is_var_init) return false;
  const auto& locals = design.ProcessLocals(proc);
  for (const ir::LocalSlotMeta& lm : locals) {
    if (lm.hvl_kind != ir::HvlKind::kNone || lm.is_real || lm.width == 0u || lm.width > 64u) {
      return false;
    }
  }
  const BcCheckCtx fc{
      .design = design,
      .forced_sigs = plan.signal_is_forced_target,
      .locals = locals,
      .sig_map = design.ProcessSigTable(proc),
      .arr_map = design.ProcessArrTable(proc),
  };
  const ir::IrStmt* body = design.ProcessBody(proc);
  const ir::IrExpr* cont_rhs = design.ProcessContRhs(proc);
  if (proc_idx < plan.parallel_eligible.size() && plan.parallel_eligible[proc_idx] &&
      proc.kind == ir::SimProcessKind::kContinuousAssign) {
    if (proc.cont_net_target.has_value()) {
      return cont_rhs != nullptr &&
             IsBcContNetTarget(design, plan.signal_is_forced_target, *proc.cont_net_target) &&
             CheckBcExpr(fc, *cont_rhs) > 0u;
    }
    return body != nullptr && CheckBcStmt(fc, *body);
  }
  if (proc_idx < plan.parallel_comb_eligible.size() && plan.parallel_comb_eligible[proc_idx] &&
      body != nullptr) {
    return CheckBcStmt(fc, *body);
  }
  const bool is_ew_par =
      (proc_idx < plan.parallel_level_comb.size() && plan.parallel_level_comb[proc_idx]) ||
      (proc_idx < plan.parallel_ff_eligible.size() && plan.parallel_ff_eligible[proc_idx]);
  if (is_ew_par && body != nullptr) {
    if (const auto* ew = std::get_if<ir::EventWaitIrStmt>(&body->node);
        ew != nullptr && ew->array_events.empty() && ew->body != nullptr) {
      return CheckBcStmt(fc, *ew->body);
    }
  }
  return false;
}

[[nodiscard]] const ir::IrStmt* ExtractExecutableBody(const ir::SimDesign& design,
                                                      const ir::SimProcess& proc) noexcept {
  const ir::IrStmt* body = design.ProcessBody(proc);
  if (body == nullptr) return nullptr;
  if (const auto* ew = std::get_if<ir::EventWaitIrStmt>(&body->node); ew != nullptr) {
    return ew->body.get();
  }
  return body;
}

[[nodiscard]] bool CompileProcessProgram(const ir::SimDesign& design, const StateBuffer& state,
                                         const ir::SimProcess& proc, bool is_cont_net,
                                         BcProgram& prog) {
  BcCompiler comp(design, state, design.ProcessLocals(proc), design.ProcessSigTable(proc),
                  design.ProcessArrTable(proc), prog);
  const bool ok =
      is_cont_net
          ? (design.ProcessContRhs(proc) != nullptr &&
             comp.CompileContNet(*design.ProcessContRhs(proc), proc.cont_net_target->width))
          : (ExtractExecutableBody(design, proc) != nullptr &&
             comp.CompileBody(*ExtractExecutableBody(design, proc)));
  return ok && comp.Ok() && !prog.code.empty();
}

[[nodiscard]] bool IsProgramCompatible(const ir::SimDesign& design, const ir::SimProcess& proc,
                                       bool is_cont_net, const BcProgram& prog) noexcept {
  if (prog.is_cont_net != is_cont_net) return false;
  if (design.ProcessLocals(proc).size() < prog.num_locals) return false;
  if (is_cont_net &&
      (!proc.cont_net_target.has_value() || proc.cont_net_target->width != prog.code.back().width)) {
    return false;
  }
  const auto& locals = design.ProcessLocals(proc);
  for (uint16_t k = 0u; k < prog.num_locals; ++k) {
    uint8_t fl = 0u;
    if (locals[k].is_signed) fl |= BcSigBinding::kFlagSigned;
    if (locals[k].four_state) fl |= BcSigBinding::kFlagFourState;
    if (locals[k].width != prog.local_metas[k].width || fl != prog.local_metas[k].flags) {
      return false;
    }
  }
  return true;
}

template <typename Vec>
void GrowGeometric(Vec& vec, size_t add) {
  const size_t need = vec.size() + add;
  if (need > vec.capacity()) {
    vec.reserve(std::max(need, vec.capacity() * 2u));
  }
}

[[nodiscard]] bool BindProgramToProcess(const ir::SimDesign& design, const StateBuffer& state,
                                        const ir::SimProcess& proc, const BcProgram& prog,
                                        std::vector<BcSigBinding>& out_bindings,
                                        std::vector<BcWideSigBinding>& out_wide_bindings,
                                        std::vector<BcArrayBinding>& out_arr_bindings) {
  const auto sig_map = design.ProcessSigTable(proc);
  const auto arr_map = design.ProcessArrTable(proc);
  const size_t base_sig = out_bindings.size();
  const size_t base_wide = out_wide_bindings.size();
  const size_t base_arr = out_arr_bindings.size();
  auto rollback = [&]() {
    out_bindings.resize(base_sig);
    out_wide_bindings.resize(base_wide);
    out_arr_bindings.resize(base_arr);
  };

  GrowGeometric(out_bindings, prog.template_sig_refs.size());
  for (size_t k = 0u; k < prog.template_sig_refs.size(); ++k) {
    const SignalId rs = ir::ResolveTemplateSignal(prog.template_sig_refs[k], sig_map);
    if (!rs.IsValid() || rs.Index() >= state.SignalCount()) {
      rollback();
      return false;
    }
    const SignalLayout& lay = state.LayoutUnchecked(rs);
    const BcSigMeta& expected = prog.sig_metas[k];
    if (lay.width != expected.width || PackBcSigFlags(lay) != expected.flags ||
        lay.word_offset > std::numeric_limits<uint32_t>::max()) {
      rollback();
      return false;
    }
    out_bindings.push_back(BcSigBinding{
        .sig = rs,
        .word_offset = static_cast<uint32_t>(lay.word_offset),
        .width_mask = Fast4Mask64(lay.width),
        .width = static_cast<uint8_t>(lay.width),
        .flags = PackBcSigFlags(lay),
    });
  }

  if (!prog.template_wide_sig_refs.empty()) {
    GrowGeometric(out_wide_bindings, prog.template_wide_sig_refs.size());
    for (size_t k = 0u; k < prog.template_wide_sig_refs.size(); ++k) {
      const SignalId rs = ir::ResolveTemplateSignal(prog.template_wide_sig_refs[k], sig_map);
      if (!rs.IsValid() || rs.Index() >= design.signals.size() ||
          rs.Index() >= state.SignalCount()) {
        rollback();
        return false;
      }
      const ir::SimSignal& meta = design.signals[rs.Index()];
      const SignalLayout& lay = state.LayoutUnchecked(rs);
      if (meta.hvl_kind != ir::HvlKind::kNone || !meta.embedded_handle_offsets.empty() ||
          meta.is_real || lay.width != prog.wide_sig_metas[k].width ||
          lay.word_offset + lay.word_count > state.ValWords().size()) {
        rollback();
        return false;
      }
      out_wide_bindings.push_back(BcWideSigBinding{
          .sig = rs,
          .width = lay.width,
          .word_offset = lay.word_offset,
      });
    }
  }

  if (!prog.template_arr_refs.empty()) {
    GrowGeometric(out_arr_bindings, prog.template_arr_refs.size());
    for (size_t k = 0u; k < prog.template_arr_refs.size(); ++k) {
      const ArrayId ra = ir::ResolveTemplateArray(prog.template_arr_refs[k], arr_map);
      if (!ra.IsValid() || ra.Index() >= design.arrays.size() || ra.Index() >= state.ArrayCount()) {
        rollback();
        return false;
      }
      const ir::SimArray& arr = design.arrays[ra.Index()];
      const BcArrayMeta& expected = prog.arr_metas[k];
      if (arr.hvl_elem_kind != ir::HvlKind::kNone || !arr.embedded_handle_offsets.empty() ||
          arr.elem_is_real || arr.elem_width != expected.elem_width ||
          PackBcArrayFlags(arr) != expected.flags || arr.dims.size() != expected.num_dims) {
        rollback();
        return false;
      }
      for (uint8_t d = 0u; d < expected.num_dims; ++d) {
        const BcArrayDim& ed = prog.array_dims[expected.dim_offset + d];
        if (arr.dims[d].left != ed.left || arr.dims[d].right != ed.right ||
            arr.dims[d].count != ed.count) {
          rollback();
          return false;
        }
      }
      out_arr_bindings.push_back(BcArrayBinding{
          .array = ra,
          .elem_count = arr.total_elems,
          .width_mask = Fast4Mask64(arr.elem_width),
          .elem_width = static_cast<uint8_t>(arr.elem_width),
          .flags = PackBcArrayFlags(arr),
      });
    }
  }
  return true;
}

}  // namespace

void TemplateBytecodeRuntime::Build(const ir::SimDesign& design, const StateBuffer& state,
                                    const DesignLayoutCertificate& cert,
                                    const ir::PartitionPlan& plan) {
  const size_t nprocs = design.processes.size();
  programs_.clear();
  template_to_program_.assign(design.process_templates.size(), kInvalidProgram);
  proc_to_program_.assign(nprocs, kInvalidProgram);
  proc_binding_offset_.assign(nprocs, 0u);
  proc_binding_count_.assign(nprocs, 0u);
  all_bindings_.clear();
  proc_wide_binding_offset_.assign(nprocs, 0u);
  proc_wide_binding_count_.assign(nprocs, 0u);
  all_wide_bindings_.clear();
  proc_arr_binding_offset_.assign(nprocs, 0u);
  proc_arr_binding_count_.assign(nprocs, 0u);
  all_arr_bindings_.clear();
  compiled_template_programs_ = 0u;
  compiled_standalone_fallbacks_ = 0u;
  compiled_process_count_ = 0u;

  if (!cert.valid || !CertCoversSignalPlanes(cert, state)) return;

  size_t elig_count = 0u;
  for (size_t i = 0u; i < nprocs; ++i) {
    if ((i < plan.two_state_cone_eligible.size() && plan.two_state_cone_eligible[i]) ||
        (i < plan.four_state_narrow_cone_eligible.size() &&
         plan.four_state_narrow_cone_eligible[i]) ||
        (i < plan.parallel_eligible.size() && plan.parallel_eligible[i]) ||
        (i < plan.parallel_comb_eligible.size() && plan.parallel_comb_eligible[i]) ||
        (i < plan.parallel_level_comb.size() && plan.parallel_level_comb[i]) ||
        (i < plan.parallel_ff_eligible.size() && plan.parallel_ff_eligible[i])) {
      ++elig_count;
    }
  }
  all_bindings_.reserve(elig_count * 4u);

  auto record_binding = [&](size_t idx, uint32_t pid, uint32_t sig_off, uint32_t wide_off,
                            uint32_t arr_off) noexcept {
    const BcProgram& p = programs_[pid];
    proc_to_program_[idx] = pid;
    proc_binding_offset_[idx] = sig_off;
    proc_binding_count_[idx] = static_cast<uint32_t>(p.template_sig_refs.size());
    proc_wide_binding_offset_[idx] = wide_off;
    proc_wide_binding_count_[idx] = static_cast<uint32_t>(p.template_wide_sig_refs.size());
    proc_arr_binding_offset_[idx] = arr_off;
    proc_arr_binding_count_[idx] = static_cast<uint32_t>(p.template_arr_refs.size());
    ++compiled_process_count_;
  };

  std::vector<uint8_t> template_attempted(design.process_templates.size(), 0u);
  for (size_t i = 0u; i < nprocs; ++i) {
    const bool elig2 =
        (i < plan.two_state_cone_eligible.size() && plan.two_state_cone_eligible[i]);
    const bool elig4 = (i < plan.four_state_narrow_cone_eligible.size() &&
                        plan.four_state_narrow_cone_eligible[i]);
    if (!elig2 && !elig4 && !IsExtendedBytecodeConeEligible(design, plan, i)) continue;

    const ir::SimProcess& proc = design.processes[i];
    if (proc.is_reactive || proc.is_var_init) continue;
    const bool is_cont_net =
        (proc.kind == ir::SimProcessKind::kContinuousAssign && proc.cont_net_target.has_value());

    const bool has_template =
        proc.template_id.IsValid() && proc.template_id.Index() < template_to_program_.size();
    uint32_t prog_id = kInvalidProgram;
    bool just_compiled_template = false;

    if (has_template) {
      const size_t tid = proc.template_id.Index();
      if (template_attempted[tid] == 0u) {
        template_attempted[tid] = 1u;
        just_compiled_template = true;
        BcProgram prog;
        prog.from_template = true;
        if (CompileProcessProgram(design, state, proc, is_cont_net, prog)) {
          prog_id = static_cast<uint32_t>(programs_.size());
          programs_.push_back(std::move(prog));
          template_to_program_[tid] = prog_id;
          ++compiled_template_programs_;
        }
      } else {
        prog_id = template_to_program_[tid];
      }
    } else {
      BcProgram prog;
      if (CompileProcessProgram(design, state, proc, is_cont_net, prog) &&
          IsProgramCompatible(design, proc, is_cont_net, prog)) {
        const auto sig_off = static_cast<uint32_t>(all_bindings_.size());
        const auto wide_off = static_cast<uint32_t>(all_wide_bindings_.size());
        const auto arr_off = static_cast<uint32_t>(all_arr_bindings_.size());
        if (BindProgramToProcess(design, state, proc, prog, all_bindings_, all_wide_bindings_,
                                 all_arr_bindings_)) {
          const auto standalone_id = static_cast<uint32_t>(programs_.size());
          programs_.push_back(std::move(prog));
          record_binding(i, standalone_id, sig_off, wide_off, arr_off);
        }
      }
      continue;
    }

    bool bound = false;
    if (prog_id != kInvalidProgram &&
        IsProgramCompatible(design, proc, is_cont_net, programs_[prog_id])) {
      const auto sig_off = static_cast<uint32_t>(all_bindings_.size());
      const auto wide_off = static_cast<uint32_t>(all_wide_bindings_.size());
      const auto arr_off = static_cast<uint32_t>(all_arr_bindings_.size());
      if (BindProgramToProcess(design, state, proc, programs_[prog_id], all_bindings_,
                               all_wide_bindings_, all_arr_bindings_)) {
        record_binding(i, prog_id, sig_off, wide_off, arr_off);
        bound = true;
      }
    }

    // Standalone per-process BcProgram fallback when a template instance fails
    // BindProgramToProcess or compatibility checks (e.g., per-instance signal width,
    // signedness, four-state flag, wide signal width, or array dimension mismatch).
    if (!bound && has_template && !(just_compiled_template && prog_id == kInvalidProgram)) {
      BcProgram standalone_prog;
      standalone_prog.from_template = false;
      if (CompileProcessProgram(design, state, proc, is_cont_net, standalone_prog) &&
          IsProgramCompatible(design, proc, is_cont_net, standalone_prog)) {
        const auto sig_off = static_cast<uint32_t>(all_bindings_.size());
        const auto wide_off = static_cast<uint32_t>(all_wide_bindings_.size());
        const auto arr_off = static_cast<uint32_t>(all_arr_bindings_.size());
        if (BindProgramToProcess(design, state, proc, standalone_prog, all_bindings_,
                                 all_wide_bindings_, all_arr_bindings_)) {
          const auto sp_id = static_cast<uint32_t>(programs_.size());
          programs_.push_back(std::move(standalone_prog));
          record_binding(i, sp_id, sig_off, wide_off, arr_off);
          ++compiled_standalone_fallbacks_;
        }
      }
    }
  }
}

}  // namespace svpp::sim::detail
