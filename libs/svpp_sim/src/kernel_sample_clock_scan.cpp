// =============================================================================
// kernel_sample_clock_scan.cpp — Exhaustive Expression & Lvalue Sample Scanner
// =============================================================================

/// @file kernel_sample_clock_scan.cpp
/// @brief Exhaustive IR expression and lvalue AST visitors that discover
///        sampled-value clock demands, sparse SVA history signal/array targets,
///        gated `$past` sites, and Preponed snapshot requirements.

#include "kernel_sample_clock_scan.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <type_traits>
#include <variant>
#include <vector>

namespace svpp::sim::detail {

namespace {

template <typename>
inline constexpr bool kAlwaysFalse = false;

bool IsRefParamSlot(const SampleClockScanCtx& ctx, uint32_t slot) noexcept {
  if (ctx.cur_sub == nullptr) {
    return false;
  }
  for (const ir::SubprogramArgMeta& arg : ctx.cur_sub->args) {
    if (arg.dir == ir::ArgDir::kRef && arg.local_slot == slot) {
      return true;
    }
  }
  return false;
}

bool IsContainerKind(ir::HvlKind k) noexcept {
  return k == ir::HvlKind::kQueue || k == ir::HvlKind::kDynArray ||
         k == ir::HvlKind::kAssocArray;
}

bool IsBuiltinContainerMethod(std::string_view m) noexcept {
  return m == "size" || m == "num" || m == "exists" || m == "first" || m == "last" ||
         m == "next" || m == "prev" || m == "find" || m == "find_index" || m == "find_first" ||
         m == "find_first_index" || m == "find_last" || m == "find_last_index" || m == "min" ||
         m == "max" || m == "unique" || m == "unique_index" || m == "sum" || m == "product" ||
         m == "and" || m == "or" || m == "xor";
}

bool IsNonContainerLeafKind(ir::HvlKind k) noexcept {
  return k == ir::HvlKind::kNone || k == ir::HvlKind::kString || k == ir::HvlKind::kEvent ||
         k == ir::HvlKind::kSemaphore || k == ir::HvlKind::kMailbox ||
         k == ir::HvlKind::kProcess || k == ir::HvlKind::kCovergroup;
}

std::optional<ir::HvlKind> InferStaticExprHvlKind(const SampleClockScanCtx& ctx,
                                                  const ir::IrExpr* expr) noexcept {
  if (expr == nullptr) return std::nullopt;
  if (const auto* sr = std::get_if<ir::SignalReadExpr>(&expr->node); sr != nullptr) {
    const SignalId rs = ir::ResolveTemplateSignal(sr->signal, ctx.active_sig_map);
    if (rs.IsValid() && rs.Index() < ctx.design.signals.size()) {
      return ctx.design.signals[rs.Index()].hvl_kind;
    }
  } else if (const auto* lr = std::get_if<ir::LocalReadExpr>(&expr->node); lr != nullptr) {
    if (ctx.cur_sub != nullptr && lr->slot < ctx.cur_sub->locals.size() &&
        !IsRefParamSlot(ctx, lr->slot)) {
      return ctx.cur_sub->locals[lr->slot].hvl_kind;
    }
  } else if (const auto* hi = std::get_if<ir::HvlIndexReadIrExpr>(&expr->node); hi != nullptr) {
    if (hi->elem_kind != ir::HvlKind::kNone) return hi->elem_kind;
    if (hi->kind == ir::HvlKind::kString) return ir::HvlKind::kNone;
  } else if (std::holds_alternative<ir::StringConstExpr>(expr->node)) {
    return ir::HvlKind::kString;
  } else if (std::holds_alternative<ir::ConstExpr>(expr->node)) {
    return ir::HvlKind::kNone;
  } else if (std::holds_alternative<ir::ArrayReadExpr>(expr->node)) {
    return ir::HvlKind::kFixedArrayRef;
  }
  return std::nullopt;
}

void CollectObjFieldTargets(SampleClockScanCtx& ctx, const ir::ObjFieldReadIrExpr& node,
                            bool record_preponed, bool record_history) {
  auto add_sig = [&](SignalId sid) {
    if (!sid.IsValid()) return;
    if (record_preponed) {
      RecordPreponedSignal(ctx, sid);
      if (sid.Index() < ctx.design.signals.size() &&
          IsContainerKind(ctx.design.signals[sid.Index()].hvl_kind))
        ctx.needs_preponed_hvl_containers = true;
    }
    if (record_history) ctx.history_sig_set.insert(sid.raw);
  };
  auto add_scope_arr = [&](ScopeId sc_id) {
    if (!sc_id.IsValid() || sc_id.Index() >= ctx.design.scopes.size()) return;
    for (ArrayId aid : ctx.design.scopes[sc_id.Index()].arrays) {
      if (aid.IsValid() && aid.Index() < ctx.design.arrays.size() &&
          ctx.design.arrays[aid.Index()].name == node.field_name) {
        if (record_preponed) {
          ctx.needs_preponed_arrays = true;
          ctx.preponed_arr_set.insert(aid.raw);
        }
        if (record_history) ctx.history_arr_set.insert(aid.raw);
      }
    }
  };
  if (node.clocking_name == "$vif_arr") {
    for (const ir::SimScope& sc : ctx.design.scopes) add_scope_arr(sc.id);
    return;
  }
  if (!node.clocking_name.empty()) {
    for (const ir::SimClockingBlock& cb : ctx.design.clockings) {
      if (cb.name == node.clocking_name) {
        if (const auto sit = cb.signals.find(node.field_name); sit != cb.signals.end()) {
          add_sig(sit->second);
        } else if (const auto ait = cb.arrays.find(node.field_name); ait != cb.arrays.end()) {
          if (ait->second.IsValid() && ait->second.Index() < ctx.design.arrays.size()) {
            if (record_preponed) { ctx.needs_preponed_arrays = true; ctx.preponed_arr_set.insert(ait->second.raw); }
            if (record_history) ctx.history_arr_set.insert(ait->second.raw);
          }
        } else {
          add_scope_arr(cb.owner_scope);
        }
      }
    }
    return;
  }
  auto add_scope_sig = [&](ScopeId sc_id) {
    if (!sc_id.IsValid() || sc_id.Index() >= ctx.design.scopes.size()) {
      return;
    }
    for (SignalId sid : ctx.design.scopes[sc_id.Index()].signals) {
      if (sid.Index() < ctx.design.signals.size() &&
          ctx.design.signals[sid.Index()].name == node.field_name) {
        add_sig(sid);
      }
    }
  };
  if (node.obj_expr != nullptr) {
    if (const auto* sh = std::get_if<ir::ScopeHandleIrExpr>(&node.obj_expr->node); sh != nullptr) {
      add_scope_sig(sh->interface_scope);
      return;
    }
    if (const auto* sa = std::get_if<ir::ScopeArrayIndexIrExpr>(&node.obj_expr->node);
        sa != nullptr) {
      for (ScopeId es : sa->elem_scopes) {
        add_scope_sig(es);
      }
      return;
    }
  }
  for (const ir::SimScope& sc : ctx.design.scopes) {
    add_scope_sig(sc.id);
  }
  for (const ir::SimClassDef& cdef : ctx.design.classes) {
    if (const auto sfit = cdef.static_fields.find(node.field_name); sfit != cdef.static_fields.end())
      add_sig(sfit->second);
    if (record_preponed) {
      if (const auto fit = cdef.field_index.find(node.field_name);
          fit != cdef.field_index.end() && fit->second < cdef.fields.size() &&
          IsContainerKind(cdef.fields[fit->second].hvl_kind))
        ctx.needs_preponed_hvl_containers = true;
    }
  }
  if (ctx.array_reading_vtable_methods.contains(node.field_name)) {
    if (record_preponed) {
      ctx.preponed_all_signals = true;
      ctx.preponed_all_arrays = ctx.preponed_all_arrays || ctx.has_arrays;
    }
    if (record_history) {
      ctx.needs_full_history_signals = true;
      ctx.needs_full_history_arrays = ctx.needs_full_history_arrays || ctx.has_arrays;
    }
  } else if (ctx.vtable_method_names.contains(node.field_name)) {
    if (record_preponed) {
      ctx.preponed_all_signals = true;
    }
    if (record_history) {
      ctx.needs_full_history_signals = true;
    }
  }
}

bool IsSampledHistorySysFunc(ir::SysFuncKind kind) noexcept {
  return kind == ir::SysFuncKind::kPast || kind == ir::SysFuncKind::kRose ||
         kind == ir::SysFuncKind::kFell || kind == ir::SysFuncKind::kStable ||
         kind == ir::SysFuncKind::kChanged;
}

bool IsSampledValueSysFunc(ir::SysFuncKind kind) noexcept {
  return kind == ir::SysFuncKind::kSampled || IsSampledHistorySysFunc(kind);
}

}  // namespace

void ScanBitSliceSampleClocks(const ir::BitSliceTarget* slice, SampleClockScanCtx& ctx,
                              SampleClockScanState st) {
  if (slice == nullptr) return;
  ScanBitSliceSampleClocks(slice->parent.get(), ctx, st);
  ScanExprSampleClocks(slice->lsb_expr.get(), ctx, st);
}

void ScanLvalSampleClocks(const ir::IrLvalue* lval, SampleClockScanCtx& ctx,
                          SampleClockScanState st) {
  if (lval == nullptr) return;
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::SignalLval> || std::is_same_v<T, ir::LocalLval>) {
          if (node.slice.has_value()) ScanBitSliceSampleClocks(&*node.slice, ctx, st);
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::ArrayLval>>) {
          if (node != nullptr) {
            for (const ir::IrExprPtr& idx : node->indices) ScanExprSampleClocks(idx.get(), ctx, st);
            if (node->slice.has_value()) ScanBitSliceSampleClocks(&*node->slice, ctx, st);
          }
        } else if constexpr (std::is_same_v<T, ir::ConcatLval>) {
          for (const ir::IrLvalue& part : node.parts) ScanLvalSampleClocks(&part, ctx, st);
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::HvlIndexLval>>) {
          if (node != nullptr) {
            ScanExprSampleClocks(node->handle_expr.get(), ctx, st);
            ScanExprSampleClocks(node->key_expr.get(), ctx, st);
            if (node->slice.has_value()) ScanBitSliceSampleClocks(&*node->slice, ctx, st);
          }
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::ObjFieldLval>>) {
          if (node != nullptr) {
            ScanExprSampleClocks(node->obj_expr.get(), ctx, st);
            if (node->slice.has_value()) ScanBitSliceSampleClocks(&*node->slice, ctx, st);
          }
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::StreamLval>>) {
          if (node != nullptr) {
            ScanExprSampleClocks(node->slice_size_expr.get(), ctx, st);
            for (const ir::StreamLvalItem& item : node->items)
              ScanLvalSampleClocks(item.lval.get(), ctx, st);
          }
        } else if constexpr (std::is_same_v<T, ir::ArrayRefLval>) {
        } else {
          static_assert(kAlwaysFalse<T>, "Unhandled IrLvalue target in ScanLvalSampleClocks");
        }
      },
      lval->target);
}

void ScanOptLvalsSampleClocks(const std::vector<std::optional<ir::IrLvalue>>& lvals,
                              SampleClockScanCtx& ctx, SampleClockScanState st) {
  for (const std::optional<ir::IrLvalue>& lv : lvals) {
    if (lv.has_value()) {
      ScanLvalSampleClocks(&*lv, ctx, st);
    }
  }
}

void ScanRandomizePayloadSampleClocks(const ir::RandomizeIrExpr& node, SampleClockScanCtx& ctx,
                                      SampleClockScanState st) {
  ScanExprSampleClocks(node.receiver.get(), ctx, st);
  for (const ir::IrLvalue& lv : node.std_targets) {
    ScanLvalSampleClocks(&lv, ctx, st);
  }
  for (const auto& [name, expr] : node.captured_state) {
    (void)name;
    ScanExprSampleClocks(expr.get(), ctx, st);
  }
}

void ScanExprSampleClocks(const ir::IrExpr* expr, SampleClockScanCtx& ctx,
                          SampleClockScanState st) {
  if (expr == nullptr) {
    return;
  }
  auto mark_array = [&]() {
    if (ctx.probe_array_mode) {
      ctx.probe_saw_array = true;
    } else {
      ctx.needs_preponed_arrays = true;
    }
  };
  auto se = [&](const auto& e) { ScanExprSampleClocks(e.get(), ctx, st); };
  const bool eff_sampled = st.sampled || ctx.probe_array_mode;
  if (expr->format_print != nullptr &&
      expr->format_print->kind == ir::FormatPrintInfo::Kind::kFixedArray) {
    if (eff_sampled && ctx.has_arrays) {
      mark_array();
    }
    if (!ctx.probe_array_mode && expr->format_print->array_id.IsValid()) {
      if (st.sampled) {
        ctx.preponed_arr_set.insert(expr->format_print->array_id.raw);
      }
      if (st.hist) {
        ctx.history_arr_set.insert(expr->format_print->array_id.raw);
      }
    }
  }
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::SysFuncIrExpr>) {
          const SignalId eff_clk = node.clock_sig.IsValid() ? node.clock_sig : st.clk;
          const ir::IrEdge eff_edge = node.clock_sig.IsValid() ? node.clock_edge : st.edge;
          if (node.clock_sig.IsValid()) {
            RecordCandidateClock(ctx, node.clock_sig, node.clock_edge);
          }
          const bool sampled_fn = IsSampledValueSysFunc(node.kind);
          const bool hist_fn = IsSampledHistorySysFunc(node.kind);
          if (sampled_fn && !ctx.probe_array_mode) {
            ctx.needs_preponed_signals = true;
          }
          size_t child_off = st.hist_off;
          if (hist_fn && !ctx.probe_array_mode) {
            if (node.kind == ir::SysFuncKind::kPast) {
              size_t local_n = 1u;
              bool dyn_n = false;
              if (node.args.size() >= 2u && node.args[1] != nullptr) {
                if (const auto* ce = std::get_if<ir::ConstExpr>(&node.args[1]->node);
                    ce != nullptr) {
                  const uint64_t n = std::max<uint64_t>(1u, ce->value.ToU64().value_or(1u));
                  local_n = static_cast<size_t>(std::min<uint64_t>(n, kMaxStaticSvaHistoryDepth));
                } else {
                  dyn_n = true;
                }
              }
              const size_t needed =
                  dyn_n ? std::min<size_t>(std::max<size_t>(kDynamicSvaHistoryDepth,
                                                            st.hist_off + kDynamicSvaHistoryDepth),
                                           kMaxStaticSvaHistoryDepth)
                        : std::min<size_t>(st.hist_off + local_n, kMaxStaticSvaHistoryDepth);
              child_off = needed;
              const bool has_en = (node.args.size() >= 3u && node.args[2] != nullptr);
              if (has_en && eff_clk.IsValid()) {
                if (!ctx.gated_by_node.contains(&node)) {
                  RegisterSampleClock(ctx.table, eff_clk, eff_edge);
                  const uint64_t key = MakeSampleClockKeyScan(eff_clk, eff_edge);
                  const size_t idx = ctx.gated_sites.size();
                  ctx.gated_sites.push_back(GatedPastSite{
                      .node = &node,
                      .clock_key = key,
                      .max_depth = std::max(kMinSvaHistoryDepth, needed),
                      .values = {},
                  });
                  ctx.gated_by_clock[key].push_back(idx);
                  ctx.gated_by_node.emplace(&node, idx);
                }
                if (st.hist_off > 0u) {
                  RecordClockHistoryDemand(ctx, eff_clk, eff_edge,
                                           std::max(kDynamicSvaHistoryDepth, needed));
                }
              } else {
                const size_t demand = has_en ? std::max(kDynamicSvaHistoryDepth, needed) : needed;
                RecordClockHistoryDemand(ctx, eff_clk, eff_edge, demand);
              }
            } else {
              child_off = std::min<size_t>(st.hist_off + 1u, kMaxStaticSvaHistoryDepth);
              RecordClockHistoryDemand(ctx, eff_clk, eff_edge, child_off);
            }
          }
          SampleClockScanState sub_st = st;
          sub_st.sampled = st.sampled || sampled_fn;
          if ((sub_st.sampled || ctx.probe_array_mode) && ctx.has_arrays &&
              node.array_target.IsValid()) {
            mark_array();
          }
          if (!ctx.probe_array_mode && node.array_target.IsValid()) {
            if (sub_st.sampled) {
              ctx.preponed_arr_set.insert(node.array_target.raw);
            }
            if (st.hist || hist_fn) {
              ctx.history_arr_set.insert(node.array_target.raw);
            }
          }
          for (size_t i = 0; i < node.args.size(); ++i) {
            const bool arg_hist_root =
                hist_fn && (i == 0u || (node.kind == ir::SysFuncKind::kPast && i == 2u));
            SampleClockScanState arg_st = sub_st;
            arg_st.hist = st.hist || arg_hist_root;
            arg_st.hist_off = arg_hist_root ? child_off : st.hist_off;
            ScanExprSampleClocks(node.args[i].get(), ctx, arg_st);
          }
          ScanOptLvalsSampleClocks(node.arg_lvals, ctx, sub_st);
        } else if constexpr (std::is_same_v<T, ir::SignalReadExpr>) {
          if (!ctx.probe_array_mode && (st.sampled || st.hist)) {
            if (const SignalId rs = ir::ResolveTemplateSignal(node.signal, ctx.active_sig_map);
                rs.IsValid()) {
              if (st.sampled) {
                RecordPreponedSignal(ctx, rs);
                if (rs.Index() < ctx.design.signals.size() &&
                    IsContainerKind(ctx.design.signals[rs.Index()].hvl_kind))
                  ctx.needs_preponed_hvl_containers = true;
              }
              if (st.hist) ctx.history_sig_set.insert(rs.raw);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::ArrayReadExpr>) {
          if (eff_sampled && ctx.has_arrays) mark_array();
          if (!ctx.probe_array_mode && (st.sampled || st.hist)) {
            if (const ArrayId ra = ir::ResolveTemplateArray(node.array, ctx.active_arr_map);
                ra.IsValid()) {
              if (st.sampled) ctx.preponed_arr_set.insert(ra.raw);
              if (st.hist) ctx.history_arr_set.insert(ra.raw);
            }
          }
          for (const ir::IrExprPtr& idx : node.indices) se(idx);
        } else if constexpr (std::is_same_v<T, ir::ObjFieldReadIrExpr>) {
          if (ctx.probe_array_mode) {
            if (node.clocking_name.empty() && ctx.vtable_method_names.contains(node.field_name))
              ctx.probe_saw_dynamic_call = true;
          } else if (node.preponed_sample) {
            ctx.needs_preponed_signals = true;
          }
          SampleClockScanState sub_st = st;
          sub_st.sampled = st.sampled || node.preponed_sample;
          if (!ctx.probe_array_mode && sub_st.sampled && ctx.has_arrays &&
              node.clocking_name.empty() && node.obj_expr != nullptr &&
              !std::holds_alternative<ir::ScopeHandleIrExpr>(node.obj_expr->node) &&
              !std::holds_alternative<ir::ScopeArrayIndexIrExpr>(node.obj_expr->node) &&
              ctx.array_reading_vtable_methods.contains(node.field_name)) {
            ctx.needs_preponed_arrays = true;
          }
          if (!ctx.probe_array_mode && (sub_st.sampled || st.hist))
            CollectObjFieldTargets(ctx, node, sub_st.sampled, st.hist);
          // Only propagate `st` (not `node.preponed_sample`) into `obj_expr`: `vifs[i].cb.sig`
          // evaluates `vifs[i]` live in procedural code unless already inside a sampled context.
          ScanExprSampleClocks(node.obj_expr.get(), ctx, st);
        } else if constexpr (std::is_same_v<T, ir::AssignmentIrExpr>) {
          ScanLvalSampleClocks(node.lhs.get(), ctx, st);
          se(node.rhs);
        } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
          se(node.operand);
          ScanLvalSampleClocks(node.incdec_lval.get(), ctx, st);
        } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
          se(node.lhs);
          se(node.rhs);
        } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
          se(node.cond);
          se(node.then_expr);
          se(node.else_expr);
        } else if constexpr (std::is_same_v<T, ir::ConcatIrExpr>) {
          for (const ir::IrExprPtr& p : node.parts) se(p);
        } else if constexpr (std::is_same_v<T, ir::ReplicateIrExpr>) {
          se(node.dyn_count);
          for (const ir::IrExprPtr& p : node.parts) se(p);
        } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
          se(node.base);
          se(node.lsb_expr);
        } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
          se(node.operand);
        } else if constexpr (std::is_same_v<T, ir::FuncCallIrExpr>) {
          if (ctx.probe_array_mode) {
            if (ctx.probe_callees != nullptr) ctx.probe_callees->push_back(node.subprogram_id);
          } else {
            if (st.sampled) {
              if (ctx.has_arrays && node.subprogram_id < ctx.sub_reads_array.size() &&
                  ctx.sub_reads_array[node.subprogram_id])
                ctx.needs_preponed_arrays = true;
              ScanSubprogramPreponedBody(node.subprogram_id, ctx, st);
            }
            if (st.hist) ScanSubprogramHistoryBody(node.subprogram_id, ctx, st);
          }
          for (const ir::IrExprPtr& a : node.args) se(a);
          ScanOptLvalsSampleClocks(node.arg_lvals, ctx, st);
        } else if constexpr (std::is_same_v<T, ir::InsideIrExpr>) {
          se(node.value);
          for (const ir::InsideIrRange& item : node.ranges) { se(item.low); se(item.high); }
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::HvlMethodCallIrExpr>>) {
          if (node == nullptr) {
            return;
          }
          if (ctx.probe_array_mode) {
            ctx.probe_saw_dynamic_call = true;
          } else if (st.sampled || st.hist) {
            if (node->static_subprogram_id.has_value()) {
              const uint32_t sid = *node->static_subprogram_id;
              if (st.sampled) {
                if (ctx.has_arrays && sid < ctx.sub_reads_array.size() && ctx.sub_reads_array[sid]) {
                  ctx.needs_preponed_arrays = true;
                }
                ScanSubprogramPreponedBody(sid, ctx, st);
              }
              if (st.hist) ScanSubprogramHistoryBody(sid, ctx, st);
            } else {
              const auto rkind = InferStaticExprHvlKind(ctx, node->receiver.get());
              if (rkind.has_value() && IsNonContainerLeafKind(*rkind)) {
                // Built-in non-container methods (string/event/enum/sem/mb/process/cg).
              } else if (rkind.has_value() && IsContainerKind(*rkind)) {
                if (st.sampled) ctx.needs_preponed_hvl_containers = true;
              } else {
                if (st.sampled && !rkind.has_value() && IsBuiltinContainerMethod(node->method))
                  ctx.needs_preponed_hvl_containers = true;
                if (ctx.vtable_method_names.contains(node->method)) {
                  for (const ir::SimClassDef& cdef : ctx.design.classes) {
                    if (const auto vit = cdef.vtable.find(node->method); vit != cdef.vtable.end()) {
                      if (st.sampled) ScanSubprogramPreponedBody(vit->second, ctx, st);
                      if (st.hist) ScanSubprogramHistoryBody(vit->second, ctx, st);
                    }
                  }
                  if (st.sampled && ctx.has_arrays && ctx.array_reading_vtable_methods.contains(node->method))
                    ctx.needs_preponed_arrays = true;
                } else {
                  const bool may_read_arr = ctx.has_arrays && ctx.any_scope_sub_reads_array;
                  if (st.sampled) {
                    if (may_read_arr) { ctx.needs_preponed_arrays = true; ctx.preponed_all_arrays = true; }
                    ctx.needs_preponed_hvl_containers = true;
                    ctx.preponed_all_signals = true;
                  }
                  if (st.hist) {
                    ctx.needs_full_history_signals = true;
                    ctx.needs_full_history_arrays = ctx.needs_full_history_arrays || may_read_arr;
                  }
                }
              }
            }
          }
          se(node->receiver);
          for (const ir::IrExprPtr& a : node->args) {
            se(a);
          }
          ScanOptLvalsSampleClocks(node->arg_lvals, ctx, st);
        } else if constexpr (std::is_same_v<T, ir::HvlIndexReadIrExpr>) {
          const bool is_ref_slot =
              node.local_slot.has_value() && IsRefParamSlot(ctx, *node.local_slot);
          const bool is_arr_ref = node.kind == ir::HvlKind::kFixedArrayRef || is_ref_slot;
          if (eff_sampled && ctx.has_arrays && is_arr_ref) mark_array();
          if (st.sampled && !ctx.probe_array_mode &&
              (IsContainerKind(node.kind) ||
               (node.kind == ir::HvlKind::kNone && node.handle_expr != nullptr))) {
            ctx.needs_preponed_hvl_containers = true;
          }
          if (!ctx.probe_array_mode && (st.sampled || st.hist)) {
            if (node.handle_sig.IsValid()) {
              if (st.sampled) RecordPreponedSignal(ctx, node.handle_sig);
              if (st.hist) ctx.history_sig_set.insert(node.handle_sig.raw);
            }
            if (is_ref_slot) {
              if (st.sampled) ctx.preponed_all_signals = true;
              if (st.hist) ctx.needs_full_history_signals = true;
            }
            if (ctx.has_arrays && is_arr_ref) {
              if (st.sampled) ctx.preponed_all_arrays = true;
              if (st.hist) ctx.needs_full_history_arrays = true;
            }
          }
          se(node.handle_expr);
          se(node.key_expr);
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::HvlNewIrExpr>>) {
          if (node != nullptr) {
            se(node->size_or_bound);
            for (const ir::IrExprPtr& a : node->args) se(a);
          }
        } else if constexpr (std::is_same_v<T, ir::StreamIrExpr>) {
          se(node.slice_size_expr);
          for (const ir::StreamIrItem& p : node.items) {
            if (p.fixed_array.IsValid()) {
              if (eff_sampled && ctx.has_arrays) mark_array();
              if (!ctx.probe_array_mode) {
                if (st.sampled) ctx.preponed_arr_set.insert(p.fixed_array.raw);
                if (st.hist) ctx.history_arr_set.insert(p.fixed_array.raw);
              }
            }
            se(p.expr);
          }
        } else if constexpr (std::is_same_v<T, ir::ArrayMethodIrExpr>) {
          if ((node.fixed_array.IsValid() || node.collection_kind == ir::HvlKind::kFixedArrayRef) &&
              eff_sampled && ctx.has_arrays)
            mark_array();
          if (st.sampled && !ctx.probe_array_mode && !node.fixed_array.IsValid() &&
              node.collection_kind != ir::HvlKind::kFixedArrayRef)
            ctx.needs_preponed_hvl_containers = true;
          if (!ctx.probe_array_mode && (st.sampled || st.hist)) {
            if (node.fixed_array.IsValid()) {
              if (st.sampled) ctx.preponed_arr_set.insert(node.fixed_array.raw);
              if (st.hist) ctx.history_arr_set.insert(node.fixed_array.raw);
            } else if (node.collection_kind == ir::HvlKind::kFixedArrayRef && ctx.has_arrays) {
              if (st.sampled) ctx.preponed_all_arrays = true;
              if (st.hist) ctx.needs_full_history_arrays = true;
            }
          }
          se(node.collection_expr);
          se(node.with_expr);
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::CollectionLitIrExpr>>) {
          if (node != nullptr) for (const ir::IrExprPtr& e : node->elems) se(e);
        } else if constexpr (std::is_same_v<T, ir::ScopeArrayIndexIrExpr>) {
          se(node.index_expr);
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::RandomizeIrExpr>>) {
          if (node != nullptr) ScanRandomizePayloadSampleClocks(*node, ctx, st);
        } else if constexpr (std::is_same_v<T, ir::CrvModeIrExpr>) {
          se(node.obj_expr);
        } else if constexpr (std::is_same_v<T, ir::LocalReadExpr>) {
          if (eff_sampled && ctx.has_arrays && IsRefParamSlot(ctx, node.slot)) mark_array();
          if (!ctx.probe_array_mode && (st.sampled || st.hist)) {
            if (st.sampled && ctx.cur_sub != nullptr && node.slot < ctx.cur_sub->locals.size() &&
                IsContainerKind(ctx.cur_sub->locals[node.slot].hvl_kind))
              ctx.needs_preponed_hvl_containers = true;
            if (IsRefParamSlot(ctx, node.slot)) {
              if (st.sampled) {
                ctx.preponed_all_signals = true;
                ctx.preponed_all_arrays = ctx.preponed_all_arrays || ctx.has_arrays;
                ctx.needs_preponed_hvl_containers = true;
              }
              if (st.hist) {
                ctx.needs_full_history_signals = true;
                ctx.needs_full_history_arrays = ctx.needs_full_history_arrays || ctx.has_arrays;
              }
            }
          }
        } else if constexpr (std::is_same_v<T, ir::ConstExpr> ||
                             std::is_same_v<T, ir::StringConstExpr> ||
                             std::is_same_v<T, ir::ThisIrExpr> ||
                             std::is_same_v<T, ir::NullIrExpr> ||
                             std::is_same_v<T, ir::DollarIrExpr> ||
                             std::is_same_v<T, ir::ScopeHandleIrExpr> ||
                             std::is_same_v<T, ir::CovTypeQueryIrExpr>) {
          // Leaf expression.
        } else {
          static_assert(kAlwaysFalse<T>, "Unhandled IrExpr node in ScanExprSampleClocks");
        }
      },
      expr->node);
}

void UniqueWriterScan::WalkLval(const ir::IrLvalue& lv, std::span<const SignalId> sm,
                                UniqueWriteVec& out, uint8_t w) {
  std::visit(
      [&](const auto& nd) {
        using T = std::decay_t<decltype(nd)>;
        if constexpr (std::is_same_v<T, ir::SignalLval>) {
          WalkSig(nd.signal, sm, out, w);
          if (nd.slice) WalkExpr(nd.slice->lsb_expr.get(), sm, out);
        } else if constexpr (std::is_same_v<T, ir::ConcatLval>) {
          for (const ir::IrLvalue& p : nd.parts) WalkLval(p, sm, out, w);
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::StreamLval>>) {
          if (!nd) return;
          WalkExpr(nd->slice_size_expr.get(), sm, out);
          for (const ir::StreamLvalItem& it : nd->items)
            if (it.lval != nullptr) WalkLval(*it.lval, sm, out, 2u);
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::ObjFieldLval>>) {
          if (!nd) return;
          if (!nd->clocking_name.empty() || nd->clocking_skew != 0u || nd->obj_expr == nullptr ||
              !std::holds_alternative<ir::ThisIrExpr>(nd->obj_expr->node))
            disable_ff_global = true;
          WalkExpr(nd->obj_expr.get(), sm, out);
          if (nd->slice) WalkExpr(nd->slice->lsb_expr.get(), sm, out);
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::ArrayLval>>) {
          if (!nd) return;
          for (const ir::IrExprPtr& idx : nd->indices) WalkExpr(idx.get(), sm, out);
          if (nd->slice) WalkExpr(nd->slice->lsb_expr.get(), sm, out);
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::HvlIndexLval>>) {
          if (!nd) return;
          WalkExpr(nd->handle_expr.get(), sm, out);
          WalkExpr(nd->key_expr.get(), sm, out);
          if (nd->slice) WalkExpr(nd->slice->lsb_expr.get(), sm, out);
        } else if constexpr (std::is_same_v<T, ir::LocalLval>) {
          if (nd.slice) WalkExpr(nd.slice->lsb_expr.get(), sm, out);
        } else if constexpr (std::is_same_v<T, ir::ArrayRefLval>) {
        } else {
          static_assert(kAlwaysFalse<T>, "Unhandled IrLvalue in UniqueWriterScan");
        }
      },
      lv.target);
}

void UniqueWriterScan::WalkExpr(const ir::IrExpr* ex, std::span<const SignalId> sm,
                                UniqueWriteVec& out) {
  if (ex == nullptr) {
    return;
  }
  auto we = [&](const ir::IrExprPtr& e) { WalkExpr(e.get(), sm, out); };
  auto wvec = [&](const std::vector<ir::IrExprPtr>& es) {
    for (const ir::IrExprPtr& e : es) {
      we(e);
    }
  };
  auto wlvs = [&](const std::vector<std::optional<ir::IrLvalue>>& lvs) {
    for (const auto& lv : lvs) {
      if (lv.has_value()) {
        WalkLval(*lv, sm, out, 2u);
      }
    }
  };
  std::visit(
      [&](const auto& nd) {
        using T = std::decay_t<decltype(nd)>;
        if constexpr (std::is_same_v<T, ir::AssignmentIrExpr>) {
          if (nd.lhs != nullptr) {
            WalkLval(*nd.lhs, sm, out, 2u);
          }
          we(nd.rhs);
        } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
          if (nd.incdec_lval != nullptr) {
            WalkLval(*nd.incdec_lval, sm, out, 2u);
          }
          we(nd.operand);
        } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
          we(nd.lhs);
          we(nd.rhs);
        } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
          we(nd.cond);
          we(nd.then_expr);
          we(nd.else_expr);
        } else if constexpr (std::is_same_v<T, ir::ConcatIrExpr>) {
          wvec(nd.parts);
        } else if constexpr (std::is_same_v<T, ir::ReplicateIrExpr>) {
          we(nd.dyn_count);
          wvec(nd.parts);
        } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
          we(nd.base);
          we(nd.lsb_expr);
        } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
          we(nd.operand);
        } else if constexpr (std::is_same_v<T, ir::ArrayReadExpr>) {
          wvec(nd.indices);
        } else if constexpr (std::is_same_v<T, ir::SysFuncIrExpr> ||
                             std::is_same_v<T, ir::FuncCallIrExpr>) {
          wlvs(nd.arg_lvals);
          wvec(nd.args);
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::HvlNewIrExpr>>) {
          if (nd != nullptr) {
            we(nd->size_or_bound);
            wvec(nd->args);
          }
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::HvlMethodCallIrExpr>>) {
          if (nd != nullptr) {
            we(nd->receiver);
            wlvs(nd->arg_lvals);
            wvec(nd->args);
          }
        } else if constexpr (std::is_same_v<T, ir::HvlIndexReadIrExpr>) {
          we(nd.handle_expr);
          we(nd.key_expr);
        } else if constexpr (std::is_same_v<T, ir::ObjFieldReadIrExpr> ||
                             std::is_same_v<T, ir::CrvModeIrExpr>) {
          we(nd.obj_expr);
        } else if constexpr (std::is_same_v<T, ir::ScopeArrayIndexIrExpr>) {
          we(nd.index_expr);
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::RandomizeIrExpr>>) {
          if (nd != nullptr) {
            for (const ir::IrLvalue& lv : nd->std_targets) {
              WalkLval(lv, sm, out, 2u);
            }
            we(nd->receiver);
            for (const auto& [nm, ce] : nd->captured_state) {
              (void)nm;
              we(ce);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::StreamIrExpr>) {
          we(nd.slice_size_expr);
          for (const ir::StreamIrItem& it : nd.items) {
            we(it.expr);
          }
        } else if constexpr (std::is_same_v<T, ir::ArrayMethodIrExpr>) {
          we(nd.collection_expr);
          we(nd.with_expr);
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::CollectionLitIrExpr>>) {
          if (nd != nullptr) {
            wvec(nd->elems);
          }
        } else if constexpr (std::is_same_v<T, ir::InsideIrExpr>) {
          we(nd.value);
          for (const ir::InsideIrRange& rg : nd.ranges) {
            we(rg.low);
            we(rg.high);
          }
        } else if constexpr (std::is_same_v<T, ir::ConstExpr> ||
                             std::is_same_v<T, ir::StringConstExpr> ||
                             std::is_same_v<T, ir::SignalReadExpr> ||
                             std::is_same_v<T, ir::LocalReadExpr> ||
                             std::is_same_v<T, ir::ThisIrExpr> ||
                             std::is_same_v<T, ir::NullIrExpr> ||
                             std::is_same_v<T, ir::DollarIrExpr> ||
                             std::is_same_v<T, ir::ScopeHandleIrExpr> ||
                             std::is_same_v<T, ir::CovTypeQueryIrExpr>) {
        } else {
          static_assert(kAlwaysFalse<T>, "Unhandled IrExpr in UniqueWriterScan");
        }
      },
      ex->node);
}

}  // namespace svpp::sim::detail
