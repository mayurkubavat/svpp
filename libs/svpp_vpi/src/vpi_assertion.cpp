// =============================================================================
// libs/svpp_vpi/src/vpi_assertion.cpp — IEEE 1800-2023 §39 Assertion VPI API
// =============================================================================
//
// @file vpi_assertion.cpp
// @brief Implements IEEE 1800-2023 Clause 39 assertion handle discovery,
//        property/info introspection (`vpi_get_assertion_info`), assertion
//        control (`vpi_control`), and zero-overhead-when-off callback dispatch
//        (`vpi_register_assertion_cb`).
// =============================================================================

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "vpi_internal.hpp"

namespace svpp::vpi {

namespace {

constexpr uint32_t kAmbiguousAssertionId = 0xFFFF'FFFFu;

[[nodiscard]] std::string MakeScopedAssertionKey(ScopeId sc, std::string_view label) {
  return fmt::format("{}#{}", sc.raw, label);
}

void InsertUniqueLabel(std::unordered_map<std::string, uint32_t>& map, const std::string& key,
                       uint32_t aid) {
  if (key.empty())
    return;
  if (const auto [it, inserted] = map.try_emplace(key, aid); !inserted && it->second != aid) {
    it->second = kAmbiguousAssertionId;
  }
}

[[nodiscard]] vpiHandle ResolveAllowedSignalHandle(VpiSession::Impl& ctx, SignalId sig) {
  if (!sig.IsValid())
    return nullptr;
  const auto sit = ctx.signal_handles.find(static_cast<uint32_t>(sig.Index()));
  if (sit == ctx.signal_handles.end())
    return nullptr;
  const HandleObj* sobj = ctx.ResolveHandle(sit->second);
  return (sobj != nullptr && IsHandleVpiAllowed(ctx, *sobj)) ? sit->second : nullptr;
}

constexpr std::array<PLI_INT32, 10> kSysAssertionReasons = {
    cbAssertionSysInitialized, cbAssertionSysStart,  cbAssertionSysStop, cbAssertionSysEnd,
    cbAssertionSysReset,       cbAssertionSysOn,     cbAssertionSysOff,  cbAssertionSysKill,
    cbAssertionSysLock,        cbAssertionSysUnlock,
};
constexpr std::array<PLI_INT32, 13> kPerAssertionReasons = {
    cbAssertionStart,
    cbAssertionSuccess,
    cbAssertionFailure,
    cbAssertionStepSuccess,
    cbAssertionStepFailure,
    cbAssertionDisable,
    cbAssertionEnable,
    cbAssertionReset,
    cbAssertionKill,
    cbAssertionVacuousSuccess,
    cbAssertionDisabledEvaluation,
    cbAssertionLock,
    cbAssertionUnlock,
};
constexpr std::array<PLI_INT32, 9> kPerAssertionControlOps = {
    vpiAssertionLock,       vpiAssertionUnlock,      vpiAssertionDisable,
    vpiAssertionEnable,     vpiAssertionReset,       vpiAssertionKill,
    vpiAssertionEnableStep, vpiAssertionDisableStep, vpiAssertionClockSteps,
};
constexpr std::array<PLI_INT32, 7> kSysAssertionControlOps = {
    vpiAssertionSysLock, vpiAssertionSysUnlock, vpiAssertionSysOn,    vpiAssertionSysOff,
    vpiAssertionSysKill, vpiAssertionSysEnd,    vpiAssertionSysReset,
};

[[nodiscard]] std::string LocalLabelSuffix(std::string_view path) {
  const size_t dot = path.rfind('.');
  return (dot != std::string_view::npos && dot + 1u < path.size())
             ? std::string(path.substr(dot + 1u))
             : std::string(path);
}

[[nodiscard]] PLI_INT32 KindToVpi(ir::AssertKind kind, bool concurrent) noexcept {
  if (kind == ir::AssertKind::kAssume)
    return concurrent ? vpiAssume : vpiImmediateAssume;
  if (kind == ir::AssertKind::kCover)
    return concurrent ? vpiCover : vpiImmediateCover;
  return concurrent ? vpiAssert : vpiImmediateAssert;
}

[[nodiscard]] const char* AssertionVpiTypeStr(PLI_INT32 t) noexcept {
  switch (t) {
    case vpiAssert:
      return "vpiAssert";
    case vpiAssume:
      return "vpiAssume";
    case vpiCover:
      return "vpiCover";
    case vpiRestrict:
      return "vpiRestrict";
    case vpiImmediateAssert:
      return "vpiImmediateAssert";
    case vpiImmediateAssume:
      return "vpiImmediateAssume";
    case vpiImmediateCover:
      return "vpiImmediateCover";
    default:
      return "vpiAssertion";
  }
}

[[nodiscard]] std::string ResolveSourceFilePath(const ir::SimDesign& design, uint32_t file_id) {
  for (const auto& f : design.files) {
    if (f.id == file_id)
      return f.path;
  }
  return {};
}

[[nodiscard]] SignalId ExtractPrimarySignal(const ir::IrExpr* e) noexcept {
  if (e == nullptr)
    return SignalId::Invalid();
  if (const auto* sr = std::get_if<ir::SignalReadExpr>(&e->node))
    return sr->signal;
  if (const auto* un = std::get_if<ir::UnaryIrExpr>(&e->node))
    return ExtractPrimarySignal(un->operand.get());
  if (const auto* bin = std::get_if<ir::BinaryIrExpr>(&e->node)) {
    const SignalId l = ExtractPrimarySignal(bin->lhs.get());
    return l.IsValid() ? l : ExtractPrimarySignal(bin->rhs.get());
  }
  const auto* t = std::get_if<ir::TernaryIrExpr>(&e->node);
  return t != nullptr ? ExtractPrimarySignal(t->cond.get()) : SignalId::Invalid();
}

[[nodiscard]] SignalId ExtractSeqSignal(const ir::SvaSeqNode* seq) noexcept {
  if (seq == nullptr)
    return SignalId::Invalid();
  if (const SignalId s = ExtractPrimarySignal(seq->expr.get()); s.IsValid())
    return s;
  const SignalId r = ExtractSeqSignal(seq->rhs.get());
  return r.IsValid() ? r : ExtractSeqSignal(seq->lhs.get());
}

[[nodiscard]] SignalId ExtractPropSignal(const ir::SvaPropNode* p) noexcept {
  if (p == nullptr)
    return SignalId::Invalid();
  const bool is_impl = (p->kind == ir::SvaPropNode::Kind::kOverlapImpl ||
                        p->kind == ir::SvaPropNode::Kind::kNonOverlapImpl);
  for (const ir::SvaPropNode* ch :
       {is_impl ? p->rhs.get() : p->lhs.get(), is_impl ? p->lhs.get() : p->rhs.get()}) {
    if (const SignalId c = ExtractPropSignal(ch); c.IsValid())
      return c;
  }
  const SignalId s = ExtractSeqSignal(p->seq.get());
  return s.IsValid() ? s : ExtractPrimarySignal(p->cond.get());
}

[[nodiscard]] SignalId ExtractConcurrentFailSignal(const ir::SimConcurrentAssert& a) noexcept {
  if (const SignalId s = ExtractPropSignal(a.root_prop.get()); s.IsValid())
    return s;
  for (auto it = a.consequent.rbegin(); it != a.consequent.rend(); ++it) {
    if (const SignalId s = ExtractPrimarySignal(it->expr.get()); s.IsValid())
      return s;
  }
  for (const auto& step : a.antecedent) {
    if (const SignalId s = ExtractPrimarySignal(step.expr.get()); s.IsValid())
      return s;
  }
  return SignalId::Invalid();
}

[[nodiscard]] const HandleObj* ResolveAssertionObj(VpiSession::Impl& ctx, vpiHandle h,
                                                   const char* op_name) {
  const HandleObj* obj = ctx.ResolveHandle(h);
  if (obj == nullptr || obj->kind != HandleKind::kAssertion ||
      obj->index >= ctx.assertions.size()) {
    return nullptr;
  }
  if (!IsHandleVpiAllowed(ctx, *obj)) {
    ctx.RecordError(vpiError, "VPI_IP_PROTECTED",
                    fmt::format("{} denied by IEEE 1735 IP protection rights", op_name));
    return nullptr;
  }
  return obj;
}

void FillVpiSimTime(uint64_t t, s_vpi_time& out) noexcept {
  out.type = vpiSimTime;
  out.high = static_cast<PLI_UINT32>(t >> 32u);
  out.low = static_cast<PLI_UINT32>(t & 0xFFFF'FFFFu);
  out.real = static_cast<double>(t);
}

[[nodiscard]] std::optional<uint32_t> ParseStartedCycle(std::string_view msg) noexcept {
  constexpr std::string_view kNeedle = "started cycle ";
  const size_t pos = msg.find(kNeedle);
  if (pos == std::string_view::npos) {
    return std::nullopt;
  }
  const std::string_view rest = msg.substr(pos + kNeedle.size());
  uint32_t val = 0u;
  const auto [ptr, ec] = std::from_chars(rest.data(), rest.data() + rest.size(), val);
  return (ec == std::errc{} && ptr != rest.data()) ? std::optional<uint32_t>(val) : std::nullopt;
}

[[nodiscard]] bool IsSystemAssertionReason(PLI_INT32 reason) noexcept {
  return std::ranges::find(kSysAssertionReasons, reason) != kSysAssertionReasons.end();
}

[[nodiscard]] bool IsValidAssertionCbReason(PLI_INT32 reason) noexcept {
  return IsSystemAssertionReason(reason) ||
         std::ranges::find(kPerAssertionReasons, reason) != kPerAssertionReasons.end();
}

void RegisterAssertionClockWatch(VpiSession::Impl& ctx, SignalId sig, ir::IrEdge edge) {
  if (!sig.IsValid() || sig.Index() >= ctx.design.signals.size()) {
    return;
  }
  const uint64_t key = MakeAssertionClockKey(sig, edge);
  if (ctx.assertion_clk_history.contains(key)) {
    return;
  }
  AssertionClockHistory hist{.sig = sig, .edge = edge};
  if (const auto v = ctx.kernel.State().ReadEffective(sig); v.has_value() && v->Width() > 0u) {
    hist.prev_bit = v->Bit(0u);
    hist.has_prev = true;
  }
  ctx.assertion_clk_history.emplace(key, std::move(hist));
  ctx.assertion_clk_keys_by_sig[sig.raw].push_back(key);
}

void RegisterAssertionEntry(VpiSession::Impl& ctx, AssertionEntry entry,
                            std::string_view extra_path = {}) {
  const auto aid = static_cast<uint32_t>(ctx.assertions.size());
  entry.id = aid;
  entry.handle = ctx.AllocStatic(HandleKind::kAssertion, aid);
  ctx.assertion_by_path.try_emplace(entry.full_name, aid);
  if (!extra_path.empty() && extra_path != entry.full_name) {
    ctx.assertion_by_path.try_emplace(std::string(extra_path), aid);
  }
  if (entry.scope.IsValid()) {
    for (std::string_view k : {std::string_view(entry.event_label),
                               std::string_view(entry.full_name), std::string_view(entry.name)}) {
      ctx.assertion_by_scoped_label.try_emplace(MakeScopedAssertionKey(entry.scope, k), aid);
    }
  }
  InsertUniqueLabel(ctx.assertion_by_event_label, entry.event_label, aid);
  InsertUniqueLabel(ctx.assertion_by_event_label, entry.full_name, aid);
  ctx.assertions.push_back(std::move(entry));
}

void AddImmediateAssertionEntry(VpiSession::Impl& ctx, const ir::IrStmt& stmt,
                                const ir::AssertIrStmt& as, ScopeId sc,
                                std::unordered_set<std::string>& seen_keys) {
  const char* pfx = (as.defer_kind == ir::AssertDeferKind::kObserved) ? "def0"
                    : (as.defer_kind == ir::AssertDeferKind::kFinal)  ? "final"
                                                                      : "imm";
  const std::string ev_lbl =
      as.label.empty() ? fmt::format("{}_assert_L{}", pfx, stmt.loc.line) : as.label;
  std::string full_name = ev_lbl;
  if (sc.IsValid() && sc.Index() < ctx.design.scopes.size()) {
    const std::string sp = ctx.design.scopes[sc.Index()].full_path + ".";
    if (!ev_lbl.starts_with(sp)) {
      full_name = sp + ev_lbl;
    }
  }
  const std::string dedup =
      fmt::format("{}:{}:{}", sc.IsValid() ? sc.raw : 0xFFFF'FFFFu, full_name, stmt.loc.line);
  if (!seen_keys.insert(dedup).second) {
    return;
  }
  RegisterAssertionEntry(ctx, AssertionEntry{
                                  .scope = sc,
                                  .primary_expr_sig = ExtractPrimarySignal(as.cond.get()),
                                  .name = LocalLabelSuffix(full_name),
                                  .full_name = full_name,
                                  .event_label = ev_lbl,
                                  .vpi_type = KindToVpi(as.kind, /*concurrent=*/false),
                                  .is_concurrent = false,
                                  .is_deferred = (as.defer_kind != ir::AssertDeferKind::kImmediate),
                                  .is_final = (as.defer_kind == ir::AssertDeferKind::kFinal),
                                  .loc = stmt.loc,
                              });
}

void CollectImmediateAssertsInStmt(VpiSession::Impl& ctx, const ir::IrStmt* stmt, ScopeId sc,
                                   std::unordered_set<std::string>& seen_keys) {
  if (stmt == nullptr) {
    return;
  }
  auto walk = [&](const ir::IrStmt* s, ScopeId scope) {
    CollectImmediateAssertsInStmt(ctx, s, scope, seen_keys);
  };
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          for (const auto& s : node.stmts)
            walk(s.get(), sc);
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          walk(node.then_branch.get(), sc);
          walk(node.else_branch.get(), sc);
        } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          for (const auto& item : node.items)
            walk(item.body.get(), sc);
        } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
          for (const auto& s : node.init)
            walk(s.get(), sc);
          for (const auto& s : node.step)
            walk(s.get(), sc);
          walk(node.body.get(), sc);
        } else if constexpr (std::is_same_v<T, ir::WhileIrStmt> ||
                             std::is_same_v<T, ir::RepeatIrStmt> ||
                             std::is_same_v<T, ir::ForeverIrStmt> ||
                             std::is_same_v<T, ir::DelayIrStmt> ||
                             std::is_same_v<T, ir::EventWaitIrStmt> ||
                             std::is_same_v<T, ir::WaitCondIrStmt> ||
                             std::is_same_v<T, ir::CycleDelayIrStmt>) {
          walk(node.body.get(), sc);
        } else if constexpr (std::is_same_v<T, ir::ForkIrStmt>) {
          for (const auto& b : node.branches)
            walk(b.get(), sc);
        } else if constexpr (std::is_same_v<T, ir::ExpectIrStmt>) {
          walk(node.pass_stmt.get(), sc);
          walk(node.fail_stmt.get(), sc);
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::AssertIrStmt>>) {
          if (node != nullptr) {
            const ScopeId asc = sc.IsValid() ? sc : node->scope;
            AddImmediateAssertionEntry(ctx, *stmt, *node, asc, seen_keys);
            walk(node->pass_stmt.get(), asc);
            walk(node->fail_stmt.get(), asc);
          }
        }
      },
      stmt->node);
}

[[nodiscard]] uint64_t ResolveAttemptStartTime(const VpiSession::Impl& ctx,
                                               const AssertionEntry* entry,
                                               const sim::AssertionEvent& event) noexcept {
  if (entry == nullptr || !event.is_concurrent || !entry->clock_sig.IsValid() ||
      event.cycle == 0u) {
    return event.time;
  }
  const auto start_cycle = ParseStartedCycle(event.message);
  if (!start_cycle.has_value() || *start_cycle > event.cycle) {
    return event.time;
  }
  const auto hit =
      ctx.assertion_clk_history.find(MakeAssertionClockKey(entry->clock_sig, entry->clock_edge));
  if (hit == ctx.assertion_clk_history.end() || hit->second.edge_times.empty()) {
    return event.time;
  }
  const auto& times = hit->second.edge_times;
  size_t cur_idx = times.size();
  while (cur_idx > 0u && times[cur_idx - 1u] > event.time) {
    --cur_idx;
  }
  if (cur_idx == 0u) {
    return event.time;
  }
  const uint32_t delta = event.cycle - *start_cycle;
  const size_t end_pos = cur_idx - 1u;
  return (delta > end_pos) ? times.front() : times[end_pos - delta];
}

void FireMatchingAssertionCbs(VpiSession::Impl& ctx, PLI_INT32 reason,
                              std::optional<uint32_t> assertion_idx, vpiHandle assertion_handle,
                              s_vpi_time* cb_time, s_vpi_attempt_info* attempt_info) {
  std::vector<std::pair<uint32_t, uint32_t>> snapshot;
  snapshot.reserve(ctx.assertion_cbs.size());
  for (uint32_t i = 0u; i < static_cast<uint32_t>(ctx.assertion_cbs.size()); ++i) {
    const AssertionCbEntry& cb = ctx.assertion_cbs[i];
    if (cb.active && cb.rtn != nullptr && cb.reason == reason &&
        (!cb.assertion_idx.has_value() ||
         (assertion_idx.has_value() && *cb.assertion_idx == *assertion_idx))) {
      snapshot.emplace_back(i, cb.generation);
    }
  }
  if (snapshot.empty()) {
    return;
  }
  ++ctx.dispatch_depth;
  for (const auto& [cb_idx, gen] : snapshot) {
    if (cb_idx < ctx.assertion_cbs.size()) {
      const AssertionCbEntry& cb = ctx.assertion_cbs[cb_idx];
      if (cb.active && cb.generation == gen && cb.rtn != nullptr) {
        (void)cb.rtn(reason, cb_time, assertion_handle, attempt_info, cb.user_data);
      }
    }
  }
  --ctx.dispatch_depth;
  ctx.DrainDeferredFrees();
}

}  // namespace

void VpiSession::Impl::BuildAssertionTable() {
  assertions.clear();
  assertion_by_path.clear();
  assertion_by_event_label.clear();
  assertion_by_scoped_label.clear();
  assertion_clk_history.clear();
  assertion_clk_keys_by_sig.clear();

  for (uint32_t idx = 0u; idx < static_cast<uint32_t>(design.assertions.size()); ++idx) {
    const ir::SimConcurrentAssert& ca = design.assertions[idx];
    if (ca.event_sequence != nullptr) {
      continue;
    }
    RegisterAssertionEntry(*this,
                           AssertionEntry{
                               .concurrent_idx = idx,
                               .scope = ca.scope,
                               .clock_sig = ca.clock_sig,
                               .clock_edge = ca.clock_edge,
                               .primary_expr_sig = ExtractConcurrentFailSignal(ca),
                               .name = LocalLabelSuffix(ca.label),
                               .full_name = ca.label,
                               .event_label = ca.label,
                               .vpi_type = KindToVpi(ca.kind, /*concurrent=*/true),
                               .is_concurrent = true,
                               .loc = ca.loc,
                           },
                           ca.hier_scope_path);
    RegisterAssertionClockWatch(*this, ca.clock_sig, ca.clock_edge);
  }

  std::unordered_set<std::string> seen_imm;
  for (const ir::SimProcess& proc : design.processes) {
    const ir::IrStmt* body = proc.body.get();
    if (body == nullptr && proc.template_id.IsValid() &&
        proc.template_id.Index() < design.process_templates.size()) {
      body = design.process_templates[proc.template_id.Index()].body.get();
    }
    CollectImmediateAssertsInStmt(*this, body, proc.scope, seen_imm);
  }
  for (const ir::SimSubprogram& sub : design.subprograms) {
    for (const auto& stmt : sub.body) {
      CollectImmediateAssertsInStmt(*this, stmt.get(), sub.owner_scope, seen_imm);
    }
  }
}

void VpiSession::Impl::DispatchAssertionEvent(const sim::AssertionEvent& event) {
  if (!has_vpi_assertion_cbs_ || !assertion_sys_enabled) {
    return;
  }
  if (event.scope.IsValid() &&
      !IsScopeHierarchyVpiAllowed(design, event.scope, /*include_self=*/true)) {
    return;
  }
  std::optional<uint32_t> aid;
  if (event.scope.IsValid()) {
    if (const auto sit =
            assertion_by_scoped_label.find(MakeScopedAssertionKey(event.scope, event.label));
        sit != assertion_by_scoped_label.end() && sit->second < assertions.size()) {
      aid = sit->second;
    }
  }
  auto try_unscoped = [&](const std::unordered_map<std::string, uint32_t>& map) {
    if (aid.has_value()) {
      return;
    }
    if (const auto it = map.find(event.label);
        it != map.end() && it->second != kAmbiguousAssertionId && it->second < assertions.size()) {
      const ScopeId cand_sc = assertions[it->second].scope;
      if (!event.scope.IsValid() || !cand_sc.IsValid() || cand_sc == event.scope) {
        aid = it->second;
      }
    }
  };
  try_unscoped(assertion_by_path);
  try_unscoped(assertion_by_event_label);

  const AssertionEntry* entry = aid.has_value() ? &assertions[*aid] : nullptr;
  vpiHandle assertion_handle = nullptr;
  if (entry != nullptr) {
    const HandleObj* hobj = ResolveHandle(entry->handle);
    if (!entry->enabled || hobj == nullptr || !IsHandleVpiAllowed(*this, *hobj)) {
      return;
    }
    assertion_handle = entry->handle;
  }

  s_vpi_time start_tm{};
  FillVpiSimTime(ResolveAttemptStartTime(*this, entry, event), start_tm);
  s_vpi_time event_tm{};
  FillVpiSimTime(event.time, event_tm);
  s_vpi_attempt_info info{};
  info.attemptStartTime = start_tm;
  FireMatchingAssertionCbs(*this, cbAssertionStart, aid, assertion_handle, &start_tm, &info);

  PLI_INT32 reason = cbAssertionSuccess;
  PLI_INT32 secondary_reason = 0;
  if (event.outcome == sim::AssertionOutcome::kFail) {
    reason = cbAssertionFailure;
    if (entry != nullptr) {
      info.detail.failExpr = ResolveAllowedSignalHandle(*this, entry->primary_expr_sig);
    }
  } else if (event.outcome == sim::AssertionOutcome::kVacuous) {
    reason = cbAssertionVacuousSuccess;
  } else if (event.outcome == sim::AssertionOutcome::kDisabled) {
    if (event.message.find("killed") != std::string::npos) {
      reason = cbAssertionKill;
    } else {
      reason = cbAssertionDisabledEvaluation;
      secondary_reason = cbAssertionDisable;
    }
  }
  FireMatchingAssertionCbs(*this, reason, aid, assertion_handle, &event_tm, &info);
  if (secondary_reason != 0 && has_vpi_assertion_cbs_) {
    FireMatchingAssertionCbs(*this, secondary_reason, aid, assertion_handle, &event_tm, &info);
  }
}

void VpiSession::Impl::FireAssertionControlCb(PLI_INT32 reason,
                                              std::optional<uint32_t> assertion_idx) {
  if (!has_vpi_assertion_cbs_) {
    return;
  }
  s_vpi_time now_tm{};
  FillVpiSimTime(kernel.CurrentTime(), now_tm);
  vpiHandle ah = (assertion_idx.has_value() && *assertion_idx < assertions.size())
                     ? assertions[*assertion_idx].handle
                     : nullptr;
  s_vpi_attempt_info info{};
  info.attemptStartTime = now_tm;
  FireMatchingAssertionCbs(*this, reason, assertion_idx, ah, &now_tm,
                           assertion_idx.has_value() ? &info : nullptr);
}

void CollectAssertionIterItems(VpiSession::Impl& ctx, PLI_INT32 type, std::optional<ScopeId> scope,
                               std::vector<vpiHandle>& items) {
  for (const AssertionEntry& entry : ctx.assertions) {
    if ((scope.has_value() && entry.scope != *scope) ||
        (type != vpiAssertion && entry.vpi_type != type)) {
      continue;
    }
    if (const HandleObj* hobj = ctx.ResolveHandle(entry.handle);
        hobj != nullptr && IsHandleVpiAllowed(ctx, *hobj)) {
      items.push_back(entry.handle);
    }
  }
}

vpiHandle FindAssertionByPath(VpiSession::Impl& ctx, std::string_view path) {
  const std::string key(path);
  std::optional<uint32_t> aid;
  if (const auto it = ctx.assertion_by_path.find(key); it != ctx.assertion_by_path.end()) {
    aid = it->second;
  } else if (const auto eit = ctx.assertion_by_event_label.find(key);
             eit != ctx.assertion_by_event_label.end()) {
    aid = eit->second;
  }
  if (!aid.has_value() || *aid >= ctx.assertions.size()) {
    return nullptr;
  }
  const vpiHandle h = ctx.assertions[*aid].handle;
  const HandleObj* hobj = ctx.ResolveHandle(h);
  if (hobj == nullptr || !IsHandleVpiAllowed(ctx, *hobj)) {
    ctx.RecordError(vpiError, "VPI_IP_PROTECTED",
                    "VPI assertion access denied by IEEE 1735 IP protection rights");
    return nullptr;
  }
  return h;
}

vpiHandle GetAssertionRelatedHandle(VpiSession::Impl& ctx, const HandleObj& obj, PLI_INT32 type) {
  if (obj.index >= ctx.assertions.size()) {
    return nullptr;
  }
  const AssertionEntry& e = ctx.assertions[obj.index];
  if (type == vpiScope || type == vpiParent || type == vpiModule || type == vpiInstance) {
    if (e.scope.IsValid() &&
        IsScopeHierarchyVpiAllowed(ctx.design, e.scope, /*include_self=*/false)) {
      const auto it = ctx.scope_handles.find(static_cast<uint32_t>(e.scope.Index()));
      return (it != ctx.scope_handles.end()) ? it->second : nullptr;
    }
  } else if (type == vpiClockingEvent) {
    return ResolveAllowedSignalHandle(ctx, e.clock_sig);
  }
  return nullptr;
}

PLI_INT32 GetAssertionIntProp(VpiSession::Impl& ctx, const HandleObj& obj, PLI_INT32 property) {
  if (obj.index >= ctx.assertions.size()) {
    return 0;
  }
  const AssertionEntry& e = ctx.assertions[obj.index];
  switch (property) {
    case vpiType:
    case vpiAssertionDirective:
      return e.vpi_type;
    case vpiIsFinal:
      return e.is_final ? 1 : 0;
    case vpiIsDeferred:
      return e.is_deferred ? 1 : 0;
    case vpiLineNo:
      return static_cast<PLI_INT32>(e.loc.line);
    default:
      return 0;
  }
}

PLI_BYTE8* GetAssertionStrProp(VpiSession::Impl& ctx, const HandleObj& obj, PLI_INT32 property) {
  if (obj.index >= ctx.assertions.size()) {
    return ctx.InternStr("");
  }
  const AssertionEntry& e = ctx.assertions[obj.index];
  switch (property) {
    case vpiName:
      return ctx.InternStr(e.name);
    case vpiFullName:
      return ctx.InternStr(e.full_name);
    case vpiType:
      return ctx.InternStr(AssertionVpiTypeStr(e.vpi_type));
    case vpiFile:
      return ctx.InternStr(ResolveSourceFilePath(ctx.design, e.loc.file));
    case vpiDefName:
      return ctx.InternStr((e.scope.IsValid() && e.scope.Index() < ctx.design.scopes.size())
                               ? ctx.design.scopes[e.scope.Index()].module_name
                               : std::string{});
    default:
      return ctx.InternStr("");
  }
}

PLI_INT32 RemoveAssertionCb(VpiSession::Impl& ctx, const HandleObj& obj) {
  if (!IsAssertionCbActive(ctx, obj)) {
    return 0;
  }
  ctx.DeactivateAssertionCb(obj.index, /*recycle_handle=*/true);
  return 1;
}

bool IsAssertionCbActive(const VpiSession::Impl& ctx, const HandleObj& obj) noexcept {
  return obj.kind == HandleKind::kAssertionCallback && obj.index < ctx.assertion_cbs.size() &&
         ctx.assertion_cbs[obj.index].active &&
         ctx.assertion_cbs[obj.index].generation == obj.sub_index;
}

bool IsPerAssertionControlOp(PLI_INT32 op) noexcept {
  return std::ranges::find(kPerAssertionControlOps, op) != kPerAssertionControlOps.end();
}

bool IsAssertionControlOp(PLI_INT32 op) noexcept {
  return IsPerAssertionControlOp(op) ||
         std::ranges::find(kSysAssertionControlOps, op) != kSysAssertionControlOps.end();
}

PLI_INT32 HandleAssertionControl(VpiSession::Impl& ctx, PLI_INT32 op, vpiHandle target) {
  if (IsPerAssertionControlOp(op)) {
    const HandleObj* obj = ResolveAssertionObj(ctx, target, "vpi_control");
    if (obj == nullptr) {
      return 0;
    }
    AssertionEntry& e = ctx.assertions[obj->index];
    if (op == vpiAssertionLock || op == vpiAssertionUnlock) {
      e.locked = (op == vpiAssertionLock);
      (void)ctx.kernel.ApplyAssertionControl(
          e.locked ? sim::AssertionControlOp::kLock : sim::AssertionControlOp::kUnlock,
          e.concurrent_idx, e.scope, e.event_label);
      ctx.FireAssertionControlCb(e.locked ? cbAssertionLock : cbAssertionUnlock, e.id);
    } else if (!e.locked && (op == vpiAssertionDisable || op == vpiAssertionEnable)) {
      e.enabled = (op == vpiAssertionEnable);
      (void)ctx.kernel.ApplyAssertionControl(
          e.enabled ? sim::AssertionControlOp::kEnable : sim::AssertionControlOp::kDisable,
          e.concurrent_idx, e.scope, e.event_label);
      ctx.FireAssertionControlCb(e.enabled ? cbAssertionEnable : cbAssertionDisable, e.id);
    } else if (!e.locked && (op == vpiAssertionReset || op == vpiAssertionKill)) {
      e.enabled = (op == vpiAssertionReset) ? true : e.enabled;
      (void)ctx.kernel.ApplyAssertionControl((op == vpiAssertionReset)
                                                 ? sim::AssertionControlOp::kReset
                                                 : sim::AssertionControlOp::kKill,
                                             e.concurrent_idx, e.scope, e.event_label);
      ctx.FireAssertionControlCb((op == vpiAssertionReset) ? cbAssertionReset : cbAssertionKill,
                                 e.id);
    } else if (op == vpiAssertionEnableStep || op == vpiAssertionDisableStep) {
      e.step_enabled = (op == vpiAssertionEnableStep);
    }
    return 1;
  }

  if (op == vpiAssertionSysLock || op == vpiAssertionSysUnlock) {
    ctx.assertion_sys_locked = (op == vpiAssertionSysLock);
    ctx.FireAssertionSysEvent(ctx.assertion_sys_locked ? cbAssertionSysLock : cbAssertionSysUnlock);
  } else if (!ctx.assertion_sys_locked && (op == vpiAssertionSysOn || op == vpiAssertionSysOff)) {
    ctx.assertion_sys_enabled = (op == vpiAssertionSysOn);
    (void)ctx.kernel.ApplyAssertionControl(ctx.assertion_sys_enabled
                                               ? sim::AssertionControlOp::kEnable
                                               : sim::AssertionControlOp::kDisable);
    ctx.FireAssertionSysEvent(ctx.assertion_sys_enabled ? cbAssertionSysOn : cbAssertionSysOff);
  } else if (!ctx.assertion_sys_locked && op == vpiAssertionSysKill) {
    (void)ctx.kernel.ApplyAssertionControl(sim::AssertionControlOp::kKill);
    ctx.FireAssertionSysEvent(cbAssertionSysKill);
  } else if (op == vpiAssertionSysEnd) {
    ctx.FireAssertionSysEvent(cbAssertionSysEnd);
  } else if (!ctx.assertion_sys_locked && op == vpiAssertionSysReset) {
    ctx.assertion_sys_enabled = true;
    for (AssertionEntry& e : ctx.assertions) {
      e.enabled = e.locked ? e.enabled : true;
    }
    (void)ctx.kernel.ApplyAssertionControl(sim::AssertionControlOp::kReset);
    ctx.FireAssertionSysEvent(cbAssertionSysReset);
  }
  return 1;
}

}  // namespace svpp::vpi

extern "C" {

vpiHandle vpi_register_assertion_cb(vpiHandle assertion, PLI_INT32 reason,
                                    vpi_assertion_callback_func* cb_rtn, PLI_BYTE8* user_data) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  if (ctx == nullptr || cb_rtn == nullptr || !svpp::vpi::IsValidAssertionCbReason(reason)) {
    return nullptr;
  }
  std::optional<uint32_t> aid;
  if (assertion != nullptr) {
    if (svpp::vpi::IsSystemAssertionReason(reason)) {
      return nullptr;
    }
    const svpp::vpi::HandleObj* obj =
        svpp::vpi::ResolveAssertionObj(*ctx, assertion, "vpi_register_assertion_cb");
    if (obj == nullptr) {
      return nullptr;
    }
    aid = obj->index;
  }
  const uint32_t cb_idx = ctx->AllocAssertionCbSlot();
  const uint32_t cb_gen = ctx->assertion_cbs[cb_idx].generation;
  if (reason == cbAssertionVacuousSuccess) {
    ++ctx->active_vacuous_assertion_cbs_;
  }
  svpp::vpi::HandleObj* h = ctx->AllocTransient(svpp::vpi::HandleKind::kAssertionCallback);
  h->index = cb_idx;
  h->sub_index = cb_gen;
  ctx->assertion_cbs[cb_idx] = svpp::vpi::AssertionCbEntry{
      .handle = h->self_handle,
      .reason = reason,
      .rtn = cb_rtn,
      .assertion = assertion,
      .assertion_idx = aid,
      .user_data = user_data,
      .generation = cb_gen,
      .active = true,
  };
  return h->self_handle;
}

PLI_INT32 vpi_get_assertion_info(vpiHandle assert_handle, p_vpi_assertion_info info) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  if (info != nullptr) {
    std::memset(info, 0, sizeof(s_vpi_assertion_info));
  }
  if (ctx == nullptr || info == nullptr) {
    return 0;
  }
  const svpp::vpi::HandleObj* obj =
      svpp::vpi::ResolveAssertionObj(*ctx, assert_handle, "vpi_get_assertion_info");
  if (obj == nullptr) {
    return 0;
  }
  const svpp::vpi::AssertionEntry& e = ctx->assertions[obj->index];
  info->assertname = ctx->InternStr(e.name);
  info->instance = svpp::vpi::GetAssertionRelatedHandle(*ctx, *obj, vpiScope);
  info->defname = svpp::vpi::GetAssertionStrProp(*ctx, *obj, vpiDefName);
  info->clock = svpp::vpi::GetAssertionRelatedHandle(*ctx, *obj, vpiClockingEvent);
  info->directive_type = e.vpi_type;
  info->sourceinfo = {
      .fileName = svpp::vpi::GetAssertionStrProp(*ctx, *obj, vpiFile),
      .startLine = static_cast<PLI_INT32>(e.loc.line),
      .startColumn = static_cast<PLI_INT32>(e.loc.column),
      .endLine = static_cast<PLI_INT32>(e.loc.line),
      .endColumn = static_cast<PLI_INT32>(e.loc.column),
  };
  return 1;
}

}  // extern "C"
