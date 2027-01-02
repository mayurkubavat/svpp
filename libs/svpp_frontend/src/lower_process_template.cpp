/**
 * @file lower_process_template.cpp
 * @brief Pure-local RTL `ProcessTemplate` scope eligibility, slot table population,
 *        cache-hit instantiation, registration, and templated `always_ff` driver collection.
 */
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

template <typename T, typename... Ts>
inline constexpr bool kIsAny = (std::is_same_v<T, Ts> || ...);

double ScopeScale(const ir::SimDesign& design, ScopeId scope) {
  const ir::SimScope& sc = design.scopes[scope.Index()];
  const int32_t unit = sc.has_timescale ? sc.timescale.unit_exp : design.timescale.unit_exp;
  return std::pow(10.0, static_cast<double>(unit - design.timescale.precision_exp));
}

struct ScopedNonLocalRefTracker {
  bool& flag;
  bool saved;
  explicit ScopedNonLocalRefTracker(bool& f) noexcept : flag(f), saved(f) { flag = false; }
  ~ScopedNonLocalRefTracker() noexcept { flag = saved || flag; }
  ScopedNonLocalRefTracker(const ScopedNonLocalRefTracker&) = delete;
  ScopedNonLocalRefTracker& operator=(const ScopedNonLocalRefTracker&) = delete;
};

struct TemplateSigDriverDesc {
  uint32_t slot = 0;
  FfSliceRange slice;
  SourceLoc loc = SourceLoc::Unknown();
};

struct TemplateArrDriverDesc {
  uint32_t slot = 0;
  std::vector<std::optional<int64_t>> const_indices;
  FfSliceRange elem_slice;
  SourceLoc loc = SourceLoc::Unknown();
};

struct TemplateDriverSummary {
  std::vector<TemplateSigDriverDesc> sig_writes;
  std::vector<TemplateArrDriverDesc> arr_writes;
};

void CollectTemplateLvalDrivers(const ir::SimDesign& design, const ir::ProcessTemplate& tmpl,
                                const ir::IrLvalue& lv, SourceLoc loc, TemplateDriverSummary& out) {
  std::visit(
      [&](const auto& t) {
        using T = std::decay_t<decltype(t)>;
        if constexpr (std::is_same_v<T, ir::SignalLval>) {
          if (!ir::IsTemplateSignalSlot(t.signal)) {
            return;
          }
          const uint32_t slot = ir::TemplateSignalSlotIndex(t.signal);
          uint32_t width = lv.width;
          for (const ir::TemplateSigSlotMeta& sm : tmpl.sig_slots) {
            if (sm.slot == slot) {
              width = sm.width;
              break;
            }
          }
          out.sig_writes.push_back(TemplateSigDriverDesc{
              .slot = slot,
              .slice = ExtractWriteSliceRange(design, t.slice, width, &tmpl),
              .loc = loc,
          });
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::ArrayLval>>) {
          if (t == nullptr || !ir::IsTemplateArraySlot(t->array)) {
            return;
          }
          const uint32_t slot = ir::TemplateArraySlotIndex(t->array);
          uint32_t elem_w = lv.width;
          for (const ir::TemplateArrSlotMeta& am : tmpl.arr_slots) {
            if (am.slot == slot) {
              elem_w = am.elem_width;
              break;
            }
          }
          std::vector<std::optional<int64_t>> cidxs;
          cidxs.reserve(t->indices.size());
          for (const ir::IrExprPtr& ie : t->indices) {
            std::optional<int64_t> ci;
            if (ie != nullptr) {
              if (const auto* ce = std::get_if<ir::ConstExpr>(&ie->node);
                  ce != nullptr && ce->value.IsKnown()) {
                ci = static_cast<int64_t>(
                    ce->value.Resize(64u, ce->value.IsSigned()).ToU64().value_or(0u));
              }
            }
            cidxs.push_back(ci);
          }
          out.arr_writes.push_back(TemplateArrDriverDesc{
              .slot = slot,
              .const_indices = std::move(cidxs),
              .elem_slice = ExtractWriteSliceRange(design, t->slice, elem_w, &tmpl),
              .loc = loc,
          });
        } else if constexpr (std::is_same_v<T, ir::ConcatLval>) {
          for (const ir::IrLvalue& part : t.parts) {
            CollectTemplateLvalDrivers(design, tmpl, part, loc, out);
          }
        }
      },
      lv.target);
}

void CollectTemplateStmtDrivers(const ir::SimDesign& design, const ir::ProcessTemplate& tmpl,
                                const ir::IrStmt& stmt, TemplateDriverSummary& out) {
  std::visit(
      [&](const auto& n) {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          for (const ir::IrStmtPtr& st : n.stmts) {
            if (st != nullptr) {
              CollectTemplateStmtDrivers(design, tmpl, *st, out);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
          CollectTemplateLvalDrivers(design, tmpl, n.lhs, stmt.loc, out);
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          if (n.then_branch != nullptr) {
            CollectTemplateStmtDrivers(design, tmpl, *n.then_branch, out);
          }
          if (n.else_branch != nullptr) {
            CollectTemplateStmtDrivers(design, tmpl, *n.else_branch, out);
          }
        } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          for (const ir::CaseIrItem& arm : n.items) {
            if (arm.body != nullptr) {
              CollectTemplateStmtDrivers(design, tmpl, *arm.body, out);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
          for (const ir::IrStmtPtr& st : n.init) {
            if (st != nullptr) {
              CollectTemplateStmtDrivers(design, tmpl, *st, out);
            }
          }
          if (n.body != nullptr) {
            CollectTemplateStmtDrivers(design, tmpl, *n.body, out);
          }
          for (const ir::IrStmtPtr& st : n.step) {
            if (st != nullptr) {
              CollectTemplateStmtDrivers(design, tmpl, *st, out);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::WhileIrStmt> ||
                             std::is_same_v<T, ir::RepeatIrStmt> ||
                             std::is_same_v<T, ir::EventWaitIrStmt>) {
          if (n.body != nullptr) {
            CollectTemplateStmtDrivers(design, tmpl, *n.body, out);
          }
        }
      },
      stmt.node);
}

}  // namespace

bool Lowerer::IsScopeTemplateEligible(size_t sidx) const noexcept {
  if (sidx >= scopes_.size()) {
    return false;
  }
  const ScopeContext& ctx = scopes_[sidx];
  if (ctx.elab == nullptr || ctx.elab->canonical_body == nullptr) {
    return false;
  }
  if (!canonical_body_counts_built_) {
    canonical_body_counts_built_ = true;
    for (const ScopeContext& sc : scopes_) {
      if (sc.elab != nullptr && sc.elab->canonical_body != nullptr) {
        ++canonical_body_counts_[sc.elab->canonical_body.get()];
      }
    }
  }
  const uint32_t min_instances = force_single_instance_templates_ ? 1u : 2u;
  if (const auto cit = canonical_body_counts_.find(ctx.elab->canonical_body.get());
      cit == canonical_body_counts_.end() || cit->second < min_instances) {
    return false;
  }
  const lang::ElaboratedInstance& elab = *ctx.elab;
  if (elab.is_interface || elab.is_program || elab.is_checker || elab.is_bind ||
      !ctx.inout_aliases.empty()) {
    return false;
  }
  if (protected_modules_.contains(elab.module_name)) {
    return false;
  }
  ScopeId cur = ctx.scope_id;
  for (uint32_t depth = 0u; depth < 256u && cur.IsValid() && cur.Index() < design_.scopes.size();
       ++depth) {
    const ir::SimScope& sc = design_.scopes[cur.Index()];
    if (sc.ip_protected || protected_modules_.contains(sc.module_name)) {
      return false;
    }
    cur = sc.parent;
  }
  return true;
}

void Lowerer::EnsureScopeTemplateTables(size_t sidx) {
  const ScopeContext& ctx = scopes_[sidx];
  const uint32_t scope_raw = ctx.scope_id.raw;
  if (!scope_template_tables_built_.insert(scope_raw).second) {
    return;
  }
  const lang::CanonicalInstanceBody* body = ctx.elab->canonical_body.get();
  auto [it, inserted] = body_template_slot_layouts_.try_emplace(body);
  if (inserted) {
    std::unordered_set<std::string_view> seen;
    auto add_list = [&](const std::vector<lang::ElaboratedSignal>& list) {
      for (const lang::ElaboratedSignal& esig : list) {
        if (!seen.insert(esig.name).second) {
          continue;
        }
        if (esig.unpacked_dims.empty()) {
          it->second.sig_names.push_back(esig.name);
        } else {
          it->second.arr_names.push_back(esig.name);
        }
      }
    };
    add_list(body->ports);
    add_list(body->signals);
  }
  const BodyTemplateSlotLayout& layout = it->second;
  ir::SimScope& sc = design_.scopes[ctx.scope_id.Index()];
  sc.template_sig_table.clear();
  sc.template_sig_table.reserve(layout.sig_names.size());
  for (const std::string& name : layout.sig_names) {
    sc.template_sig_table.push_back(ctx.FindDirectSignal(name).value_or(SignalId::Invalid()));
  }
  sc.template_arr_table.clear();
  sc.template_arr_table.reserve(layout.arr_names.size());
  for (const std::string& name : layout.arr_names) {
    sc.template_arr_table.push_back(ctx.FindDirectArray(name).value_or(ArrayId::Invalid()));
  }
}

bool Lowerer::TryInstantiateProcessTemplate(size_t sidx, const ProcessTemplateKey& key,
                                            SourceLoc loc) {
  const auto it = process_template_cache_.find(key);
  if (it == process_template_cache_.end() || !it->second.IsValid() ||
      it->second.Index() >= design_.process_templates.size()) {
    return false;
  }
  EnsureScopeTemplateTables(sidx);
  const ScopeContext& ctx = scopes_[sidx];
  const ir::SimScope& sc = design_.scopes[ctx.scope_id.Index()];
  const ir::ProcessTemplate& tmpl = design_.process_templates[it->second.Index()];

  for (const ir::TemplateSigSlotMeta& sm : tmpl.sig_slots) {
    if (sm.slot >= sc.template_sig_table.size()) {
      return false;
    }
    const SignalId sid = sc.template_sig_table[sm.slot];
    if (!sid.IsValid() || sid.Index() >= design_.signals.size()) {
      return false;
    }
    const ir::SimSignal& s = design_.signals[sid.Index()];
    if (s.hvl_kind != ir::HvlKind::kNone || s.is_real || s.is_user_nettype || s.width != sm.width ||
        s.is_signed != sm.is_signed || s.four_state != sm.four_state) {
      return false;
    }
  }
  for (const ir::TemplateArrSlotMeta& am : tmpl.arr_slots) {
    if (am.slot >= sc.template_arr_table.size()) {
      return false;
    }
    const ArrayId aid = sc.template_arr_table[am.slot];
    if (!aid.IsValid() || aid.Index() >= design_.arrays.size()) {
      return false;
    }
    const ir::SimArray& a = design_.arrays[aid.Index()];
    if (a.hvl_elem_kind != ir::HvlKind::kNone || a.elem_width != am.elem_width ||
        a.elem_signed != am.elem_signed || a.elem_four_state != am.elem_four_state ||
        a.dims.size() != am.dim_count) {
      return false;
    }
  }

  std::optional<ir::NetDriverTarget> net_target;
  if (tmpl.kind == ir::SimProcessKind::kContinuousAssign) {
    if (tmpl.cont_net_width > 0u) {
      if (tmpl.cont_net_target_slot >= sc.template_sig_table.size()) {
        return false;
      }
      const SignalId tsig = sc.template_sig_table[tmpl.cont_net_target_slot];
      if (!tsig.IsValid() || tsig.Index() >= design_.signals.size()) {
        return false;
      }
      const ir::SimSignal& s = design_.signals[tsig.Index()];
      if (!s.backing_net.IsValid() || s.backing_net.Index() >= design_.nets.size() ||
          tmpl.cont_net_slice_lsb + tmpl.cont_net_width > s.width) {
        return false;
      }
      const ir::SimNet& net = design_.nets[s.backing_net.Index()];
      if (net.is_real || net.resolution_fn.has_value()) {
        return false;
      }
      net_target = AllocNetDriver(tsig, tmpl.cont_net_slice_lsb, tmpl.cont_net_width, loc);
    } else if (tmpl.body != nullptr) {
      if (const auto* as = std::get_if<ir::AssignIrStmt>(&tmpl.body->node); as != nullptr) {
        if (const auto* sl = std::get_if<ir::SignalLval>(&as->lhs.target);
            sl != nullptr && (!sl->slice.has_value() ||
                              (sl->slice->parent == nullptr && sl->slice->lsb_expr == nullptr))) {
          const SignalId tsig = ir::ResolveTemplateSignal(sl->signal, sc.template_sig_table);
          if (!tsig.IsValid() || tsig.Index() >= design_.signals.size() ||
              design_.signals[tsig.Index()].backing_net.IsValid()) {
            return false;
          }
        }
      }
    }
  }

  ir::SimProcess proc;
  proc.id = ProcessId(static_cast<uint32_t>(design_.processes.size()));
  proc.scope = ctx.scope_id;
  proc.template_id = it->second;
  proc.kind = tmpl.kind;
  proc.cont_net_target = std::move(net_target);
  proc.loc = loc;
  design_.processes.push_back(std::move(proc));
  return true;
}

void Lowerer::TryRegisterProcessTemplate(size_t sidx, const ProcessTemplateKey& key,
                                         size_t proc_idx) {
  if (saw_nonlocal_ref_ || proc_idx >= design_.processes.size() ||
      process_template_cache_.contains(key)) {
    return;
  }
  ir::SimProcess& proc = design_.processes[proc_idx];
  if (proc.template_id.IsValid() || proc.is_reactive || proc.is_var_init ||
      proc.gate_spec.has_value() || var_init_proc_ids_.contains(static_cast<uint32_t>(proc_idx))) {
    return;
  }
  if (proc.kind != ir::SimProcessKind::kAlwaysComb && proc.kind != ir::SimProcessKind::kAlwaysFf &&
      proc.kind != ir::SimProcessKind::kAlways && proc.kind != ir::SimProcessKind::kAlwaysLatch &&
      proc.kind != ir::SimProcessKind::kContinuousAssign) {
    return;
  }
  for (const ir::LocalSlotMeta& lm : proc.locals) {
    if (lm.hvl_kind != ir::HvlKind::kNone || lm.is_real || !lm.embedded_handle_offsets.empty()) {
      return;
    }
  }

  EnsureScopeTemplateTables(sidx);
  const ir::SimScope& sc = design_.scopes[scopes_[sidx].scope_id.Index()];

  // Prototype Injectivity Guard: every valid SignalId/ArrayId in this prototype scope must be
  // unique.
  std::unordered_map<uint32_t, uint32_t> sig_to_slot;
  sig_to_slot.reserve(sc.template_sig_table.size());
  for (uint32_t slot = 0u; slot < static_cast<uint32_t>(sc.template_sig_table.size()); ++slot) {
    const SignalId sid = sc.template_sig_table[slot];
    if (sid.IsValid() && !sig_to_slot.emplace(sid.raw, slot).second) {
      return;
    }
  }
  std::unordered_map<uint32_t, uint32_t> arr_to_slot;
  arr_to_slot.reserve(sc.template_arr_table.size());
  for (uint32_t slot = 0u; slot < static_cast<uint32_t>(sc.template_arr_table.size()); ++slot) {
    const ArrayId aid = sc.template_arr_table[slot];
    if (aid.IsValid() && !arr_to_slot.emplace(aid.raw, slot).second) {
      return;
    }
  }

  std::unordered_set<uint32_t> used_sig_slots;
  std::unordered_set<uint32_t> used_arr_slots;
  uint32_t net_target_slot = 0u;
  uint32_t net_slice_lsb = 0u;
  uint32_t net_width = 0u;
  if (!ValidateProcessTemplateCandidate(
          design_, proc, sig_to_slot, arr_to_slot,
          [this](uint32_t sub_id) { return IsSubprogramTemplatePure(sub_id); }, used_sig_slots,
          used_arr_slots, net_target_slot, net_slice_lsb, net_width)) {
    return;
  }

  RewriteProcessTemplateSlots(proc, sig_to_slot, arr_to_slot);

  ir::ProcessTemplate tmpl;
  tmpl.id = ir::TemplateId(static_cast<uint32_t>(design_.process_templates.size()));
  tmpl.kind = proc.kind;
  tmpl.locals = std::move(proc.locals);
  tmpl.body = std::move(proc.body);
  tmpl.cont_rhs = std::move(proc.cont_rhs);
  tmpl.cont_net_target_slot = net_target_slot;
  tmpl.cont_net_slice_lsb = net_slice_lsb;
  tmpl.cont_net_width = net_width;
  tmpl.loc = proc.loc;

  std::vector<uint32_t> sorted_sigs(used_sig_slots.begin(), used_sig_slots.end());
  std::ranges::sort(sorted_sigs);
  tmpl.sig_slots.reserve(sorted_sigs.size());
  for (uint32_t slot : sorted_sigs) {
    const ir::SimSignal& s = design_.signals[sc.template_sig_table[slot].Index()];
    tmpl.sig_slots.push_back(ir::TemplateSigSlotMeta{
        .slot = slot, .width = s.width, .is_signed = s.is_signed, .four_state = s.four_state});
  }
  std::vector<uint32_t> sorted_arrs(used_arr_slots.begin(), used_arr_slots.end());
  std::ranges::sort(sorted_arrs);
  tmpl.arr_slots.reserve(sorted_arrs.size());
  for (uint32_t slot : sorted_arrs) {
    const ir::SimArray& a = design_.arrays[sc.template_arr_table[slot].Index()];
    tmpl.arr_slots.push_back(ir::TemplateArrSlotMeta{
        .slot = slot,
        .elem_width = a.elem_width,
        .elem_signed = a.elem_signed,
        .elem_four_state = a.elem_four_state,
        .dim_count = static_cast<uint32_t>(a.dims.size()),
    });
  }

  const ir::TemplateId tid = tmpl.id;
  design_.process_templates.push_back(std::move(tmpl));
  process_template_cache_.emplace(key, tid);
  proc.template_id = tid;
}

Status Lowerer::LowerContinuousAssignWithTemplate(size_t sidx, size_t item_idx,
                                                  const lang::ContinuousAssignDecl& ca) {
  const bool eligible =
      IsScopeTemplateEligible(sidx) && ca.drive_strength.Empty() &&
      ExtractDelayTupleAfterLoc(ca.loc, sidx, /*stop_at_lparen_non_strength=*/true).Empty();
  if (eligible) {
    const ScopeContext& ctx = scopes_[sidx];
    const ir::SimScope& sc = design_.scopes[ctx.scope_id.Index()];
    ProcessTemplateKey key{
        .body = ctx.elab->canonical_body.get(),
        .kind = TemplateItemKind::kContinuousAssign,
        .item_index = static_cast<uint32_t>(item_idx),
        .ts_unit_exp = sc.timescale.unit_exp,
        .ts_prec_exp = sc.timescale.precision_exp,
        .has_timescale = sc.has_timescale,
        .is_net_target = false,
    };
    if (TryInstantiateProcessTemplate(sidx, key, ca.loc)) {
      return OkStatus();
    }
    key.is_net_target = true;
    if (TryInstantiateProcessTemplate(sidx, key, ca.loc)) {
      return OkStatus();
    }
    const ScopedNonLocalRefTracker nonlocal_guard(saw_nonlocal_ref_);
    const size_t proc_start = design_.processes.size();
    const size_t static_init_start = static_stream_inits_.size();
    const size_t err_start = diags_ != nullptr ? diags_->ErrorCount() : 0u;
    SVPP_RETURN_IF_ERROR(LowerContinuousAssign(sidx, ca));
    const size_t err_end = diags_ != nullptr ? diags_->ErrorCount() : 0u;
    if (!saw_nonlocal_ref_ && err_end == err_start && design_.processes.size() == proc_start + 1u &&
        static_stream_inits_.size() == static_init_start) {
      key.is_net_target = design_.processes[proc_start].cont_net_target.has_value();
      TryRegisterProcessTemplate(sidx, key, proc_start);
    }
    return OkStatus();
  }
  return LowerContinuousAssign(sidx, ca);
}

Status Lowerer::LowerProceduralProcessWithTemplate(size_t sidx, size_t item_idx,
                                                   const lang::ProcessDecl& p) {
  const ScopeContext& ctx = scopes_[sidx];
  const lang::ElaboratedInstance& elab = *ctx.elab;
  const bool kind_ok =
      p.kind == lang::ProcessKind::kAlways || p.kind == lang::ProcessKind::kAlwaysComb ||
      p.kind == lang::ProcessKind::kAlwaysFf || p.kind == lang::ProcessKind::kAlwaysLatch;
  const bool eligible = kind_ok && IsScopeTemplateEligible(sidx);
  ProcessTemplateKey key{};
  if (eligible) {
    const ir::SimScope& sc = design_.scopes[ctx.scope_id.Index()];
    key = ProcessTemplateKey{
        .body = elab.canonical_body.get(),
        .kind = TemplateItemKind::kProcess,
        .item_index = static_cast<uint32_t>(item_idx),
        .ts_unit_exp = sc.timescale.unit_exp,
        .ts_prec_exp = sc.timescale.precision_exp,
        .has_timescale = sc.has_timescale,
        .is_net_target = false,
    };
    if (TryInstantiateProcessTemplate(sidx, key, p.loc)) {
      return OkStatus();
    }
  }

  ir::SimProcess proc;
  proc.id = ProcessId(static_cast<uint32_t>(design_.processes.size()));
  proc.scope = ctx.scope_id;
  proc.is_reactive = elab.is_program;
  proc.loc = p.loc;
  switch (p.kind) {
    case lang::ProcessKind::kInitial:
      proc.kind = ir::SimProcessKind::kInitial;
      break;
    case lang::ProcessKind::kFinal:
      proc.kind = ir::SimProcessKind::kFinal;
      break;
    case lang::ProcessKind::kAlways:
      proc.kind = ir::SimProcessKind::kAlways;
      break;
    case lang::ProcessKind::kAlwaysComb:
      proc.kind = ir::SimProcessKind::kAlwaysComb;
      break;
    case lang::ProcessKind::kAlwaysFf:
      proc.kind = ir::SimProcessKind::kAlwaysFf;
      break;
    case lang::ProcessKind::kAlwaysLatch:
      proc.kind = ir::SimProcessKind::kAlwaysLatch;
      break;
  }
  const ScopedValue proc_clock_guard(current_proc_clock_,
                                     std::optional<std::pair<SignalId, ir::IrEdge>>{});
  if (p.body != nullptr) {
    if (const auto* evc = std::get_if<lang::EventCtrlStmt>(&p.body->node); evc != nullptr) {
      current_proc_clock_ = ResolveSampledFuncClock(&evc->control, sidx);
    }
  }
  const ScopedNonLocalRefTracker nonlocal_guard(saw_nonlocal_ref_);
  const size_t static_init_start = static_stream_inits_.size();
  const size_t err_start = diags_ != nullptr ? diags_->ErrorCount() : 0u;
  LocalFrameBuilder fb;
  fb.slots = &proc.locals;
  SVPP_ASSIGN_OR_RETURN(auto body, LowerStmt(*p.body, sidx, &fb, ""));
  proc.body = std::move(body);
  const size_t proc_idx = design_.processes.size();
  design_.processes.push_back(std::move(proc));
  const size_t err_end = diags_ != nullptr ? diags_->ErrorCount() : 0u;
  if (eligible && !saw_nonlocal_ref_ && err_end == err_start &&
      static_stream_inits_.size() == static_init_start) {
    TryRegisterProcessTemplate(sidx, key, proc_idx);
  }
  return OkStatus();
}

void Lowerer::CollectTemplatedAlwaysFfDrivers(
    std::unordered_map<size_t, std::vector<FfBitRangeWrite>>& sig_writes,
    std::unordered_map<size_t, std::vector<FfArrayElemWrite>>& arr_writes) const {
  if (design_.process_templates.empty()) {
    return;
  }
  std::vector<TemplateDriverSummary> summaries(design_.process_templates.size());
  for (size_t ti = 0u; ti < design_.process_templates.size(); ++ti) {
    const ir::ProcessTemplate& tmpl = design_.process_templates[ti];
    if (tmpl.body != nullptr) {
      CollectTemplateStmtDrivers(design_, tmpl, *tmpl.body, summaries[ti]);
    }
  }
  for (size_t pi = 0u; pi < design_.processes.size(); ++pi) {
    const ir::SimProcess& proc = design_.processes[pi];
    if (!proc.template_id.IsValid() || proc.template_id.Index() >= summaries.size() ||
        var_init_proc_ids_.contains(static_cast<uint32_t>(pi))) {
      continue;
    }
    const auto pidx = static_cast<uint32_t>(pi);
    const TemplateDriverSummary& sum = summaries[proc.template_id.Index()];
    const auto sig_tbl = design_.ProcessSigTable(proc);
    const auto arr_tbl = design_.ProcessArrTable(proc);
    for (const TemplateSigDriverDesc& sd : sum.sig_writes) {
      if (sd.slot < sig_tbl.size()) {
        const SignalId sid = sig_tbl[sd.slot];
        if (sid.IsValid() && sid.Index() < design_.signals.size()) {
          sig_writes[sid.Index()].push_back(FfBitRangeWrite{
              .proc_idx = pidx, .kind = proc.kind, .slice = sd.slice, .loc = sd.loc});
        }
      }
    }
    for (const TemplateArrDriverDesc& ad : sum.arr_writes) {
      if (ad.slot < arr_tbl.size()) {
        const ArrayId aid = arr_tbl[ad.slot];
        if (aid.IsValid() && aid.Index() < design_.arrays.size()) {
          arr_writes[aid.Index()].push_back(FfArrayElemWrite{.proc_idx = pidx,
                                                             .kind = proc.kind,
                                                             .const_indices = ad.const_indices,
                                                             .elem_slice = ad.elem_slice,
                                                             .loc = ad.loc});
        }
      }
    }
  }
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
  auto rec_vec = [&](const std::vector<ir::IrStmtPtr>& stmts) {
    for (const ir::IrStmtPtr& st : stmts) {
      CollectStmtWrites(*st, out, out_arrays);
    }
  };
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          rec_vec(node.stmts);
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
          rec_vec(node.init);
          rec_vec(node.step);
          CollectStmtWrites(*node.body, out, out_arrays);
        } else if constexpr (kIsAny<T, ir::WhileIrStmt, ir::RepeatIrStmt, ir::ForeverIrStmt,
                                    ir::DelayIrStmt, ir::EventWaitIrStmt>) {
          CollectStmtWrites(*node.body, out, out_arrays);
        }
      },
      s.node);
}

Status Lowerer::LowerGateInst(size_t sidx, const lang::GateInstDecl& gate) {
  if (gate.kind == lang::GateKind::kSwitchUni || gate.kind == lang::GateKind::kSwitchBidi ||
      gate.kind == lang::GateKind::kPull) {
    return LowerSwitchOrPullInst(sidx, gate);
  }
  if (gate.terminals.size() < 2) {
    return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                       "gate primitive requires at least 2 terminals", gate.loc));
  }
  const ScopeContext& ctx = scopes_[sidx];
  const ir::SimGateKind gk = ConvertGateKind(gate.kind);
  const bool is_tristate = (gk == ir::SimGateKind::kBufif0 || gk == ir::SimGateKind::kBufif1 ||
                            gk == ir::SimGateKind::kNotif0 || gk == ir::SimGateKind::kNotif1);
  const double scale = ScopeScale(design_, ctx.scope_id);
  const ir::DelayTuple gate_delays =
      ExtractDelayTupleAfterLoc(gate.loc, sidx, /*stop_at_lparen_non_strength=*/true);
  const std::string prim_label = gate.inst_name.empty() ? gate.primitive_kw : gate.inst_name;
  const size_t proc_start = design_.processes.size();

  uint32_t gate_width = 1;
  if (gate.array_range.has_value() && gate.array_range->msb != nullptr &&
      gate.array_range->lsb != nullptr) {
    SVPP_ASSIGN_OR_RETURN(const int64_t hi, EvalStaticI64(*gate.array_range->msb, sidx));
    SVPP_ASSIGN_OR_RETURN(const int64_t lo, EvalStaticI64(*gate.array_range->lsb, sidx));
    gate_width = static_cast<uint32_t>(std::abs(hi - lo) + 1);
  }

  // Check if terminal[0] (output) is an `inout` aliased port (whole vector or bit-select).
  if (auto st = TryLowerInoutGate(sidx, gate, gk, is_tristate); st.has_value()) {
    if (st->has_value() && (!gate.drive_strength.Empty() || !gate_delays.Empty())) {
      for (size_t pi = proc_start; pi < design_.processes.size(); ++pi) {
        const ir::SimProcess& p = design_.processes[pi];
        if (p.gate_spec.has_value() && p.gate_spec->net_target.has_value()) {
          RegisterDriverStrengthDelay(p.gate_spec->net_target->net, p.gate_spec->net_target->driver,
                                      SignalId::Invalid(), p.id, ctx.scope_id, prim_label,
                                      gate.drive_strength, gate_delays, scale);
        }
      }
    }
    return std::move(*st);
  }

  SVPP_ASSIGN_OR_RETURN(ir::IrLvalue out_lval, LowerLvalue(*gate.terminals[0], sidx, nullptr));
  if (!gate.array_range.has_value()) {
    gate_width = out_lval.width;
  }

  SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr data_e,
                        LowerExpr(*gate.terminals[1], sidx, nullptr, nullptr, ""));
  ir::IrExprPtr ctrl_e;
  std::vector<ir::IrExprPtr> extra;
  if (is_tristate) {
    if (gate.terminals.size() < 3) {
      return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                         "tri-state gate requires control terminal", gate.loc));
    }
    SVPP_ASSIGN_OR_RETURN(ctrl_e, LowerExpr(*gate.terminals[2], sidx, nullptr, nullptr, ""));
  } else {
    for (size_t i = 2; i < gate.terminals.size(); ++i) {
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ei,
                            LowerExpr(*gate.terminals[i], sidx, nullptr, nullptr, ""));
      extra.push_back(std::move(ei));
    }
  }

  ir::GateEvalSpec spec;
  spec.kind = gk;
  spec.width = gate_width;
  spec.data_expr = std::move(data_e);
  spec.ctrl_expr = std::move(ctrl_e);
  spec.extra_inputs = std::move(extra);

  if (auto ndt = TryAllocNetDriverForLval(out_lval, gate.loc); ndt.has_value()) {
    spec.net_target = *ndt;
  } else {
    spec.direct_target = std::move(out_lval);
  }

  ir::SimProcess proc;
  proc.id = ProcessId(static_cast<uint32_t>(design_.processes.size()));
  proc.scope = ctx.scope_id;
  proc.kind = ir::SimProcessKind::kGatePrimitive;
  proc.loc = gate.loc;
  const NetId drv_net = spec.net_target.has_value() ? spec.net_target->net : NetId::Invalid();
  const DriverId drv_id =
      spec.net_target.has_value() ? spec.net_target->driver : DriverId::Invalid();
  SignalId direct_sig = SignalId::Invalid();
  if (!drv_net.IsValid() && spec.direct_target.has_value()) {
    if (const auto* sl = std::get_if<ir::SignalLval>(&spec.direct_target->target); sl != nullptr) {
      direct_sig = sl->signal;
    }
  }
  proc.gate_spec = std::move(spec);
  design_.processes.push_back(std::move(proc));
  RegisterDriverStrengthDelay(drv_net, drv_id, direct_sig, design_.processes.back().id,
                              ctx.scope_id, prim_label, gate.drive_strength, gate_delays, scale);
  return OkStatus();
}

}  // namespace svpp::frontend::detail
