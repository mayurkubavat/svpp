/**
 * @file lower_clocking_bind.cpp
 * @brief Clocking block registration (`RegisterAllClockingBlocksEnhanced`) and
 * clocking/instance-array expression lowering.
 */
// =============================================================================
// lower_clocking_bind.cpp — Lowering for §14 Clocking Blocks, Events & Cycle Delays
// =============================================================================

#include <fmt/format.h>

#include <cctype>
#include <cmath>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

struct ParsedSkew {
  uint64_t ticks = 0;
  bool is_zero_explicit = false;
  bool is_1step = false;
};

ParsedSkew ParseSkewDetail(std::string_view text, const ir::TimescaleInfo& ts) {
  ParsedSkew out;
  while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) {
    text.remove_prefix(1);
  }
  if (!text.empty() && text.front() == '#') {
    text.remove_prefix(1);
  }
  if (text.empty() || text == "1step") {
    out.is_1step = true;
    return out;
  }
  size_t digits = 0;
  while (digits < text.size() &&
         (std::isdigit(static_cast<unsigned char>(text[digits])) || text[digits] == '.')) {
    ++digits;
  }
  if (digits == 0u) {
    out.is_1step = true;
    return out;
  }
  const double num = std::strtod(std::string(text.substr(0, digits)).c_str(), nullptr);
  const std::string_view unit = text.substr(digits);
  if (num <= 0.0) {
    out.ticks = 0u;
    out.is_zero_explicit = true;
    return out;
  }
  int32_t lit_exp = ts.unit_exp;
  if (unit == "s") {
    lit_exp = 0;
  } else if (unit == "ms") {
    lit_exp = -3;
  } else if (unit == "us") {
    lit_exp = -6;
  } else if (unit == "ns") {
    lit_exp = -9;
  } else if (unit == "ps") {
    lit_exp = -12;
  } else if (unit == "fs") {
    lit_exp = -15;
  }
  const int32_t exp_diff = lit_exp - ts.precision_exp;
  double ticks_d = num;
  if (exp_diff > 0) {
    for (int32_t i = 0; i < exp_diff; ++i) {
      ticks_d *= 10.0;
    }
  } else if (exp_diff < 0) {
    for (int32_t i = 0; i < -exp_diff; ++i) {
      ticks_d *= 0.1;
    }
  }
  out.ticks = static_cast<uint64_t>(std::llround(ticks_d));
  out.is_zero_explicit = (out.ticks == 0u);
  return out;
}

std::string StripIfaceParams(std::string_view type_name) {
  const size_t pos = type_name.find("#(");
  if (pos == std::string_view::npos) {
    return std::string(type_name);
  }
  return std::string(type_name.substr(0, pos));
}

ir::IrEdge ConvertEventEdge(lang::EdgeKind edge) noexcept {
  switch (edge) {
    case lang::EdgeKind::kNegedge:
      return ir::IrEdge::kNegedge;
    case lang::EdgeKind::kEdge:
      return ir::IrEdge::kEdge;
    case lang::EdgeKind::kPosedge:
      return ir::IrEdge::kPosedge;
    case lang::EdgeKind::kLevel:
      return ir::IrEdge::kLevel;
  }
  return ir::IrEdge::kPosedge;
}

std::optional<size_t> NormalizeArrayOffset(int32_t left, int32_t right, int64_t idx,
                                           size_t count) noexcept {
  if (left <= right) {
    if (idx < left || idx > right) {
      return std::nullopt;
    }
    const auto off = static_cast<size_t>(idx - left);
    return (off < count) ? std::optional<size_t>(off) : std::nullopt;
  }
  if (idx > left || idx < right) {
    return std::nullopt;
  }
  const auto off = static_cast<size_t>(left - idx);
  return (off < count) ? std::optional<size_t>(off) : std::nullopt;
}

}  // namespace

Status Lowerer::RegisterAllClockingBlocksEnhanced() {
  auto resolve_sig_in_scope = [&](size_t sidx, const lang::Expr* e) -> SignalId {
    if (e == nullptr) {
      return SignalId::Invalid();
    }
    const ScopeContext& ctx = scopes_[sidx];
    if (const auto* id = std::get_if<lang::IdentExpr>(&e->node); id != nullptr) {
      return ctx.FindDirectSignal(id->name).value_or(SignalId::Invalid());
    }
    if (const auto* mem = std::get_if<lang::MemberExpr>(&e->node); mem != nullptr) {
      if (const auto* bid = std::get_if<lang::IdentExpr>(&mem->base->node); bid != nullptr) {
        if (const auto cit = ctx.child_scopes.find(bid->name); cit != ctx.child_scopes.end()) {
          const ScopeContext& cctx = scopes_[cit->second];
          return cctx.FindDirectSignal(mem->member).value_or(SignalId::Invalid());
        }
      }
    }
    return SignalId::Invalid();
  };

  // Pass A: Register all clocking block definitions (non-ref).
  for (size_t sidx = 0; sidx < scopes_.size(); ++sidx) {
    const ScopeContext& ctx = scopes_[sidx];
    const lang::ElaboratedInstance& elab = *ctx.elab;
    for (const lang::ClockingDecl* cb : elab.Clockings()) {
      if (cb->is_default_ref) {
        continue;
      }
      ir::SimClockingBlock ir_cb;
      ir_cb.name = cb->name;
      ir_cb.owner_scope = ctx.scope_id;
      ir_cb.is_default = cb->is_default;
      if (!cb->event.terms.empty()) {
        const auto& term = cb->event.terms[0];
        ir_cb.clock_edge = ConvertEventEdge(term.edge);
        ir_cb.clock_sig = resolve_sig_in_scope(sidx, term.expr.get());
        if (term.iff_expr != nullptr) {
          if (auto ie = LowerExpr(*term.iff_expr, sidx, nullptr, nullptr, ""); ie.has_value()) {
            ir_cb.iff_expr = std::shared_ptr<ir::IrExpr>(std::move(*ie));
          }
        }
      }
      const ParsedSkew def_in = ParseSkewDetail(cb->default_input_skew, design_.timescale);
      const ParsedSkew def_out = ParseSkewDetail(cb->default_output_skew, design_.timescale);
      ir_cb.input_skew = def_in.ticks;
      ir_cb.default_input_is_zero = def_in.is_zero_explicit;
      ir_cb.output_skew = def_out.ticks;

      for (const lang::ClockingSignalDecl& csig : cb->signals) {
        SignalId target_sid = SignalId::Invalid();
        if (csig.target_expr != nullptr) {
          target_sid = resolve_sig_in_scope(sidx, csig.target_expr.get());
        } else if (const auto sid = ctx.FindDirectSignal(csig.name); sid.has_value()) {
          target_sid = *sid;
        }
        if (!target_sid.IsValid()) {
          continue;
        }
        ir_cb.signals.emplace(csig.name, target_sid);
        const bool has_in_skew = !csig.skew_text.empty();
        if (csig.dir == lang::PortDir::kInput || csig.dir == lang::PortDir::kInout) {
          if (has_in_skew) {
            const ParsedSkew ps = ParseSkewDetail(csig.skew_text, design_.timescale);
            ir_cb.input_skews[csig.name] = ps.ticks;
            ir_cb.input_is_zero_skew[csig.name] = ps.is_zero_explicit;
          } else {
            ir_cb.input_skews[csig.name] = ir_cb.input_skew;
            ir_cb.input_is_zero_skew[csig.name] = ir_cb.default_input_is_zero;
          }
        }
        if (csig.dir == lang::PortDir::kOutput || csig.dir == lang::PortDir::kInout) {
          const std::string& otxt =
              (csig.dir == lang::PortDir::kInout && !csig.out_skew_text.empty())
                  ? csig.out_skew_text
                  : ((csig.dir == lang::PortDir::kOutput) ? csig.skew_text : csig.out_skew_text);
          ir_cb.output_skews[csig.name] =
              !otxt.empty() ? ParseSkewDetail(otxt, design_.timescale).ticks : ir_cb.output_skew;
          const ir::SimSignal& tsig = design_.signals[target_sid.Index()];
          if (tsig.backing_net.IsValid() || tsig.net_kind != NetKind::kVar) {
            const ir::NetDriverTarget ndt = AllocNetDriver(target_sid, 0u, tsig.width, cb->loc);
            ir_cb.output_net_drivers[csig.name] = {ndt.net, ndt.driver};
          }
        }
      }
      const auto cb_idx = static_cast<uint32_t>(design_.clockings.size());
      design_.clockings.push_back(std::move(ir_cb));
      if (cb->is_default) {
        if (scopes_[sidx].default_clocking_idx.has_value()) {
          const Error err = Error::Make(
              ErrorCode::kElaboration,
              "duplicate 'default clocking' declaration in the same scope (IEEE 1800-2023 §14.12)",
              cb->loc);
          if (!Recovering()) {
            return std::unexpected(err);
          }
          RecordLowerError(err);
        } else {
          scopes_[sidx].default_clocking_idx = cb_idx;
        }
      }
    }
  }

  if (design_.clockings.empty()) {
    return OkStatus();
  }

  std::unordered_map<uint32_t, uint32_t> first_clocking_by_scope;
  std::unordered_map<uint32_t, std::unordered_map<std::string, uint32_t>> clocking_by_scope_name;
  first_clocking_by_scope.reserve(design_.clockings.size());
  for (uint32_t i = 0; i < design_.clockings.size(); ++i) {
    const uint32_t owner_raw = design_.clockings[i].owner_scope.raw;
    first_clocking_by_scope.try_emplace(owner_raw, i);
    clocking_by_scope_name[owner_raw].try_emplace(design_.clockings[i].name, i);
  }

  // Pass B: Resolve `default clocking cb;` / `default clocking bus.cb;` reference declarations.
  for (ScopeContext& scope : scopes_) {
    const lang::ElaboratedInstance& elab = *scope.elab;
    for (const lang::ClockingDecl* cb : elab.Clockings()) {
      if (!cb->is_default_ref) {
        continue;
      }
      ScopeId target_scope = scope.scope_id;
      if (!cb->default_ref_scope.empty()) {
        if (const auto cit = scope.child_scopes.find(cb->default_ref_scope);
            cit != scope.child_scopes.end()) {
          target_scope = scopes_[cit->second].scope_id;
        }
      }
      if (const auto sit = clocking_by_scope_name.find(target_scope.raw);
          sit != clocking_by_scope_name.end()) {
        if (const auto nit = sit->second.find(cb->name); nit != sit->second.end()) {
          const uint32_t i = nit->second;
          if (scope.default_clocking_idx.has_value()) {
            const Error err = Error::Make(ErrorCode::kElaboration,
                                          "duplicate 'default clocking' declaration in the same "
                                          "scope (IEEE 1800-2023 §14.12)",
                                          cb->loc);
            if (!Recovering()) {
              return std::unexpected(err);
            }
            RecordLowerError(err);
          } else {
            scope.default_clocking_idx = i;
            design_.clockings[i].is_default = true;
          }
        }
      }
    }
  }

  // Pass C: Fallback default clocking for scopes without an explicit `default clocking`.
  for (ScopeContext& scope : scopes_) {
    if (scope.default_clocking_idx.has_value()) {
      continue;
    }
    if (const auto it = first_clocking_by_scope.find(scope.scope_id.raw);
        it != first_clocking_by_scope.end()) {
      scope.default_clocking_idx = it->second;
      continue;
    }
    for (const auto& [cname, ch_sidx] : scope.child_scopes) {
      (void)cname;
      const ScopeId ch_sid = scopes_[ch_sidx].scope_id;
      if (const auto it = first_clocking_by_scope.find(ch_sid.raw);
          it != first_clocking_by_scope.end()) {
        scope.default_clocking_idx = it->second;
        break;
      }
    }
  }
  return OkStatus();
}

std::string Lowerer::ResolveVifInterfaceType(const lang::Expr& base_expr,
                                             std::optional<size_t> sidx,
                                             const LocalFrameBuilder* fb) const {
  auto from_class_field = [&](ClassId start_cid, std::string_view fname) -> std::string {
    ClassId walk = start_cid;
    for (uint32_t g = 0u; g < 32u && walk.IsValid() && walk.Index() < design_.classes.size(); ++g) {
      if (walk.Index() < class_field_types_.size()) {
        if (const auto fit = class_field_types_[walk.Index()].find(std::string(fname));
            fit != class_field_types_[walk.Index()].end() &&
            fit->second.kind == lang::BaseTypeKind::kVirtualInterface &&
            !fit->second.type_name.empty()) {
          return StripIfaceParams(fit->second.type_name);
        }
      }
      if (walk.Index() < class_ast_by_id_.size() && class_ast_by_id_[walk.Index()] != nullptr) {
        const lang::ClassDecl& cls = *class_ast_by_id_[walk.Index()];
        for (const lang::VarDecl& f : cls.fields) {
          if (f.name == fname && f.type.kind == lang::BaseTypeKind::kVirtualInterface &&
              !f.type.type_name.empty()) {
            return StripIfaceParams(f.type.type_name);
          }
        }
      }
      walk = design_.classes[walk.Index()].base_class;
    }
    return {};
  };

  if (const auto* id = std::get_if<lang::IdentExpr>(&base_expr.node); id != nullptr) {
    if (fb != nullptr) {
      if (const auto tit = fb->type_by_name.find(id->name);
          tit != fb->type_by_name.end() &&
          tit->second.kind == lang::BaseTypeKind::kVirtualInterface &&
          !tit->second.type_name.empty()) {
        return StripIfaceParams(tit->second.type_name);
      }
      if (const auto stit = fb->static_types.find(id->name);
          stit != fb->static_types.end() &&
          stit->second.kind == lang::BaseTypeKind::kVirtualInterface &&
          !stit->second.type_name.empty()) {
        return StripIfaceParams(stit->second.type_name);
      }
    }
    if (sidx.has_value() && *sidx < scopes_.size()) {
      if (const auto* st = LookupScopeSignalType(*sidx, id->name);
          st != nullptr && st->kind == lang::BaseTypeKind::kVirtualInterface &&
          !st->type_name.empty()) {
        return StripIfaceParams(st->type_name);
      }
      if (const auto cit = scopes_[*sidx].child_scopes.find(id->name);
          cit != scopes_[*sidx].child_scopes.end() && cit->second < scopes_.size() &&
          scopes_[cit->second].elab != nullptr && scopes_[cit->second].elab->is_interface) {
        return StripIfaceParams(scopes_[cit->second].elab->module_name);
      }
    }
    if (current_class_.IsValid()) {
      if (std::string t = from_class_field(current_class_, id->name); !t.empty()) {
        return t;
      }
    }
    auto from_pkg_sig = [&](const std::string& pname) -> std::string {
      if (const auto pit = pkg_signals_.find(pname); pit != pkg_signals_.end()) {
        if (const auto sit = pit->second.find(id->name); sit != pit->second.end()) {
          if (const auto* rt = FindSignalType(sit->second);
              rt != nullptr && rt->kind == lang::BaseTypeKind::kVirtualInterface &&
              !rt->type_name.empty()) {
            return StripIfaceParams(rt->type_name);
          }
        }
      }
      return {};
    };
    if (!id->package_scope.empty()) {
      if (std::string t = from_pkg_sig(id->package_scope); !t.empty()) {
        return t;
      }
    } else if (id->scope_chain.empty()) {
      if (!current_pkg_ctx_.empty()) {
        if (std::string t = from_pkg_sig(current_pkg_ctx_); !t.empty()) {
          return t;
        }
      }
      if (std::string t = from_pkg_sig("$unit"); !t.empty()) {
        return t;
      }
    }
    return {};
  }

  if (const auto* mem = std::get_if<lang::MemberExpr>(&base_expr.node);
      mem != nullptr && mem->base != nullptr) {
    const ir::SimClassDef* cdef = InferClassDefOfExpr(*mem->base, sidx, fb);
    if (cdef == nullptr) {
      cdef = ResolveExprClassDef(*mem->base, sidx, fb);
    }
    if (cdef != nullptr) {
      if (std::string t = from_class_field(cdef->id, mem->member); !t.empty()) {
        return t;
      }
    }
    return {};
  }

  if (const auto* ix = std::get_if<lang::IndexExpr>(&base_expr.node);
      ix != nullptr && ix->base != nullptr) {
    return ResolveVifInterfaceType(*ix->base, sidx, fb);
  }
  return {};
}

std::optional<Lowerer::ResolvedVifClocking> Lowerer::LookupVifClocking(
    const lang::Expr& vif_base, std::string_view cb_name, std::string_view sig_name,
    ClockingLookupDir dir, std::optional<size_t> sidx, const LocalFrameBuilder* fb) const {
  const std::string sig_key(sig_name);
  auto eval_ir_cb = [&](const ir::SimClockingBlock& cb) -> std::pair<int, ResolvedVifClocking> {
    ResolvedVifClocking res{.ir_cb = &cb};
    if (dir == ClockingLookupDir::kAny || sig_key.empty()) {
      return {3, res};
    }
    if (dir == ClockingLookupDir::kRead) {
      if (const auto iit = cb.input_skews.find(sig_key); iit != cb.input_skews.end()) {
        res.skew = iit->second;
        return {3, res};
      }
      res.skew = cb.input_skew;
      if (cb.signals.contains(sig_key)) {
        res.direction_mismatch = true;
        return {2, res};
      }
      return {1, res};
    }
    if (const auto oit = cb.output_skews.find(sig_key); oit != cb.output_skews.end()) {
      res.skew = oit->second;
      if (const auto csit = cb.signals.find(sig_key); csit != cb.signals.end()) {
        res.signal_width = design_.signals[csit->second.Index()].width;
      }
      return {3, res};
    }
    res.skew = cb.output_skew;
    if (cb.signals.contains(sig_key)) {
      res.direction_mismatch = true;
      return {2, res};
    }
    return {1, res};
  };

  const std::string iface_type = ResolveVifInterfaceType(vif_base, sidx, fb);

  // Step 1: Interface-type-scoped search over instantiated clocking blocks.
  if (!iface_type.empty()) {
    int best_prio = 0;
    std::optional<ResolvedVifClocking> best;
    for (const ir::SimClockingBlock& cb : design_.clockings) {
      if (cb.name != cb_name || !cb.owner_scope.IsValid() ||
          cb.owner_scope.Index() >= scopes_.size()) {
        continue;
      }
      const ScopeContext& octx = scopes_[cb.owner_scope.Index()];
      if (octx.elab == nullptr || StripIfaceParams(octx.elab->module_name) != iface_type) {
        continue;
      }
      auto [prio, cand] = eval_ir_cb(cb);
      if (prio > best_prio) {
        best_prio = prio;
        best = cand;
        if (prio == 3) {
          return best;
        }
      }
    }
    if (best.has_value()) {
      return best;
    }

    // Step 2: Uninstantiated virtual interface fallback via `elab_.module_decls`.
    if (const auto mit = elab_.module_decls.find(iface_type);
        mit != elab_.module_decls.end() && mit->second != nullptr && mit->second->is_interface) {
      for (const lang::ModuleItem& item : mit->second->items) {
        const auto* cd = std::get_if<lang::ClockingDecl>(&item.node);
        if (cd == nullptr || cd->is_default_ref || cd->name != cb_name) {
          continue;
        }
        if (dir == ClockingLookupDir::kAny || sig_key.empty()) {
          return ResolvedVifClocking{};
        }
        const uint64_t def_in = ParseSkewDetail(cd->default_input_skew, design_.timescale).ticks;
        const uint64_t def_out = ParseSkewDetail(cd->default_output_skew, design_.timescale).ticks;
        for (const lang::ClockingSignalDecl& csig : cd->signals) {
          if (csig.name != sig_key) {
            continue;
          }
          if (dir == ClockingLookupDir::kRead) {
            if (csig.dir != lang::PortDir::kInput && csig.dir != lang::PortDir::kInout) {
              return ResolvedVifClocking{.direction_mismatch = true};
            }
            const uint64_t iskew = !csig.skew_text.empty()
                                       ? ParseSkewDetail(csig.skew_text, design_.timescale).ticks
                                       : def_in;
            return ResolvedVifClocking{.skew = iskew, .signal_width = 64u};
          }
          if (csig.dir != lang::PortDir::kOutput && csig.dir != lang::PortDir::kInout) {
            return ResolvedVifClocking{.direction_mismatch = true};
          }
          const std::string& otxt =
              (csig.dir == lang::PortDir::kInout && !csig.out_skew_text.empty())
                  ? csig.out_skew_text
                  : ((csig.dir == lang::PortDir::kOutput) ? csig.skew_text : csig.out_skew_text);
          const uint64_t oskew =
              !otxt.empty() ? ParseSkewDetail(otxt, design_.timescale).ticks : def_out;
          return ResolvedVifClocking{.skew = oskew, .signal_width = 64u};
        }
        return ResolvedVifClocking{
            .skew = (dir == ClockingLookupDir::kRead) ? def_in : def_out,
            .signal_width = 64u,
        };
      }
    }
    return std::nullopt;
  }

  // Step 3: Name-only fallback when interface type could not be resolved (direction-aware).
  int best_prio = 0;
  std::optional<ResolvedVifClocking> best;
  for (const ir::SimClockingBlock& cb : design_.clockings) {
    if (cb.name != cb_name) {
      continue;
    }
    auto [prio, cand] = eval_ir_cb(cb);
    if (prio > best_prio) {
      best_prio = prio;
      best = cand;
      if (prio == 3) {
        return best;
      }
    }
  }
  return best;
}

std::optional<Result<ir::IrExprPtr>> Lowerer::TryLowerClockingOrArrayExpr(
    const lang::Expr& expr, std::optional<size_t> sidx, LocalFrameBuilder* fb,
    const std::string& pkg_ctx) {
  // 1. Instance array element handle (`ifs[i]` -> `ScopeHandleIrExpr` or `ScopeArrayIndexIrExpr`).
  if (const auto* ix = std::get_if<lang::IndexExpr>(&expr.node);
      ix != nullptr && sidx.has_value()) {
    if (const auto* aid = std::get_if<lang::IdentExpr>(&ix->base->node); aid != nullptr) {
      const ScopeContext& ctx = scopes_[*sidx];
      if (const auto ait = ctx.instance_arrays.find(aid->name); ait != ctx.instance_arrays.end()) {
        const InstanceArrayCtx& arr = ait->second;
        if (auto cidx = EvalStaticI64(*ix->index, *sidx); cidx.has_value()) {
          if (auto off =
                  NormalizeArrayOffset(arr.left, arr.right, *cidx, arr.elem_scope_indices.size());
              off.has_value()) {
            const ScopeId esid = scopes_[arr.elem_scope_indices[*off]].scope_id;
            return std::make_unique<ir::IrExpr>(ir::IrExpr{
                .node = ir::ScopeHandleIrExpr{.interface_scope = esid}, .loc = expr.loc});
          }
          return std::unexpected(
              Error::Make(ErrorCode::kElaboration,
                          fmt::format("interface array index {} out of range [{}:{}] on '{}'",
                                      *cidx, arr.left, arr.right, aid->name),
                          expr.loc));
        }
        auto idx_ir = LowerExpr(*ix->index, sidx, fb, nullptr, pkg_ctx);
        if (!idx_ir.has_value()) {
          return std::unexpected(std::move(idx_ir).error());
        }
        std::vector<ScopeId> esids;
        esids.reserve(arr.elem_scope_indices.size());
        for (size_t esidx : arr.elem_scope_indices) {
          esids.push_back(scopes_[esidx].scope_id);
        }
        return std::make_unique<ir::IrExpr>(
            ir::IrExpr{.node = ir::ScopeArrayIndexIrExpr{.left = arr.left,
                                                         .right = arr.right,
                                                         .elem_scopes = std::move(esids),
                                                         .index_expr = std::move(*idx_ir)},
                       .loc = expr.loc});
      }
    }
    return std::nullopt;
  }

  // 2. Member expression: clocking reads (`cb.sig`, `bus.cb.sig`, `ifs[i].cb.sig`, `vif.cb.sig`),
  //    interface array signal reads (`ifs[i].sig`), and modport validation on `bus.sig`/`vif.sig`.
  const auto* mem = std::get_if<lang::MemberExpr>(&expr.node);
  if (mem == nullptr) {
    return std::nullopt;
  }

  // 2a. Nested clocking read: `<base>.<cb_name>.<sig>` (child interface or hierarchical scope).
  if (const auto* inner_mem = std::get_if<lang::MemberExpr>(&mem->base->node);
      inner_mem != nullptr) {
    if (const auto target_sidx = ResolveHierarchicalScopeTarget(*inner_mem->base, sidx, fb);
        target_sidx.has_value() && *target_sidx < scopes_.size()) {
      const ScopeId iface_scope = scopes_[*target_sidx].scope_id;
      for (const ir::SimClockingBlock& cb : design_.clockings) {
        if (cb.owner_scope == iface_scope && cb.name == inner_mem->member) {
          if (auto mst = ValidateModportExprAccess(*inner_mem->base, cb.name, /*is_write=*/false,
                                                   sidx, fb, expr.loc);
              !mst.has_value()) {
            return std::unexpected(std::move(mst).error());
          }
          if (!cb.input_skews.contains(mem->member)) {
            return std::unexpected(Error::Make(
                ErrorCode::kElaboration,
                fmt::format("cannot read non-input clocking signal '{}.{}'", cb.name, mem->member),
                expr.loc));
          }
          return std::make_unique<ir::IrExpr>(ir::IrExpr{
              .node = ir::ObjFieldReadIrExpr{.obj_expr = std::make_unique<ir::IrExpr>(ir::IrExpr{
                                                 .node = ir::ScopeHandleIrExpr{.interface_scope =
                                                                                   iface_scope},
                                                 .loc = expr.loc}),
                                             .field_name = mem->member,
                                             .preponed_sample = true,
                                             .input_skew = cb.input_skews.at(mem->member),
                                             .clocking_name = cb.name},
              .loc = expr.loc});
        }
      }
    }
    if (const auto vif_cb = LookupVifClocking(*inner_mem->base, inner_mem->member, mem->member,
                                              ClockingLookupDir::kRead, sidx, fb);
        vif_cb.has_value()) {
      if (auto mst = ValidateModportExprAccess(*inner_mem->base, inner_mem->member,
                                               /*is_write=*/false, sidx, fb, expr.loc);
          !mst.has_value()) {
        return std::unexpected(std::move(mst).error());
      }
      if (vif_cb->direction_mismatch) {
        return std::unexpected(
            Error::Make(ErrorCode::kElaboration,
                        fmt::format("cannot read non-input clocking signal '{}.{}'",
                                    inner_mem->member, mem->member),
                        expr.loc));
      }
      auto vif_e = LowerExpr(*inner_mem->base, sidx, fb, nullptr, pkg_ctx);
      if (!vif_e.has_value()) {
        return std::unexpected(std::move(vif_e).error());
      }
      return std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::ObjFieldReadIrExpr{.obj_expr = std::move(*vif_e),
                                                    .field_name = mem->member,
                                                    .preponed_sample = true,
                                                    .input_skew = vif_cb->skew,
                                                    .clocking_name = inner_mem->member},
                     .loc = expr.loc});
    }
  }

  // 2b. Direct clocking block read in current scope (`cb.data`).
  if (const auto* bid = std::get_if<lang::IdentExpr>(&mem->base->node);
      bid != nullptr && sidx.has_value()) {
    for (const ir::SimClockingBlock& cb : design_.clockings) {
      if (cb.owner_scope == scopes_[*sidx].scope_id && cb.name == bid->name) {
        if (!cb.signals.contains(mem->member)) {
          return std::unexpected(Error::Make(
              ErrorCode::kElaboration,
              fmt::format("unknown signal '{}' in clocking block '{}'", mem->member, cb.name),
              expr.loc));
        }
        if (!cb.input_skews.contains(mem->member)) {
          return std::unexpected(Error::Make(
              ErrorCode::kElaboration,
              fmt::format("cannot read non-input clocking signal '{}.{}'", cb.name, mem->member),
              expr.loc));
        }
        return std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::ObjFieldReadIrExpr{.obj_expr = std::make_unique<ir::IrExpr>(ir::IrExpr{
                                               .node = ir::ScopeHandleIrExpr{.interface_scope =
                                                                                 cb.owner_scope},
                                               .loc = expr.loc}),
                                           .field_name = mem->member,
                                           .preponed_sample = true,
                                           .input_skew = cb.input_skews.at(mem->member),
                                           .clocking_name = cb.name},
            .loc = expr.loc});
      }
    }
  }

  // 2c. Interface array signal read (`ifs[i].data`).
  if (const auto* bix = std::get_if<lang::IndexExpr>(&mem->base->node);
      bix != nullptr && sidx.has_value()) {
    if (const auto* aid = std::get_if<lang::IdentExpr>(&bix->base->node); aid != nullptr) {
      const ScopeContext& ctx = scopes_[*sidx];
      if (const auto ait = ctx.instance_arrays.find(aid->name); ait != ctx.instance_arrays.end()) {
        if (const auto mpit = ctx.interface_port_modports.find(aid->name);
            mpit != ctx.interface_port_modports.end() && !ait->second.elem_scope_indices.empty()) {
          const std::string& mname = scopes_[ait->second.elem_scope_indices[0]].elab->module_name;
          if (auto mst = ValidateModportAccess(mname, mpit->second, mem->member, /*is_write=*/false,
                                               expr.loc);
              !mst.has_value()) {
            return std::unexpected(std::move(mst).error());
          }
        }
        if (auto cidx = EvalStaticI64(*bix->index, *sidx); cidx.has_value()) {
          if (auto off = NormalizeArrayOffset(ait->second.left, ait->second.right, *cidx,
                                              ait->second.elem_scope_indices.size());
              off.has_value()) {
            const ScopeContext& ectx = scopes_[ait->second.elem_scope_indices[*off]];
            if (const auto sid = ectx.FindDirectSignal(mem->member); sid.has_value()) {
              MarkNonLocalRef();
              return std::make_unique<ir::IrExpr>(
                  ir::IrExpr{.node = ir::SignalReadExpr{.signal = *sid}, .loc = expr.loc});
            }
          }
        }
        auto base_e = LowerExpr(*mem->base, sidx, fb, nullptr, pkg_ctx);
        if (!base_e.has_value()) {
          return std::unexpected(std::move(base_e).error());
        }
        return std::make_unique<ir::IrExpr>(
            ir::IrExpr{.node = ir::ObjFieldReadIrExpr{.obj_expr = std::move(*base_e),
                                                      .field_name = mem->member,
                                                      .preponed_sample = false},
                       .loc = expr.loc});
      }
    }
  }

  // 2d. Validate modport membership for plain `bus.sig` / `vif.sig` reads (fall through if valid).
  if (auto mst = ValidateModportExprAccess(*mem->base, mem->member, /*is_write=*/false, sidx, fb,
                                           expr.loc);
      !mst.has_value()) {
    return std::unexpected(std::move(mst).error());
  }
  return std::nullopt;
}

}  // namespace svpp::frontend::detail
