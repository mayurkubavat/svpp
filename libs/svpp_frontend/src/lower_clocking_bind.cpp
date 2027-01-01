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

ParsedSkew ParseSkewDetail(std::string_view text, const ir::TimescaleInfo& scope_ts,
                           int32_t global_prec_exp) {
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
  int32_t lit_exp = scope_ts.unit_exp;
  if (unit == "s") lit_exp = 0;
  else if (unit == "ms") lit_exp = -3;
  else if (unit == "us") lit_exp = -6;
  else if (unit == "ns") lit_exp = -9;
  else if (unit == "ps") lit_exp = -12;
  else if (unit == "fs") lit_exp = -15;
  auto scale_pow10 = [](double v, int32_t exp_diff) -> double {
    for (int32_t i = 0; i < exp_diff; ++i) v *= 10.0;
    for (int32_t i = 0; i < -exp_diff; ++i) v *= 0.1;
    return v;
  };
  const int32_t scope_prec = std::min(scope_ts.precision_exp, scope_ts.unit_exp);
  if (global_prec_exp <= scope_prec) {
    const double scope_steps = static_cast<double>(std::llround(scale_pow10(num, lit_exp - scope_prec)));
    out.ticks = static_cast<uint64_t>(std::llround(scale_pow10(scope_steps, scope_prec - global_prec_exp)));
  } else {
    out.ticks = static_cast<uint64_t>(std::llround(scale_pow10(num, lit_exp - global_prec_exp)));
  }
  out.is_zero_explicit = (out.ticks == 0u);
  return out;
}

std::string_view StripIfaceParamsView(std::string_view type_name) noexcept {
  const size_t pos = type_name.find("#(");
  return (pos == std::string_view::npos) ? type_name : type_name.substr(0, pos);
}

std::string StripIfaceParams(std::string_view type_name) {
  return std::string(StripIfaceParamsView(type_name));
}

std::string VifTypeNameOf(const lang::ResolvedType* rt) {
  if (rt != nullptr && rt->kind == lang::BaseTypeKind::kVirtualInterface &&
      !rt->type_name.empty()) {
    return StripIfaceParams(rt->type_name);
  }
  return {};
}

ir::IrEdge ConvertEventEdge(lang::EdgeKind edge) noexcept {
  switch (edge) {
    case lang::EdgeKind::kNegedge: return ir::IrEdge::kNegedge;
    case lang::EdgeKind::kEdge:    return ir::IrEdge::kEdge;
    case lang::EdgeKind::kLevel:   return ir::IrEdge::kLevel;
    case lang::EdgeKind::kPosedge: return ir::IrEdge::kPosedge;
  }
  return ir::IrEdge::kPosedge;
}

}  // namespace

Status Lowerer::RegisterAllClockingBlocksEnhanced() {
  auto resolve_arr_in_scope = [&](size_t sidx, const lang::Expr* e) -> ArrayId {
    if (e == nullptr) return ArrayId::Invalid();
    if (const auto* id = std::get_if<lang::IdentExpr>(&e->node); id != nullptr)
      return scopes_[sidx].FindDirectArray(id->name).value_or(ArrayId::Invalid());
    if (const auto* mem = std::get_if<lang::MemberExpr>(&e->node); mem != nullptr && mem->base) {
      if (const auto ts = ResolveHierarchicalScopeTarget(*mem->base, sidx, nullptr);
          ts.has_value() && *ts < scopes_.size()) {
        return scopes_[*ts].FindDirectArray(mem->member).value_or(ArrayId::Invalid());
      }
    }
    return ArrayId::Invalid();
  };

  // Pass A: Register all clocking block definitions (non-ref).
  const int32_t global_prec = design_.timescale.precision_exp;
  for (size_t sidx = 0; sidx < scopes_.size(); ++sidx) {
    const ScopeContext& ctx = scopes_[sidx];
    const lang::ElaboratedInstance& elab = *ctx.elab;
    const ir::SimScope& sim_sc = design_.scopes[ctx.scope_id.Index()];
    const ir::TimescaleInfo scope_ts = sim_sc.has_timescale ? sim_sc.timescale : design_.timescale;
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
        ir_cb.clock_sig = ResolveClockingSignalExpr(sidx, term.expr.get());
        if (term.iff_expr != nullptr) {
          if (auto ie = LowerExpr(*term.iff_expr, sidx, nullptr, nullptr, ""); ie.has_value()) {
            ir_cb.iff_expr = std::shared_ptr<ir::IrExpr>(std::move(*ie));
          }
        }
      }
      const ParsedSkew def_in = ParseSkewDetail(cb->default_input_skew, scope_ts, global_prec);
      const ParsedSkew def_out = ParseSkewDetail(cb->default_output_skew, scope_ts, global_prec);
      ir_cb.input_skew = def_in.ticks;
      ir_cb.default_input_is_zero = def_in.is_zero_explicit;
      ir_cb.output_skew = def_out.ticks;

      for (const lang::ClockingSignalDecl& csig : cb->signals) {
        SignalId target_sid = SignalId::Invalid();
        ArrayId target_aid = ArrayId::Invalid();
        if (csig.target_expr != nullptr) {
          target_sid = ResolveClockingSignalExpr(sidx, csig.target_expr.get());
          if (!target_sid.IsValid()) target_aid = resolve_arr_in_scope(sidx, csig.target_expr.get());
        } else if (const SignalId sid = ResolveNamedClockingSignal(sidx, csig.name);
                   sid.IsValid()) {
          target_sid = sid;
        } else if (const auto aid = ctx.FindDirectArray(csig.name)) {
          target_aid = *aid;
        }
        if (!target_sid.IsValid() && !target_aid.IsValid()) {
          target_sid = TryBindPartialInoutClockingSignal(sidx, csig, cb->loc);
        }
        if (!target_sid.IsValid() && !target_aid.IsValid()) continue;
        if (target_sid.IsValid()) ir_cb.signals.emplace(csig.name, target_sid);
        else if (target_aid.IsValid()) ir_cb.arrays.emplace(csig.name, target_aid);
        const bool has_in_skew = !csig.skew_text.empty();
        if (csig.dir == lang::PortDir::kInput || csig.dir == lang::PortDir::kInout) {
          if (has_in_skew) {
            const ParsedSkew ps = ParseSkewDetail(csig.skew_text, scope_ts, global_prec);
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
              !otxt.empty() ? ParseSkewDetail(otxt, scope_ts, global_prec).ticks
                            : ir_cb.output_skew;
          if (target_sid.IsValid()) {
            const ir::SimSignal& tsig = design_.signals[target_sid.Index()];
            if (tsig.backing_net.IsValid() || tsig.net_kind != NetKind::kVar) {
              const ir::NetDriverTarget ndt = AllocNetDriver(target_sid, 0u, tsig.width, cb->loc);
              ir_cb.output_net_drivers[csig.name] = {ndt.net, ndt.driver};
            }
          }
        }
      }
      const auto cb_idx = static_cast<uint32_t>(design_.clockings.size());
      design_.clockings.push_back(std::move(ir_cb));
      if (cb->is_default) {
        if (scopes_[sidx].default_clocking_idx.has_value()) {
          const Error err = Error::Make(ErrorCode::kElaboration,
                                        "duplicate 'default clocking' declaration in the same "
                                        "scope (IEEE 1800-2023 §14.12)",
                                        cb->loc);
          if (!Recovering()) return std::unexpected(err);
          RecordLowerError(err);
        } else {
          scopes_[sidx].default_clocking_idx = cb_idx;
        }
      }
    }
  }
  if (design_.clockings.empty()) return OkStatus();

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
    for (const lang::ClockingDecl* cb : scope.elab->Clockings()) {
      if (!cb->is_default_ref) continue;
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
          if (scope.default_clocking_idx.has_value()) {
            const Error err = Error::Make(ErrorCode::kElaboration,
                                          "duplicate 'default clocking' declaration in the same "
                                          "scope (IEEE 1800-2023 §14.12)",
                                          cb->loc);
            if (!Recovering()) return std::unexpected(err);
            RecordLowerError(err);
          } else {
            scope.default_clocking_idx = nit->second;
            design_.clockings[nit->second].is_default = true;
          }
        }
      }
    }
  }

  // Pass C: Fallback default clocking for scopes without an explicit `default clocking`.
  for (ScopeContext& scope : scopes_) {
    if (scope.default_clocking_idx.has_value()) continue;
    if (const auto it = first_clocking_by_scope.find(scope.scope_id.raw);
        it != first_clocking_by_scope.end()) {
      scope.default_clocking_idx = it->second;
      continue;
    }
    for (const auto& [cname, ch_sidx] : scope.child_scopes) {
      (void)cname;
      if (const auto it = first_clocking_by_scope.find(scopes_[ch_sidx].scope_id.raw);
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
    for (uint32_t g = 0u; g < 32u && start_cid.IsValid() && start_cid.Index() < design_.classes.size();
         ++g, start_cid = design_.classes[start_cid.Index()].base_class) {
      if (start_cid.Index() < class_field_types_.size()) {
        if (const auto fit = class_field_types_[start_cid.Index()].find(std::string(fname));
            fit != class_field_types_[start_cid.Index()].end()) {
          if (std::string t = VifTypeNameOf(&fit->second); !t.empty()) return t;
        }
      }
      if (start_cid.Index() < class_ast_by_id_.size() && class_ast_by_id_[start_cid.Index()]) {
        for (const lang::VarDecl& f : class_ast_by_id_[start_cid.Index()]->fields) {
          if (f.name == fname && f.type.kind == lang::BaseTypeKind::kVirtualInterface &&
              !f.type.type_name.empty()) {
            return StripIfaceParams(f.type.type_name);
          }
        }
      }
    }
    return {};
  };

  if (const auto* id = std::get_if<lang::IdentExpr>(&base_expr.node); id != nullptr) {
    if (fb != nullptr) {
      if (const auto tit = fb->type_by_name.find(id->name); tit != fb->type_by_name.end()) {
        if (std::string t = VifTypeNameOf(&tit->second); !t.empty()) return t;
      }
      if (const auto stit = fb->static_types.find(id->name); stit != fb->static_types.end()) {
        if (std::string t = VifTypeNameOf(&stit->second); !t.empty()) return t;
      }
    }
    if (sidx.has_value() && *sidx < scopes_.size()) {
      if (std::string t = VifTypeNameOf(LookupScopeSignalType(*sidx, id->name)); !t.empty()) return t;
      if (std::string t = VifTypeNameOf(LookupScopeArrayElemType(*sidx, id->name)); !t.empty()) return t;
      if (const auto cit = scopes_[*sidx].child_scopes.find(id->name);
          cit != scopes_[*sidx].child_scopes.end() && cit->second < scopes_.size() &&
          scopes_[cit->second].elab != nullptr && scopes_[cit->second].elab->is_interface) {
        return StripIfaceParams(scopes_[cit->second].elab->module_name);
      }
    }
    if (current_class_.IsValid()) {
      if (std::string t = from_class_field(current_class_, id->name); !t.empty()) return t;
    }
    auto from_pkg_sig = [&](const std::string& pname) -> std::string {
      if (const auto pit = pkg_signals_.find(pname); pit != pkg_signals_.end()) {
        if (const auto sit = pit->second.find(id->name); sit != pit->second.end()) {
          return VifTypeNameOf(FindSignalType(sit->second));
        }
      }
      return {};
    };
    if (!id->package_scope.empty()) {
      if (std::string t = from_pkg_sig(id->package_scope); !t.empty()) return t;
    } else if (id->scope_chain.empty()) {
      if (!current_pkg_ctx_.empty()) {
        if (std::string t = from_pkg_sig(current_pkg_ctx_); !t.empty()) return t;
      }
      if (std::string t = from_pkg_sig("$unit"); !t.empty()) return t;
    }
    if (!HasInnerNonPackageBinding(*id, sidx, fb)) {
      if (const auto psid = LookupPackageGlobalSignal(*id, sidx, fb, base_expr.loc); psid) {
        if (std::string t = VifTypeNameOf(FindPkgSignalType(*psid)); !t.empty()) return t;
      }
      if (const auto paid = LookupPackageArray(*id, sidx, fb); paid) {
        if (const auto pit = pkg_array_elem_types_.find(paid->raw);
            pit != pkg_array_elem_types_.end()) {
          if (std::string t = VifTypeNameOf(pit->second); !t.empty()) return t;
        }
      }
    }
    return {};
  }

  if (const auto* mem = std::get_if<lang::MemberExpr>(&base_expr.node);
      mem != nullptr && mem->base != nullptr) {
    const ir::SimClassDef* cdef = InferClassDefOfExpr(*mem->base, sidx, fb);
    if (cdef == nullptr) cdef = ResolveExprClassDef(*mem->base, sidx, fb);
    if (cdef != nullptr) {
      if (std::string t = from_class_field(cdef->id, mem->member); !t.empty()) return t;
    }
  } else if (const auto* ix = std::get_if<lang::IndexExpr>(&base_expr.node);
             ix != nullptr && ix->base != nullptr) {
    if (std::string t = ResolveVifInterfaceType(*ix->base, sidx, fb); !t.empty()) return t;
  }
  if (const auto if_sidx = FindInterfaceScopeForExpr(base_expr, sidx, fb);
      if_sidx.has_value() && *if_sidx < scopes_.size() && scopes_[*if_sidx].elab != nullptr) {
    return StripIfaceParams(scopes_[*if_sidx].elab->module_name);
  }
  return {};
}

std::optional<Lowerer::ResolvedVifClocking> Lowerer::LookupVifClocking(
    const lang::Expr& vif_base, std::string_view cb_name, std::string_view sig_name,
    ClockingLookupDir dir, std::optional<size_t> sidx, const LocalFrameBuilder* fb) const {
  const std::string sig_key(sig_name);
  auto eval_ir_cb = [&](const ir::SimClockingBlock& cb) -> std::pair<int, ResolvedVifClocking> {
    ResolvedVifClocking res{.ir_cb = &cb};
    if (dir == ClockingLookupDir::kAny || sig_key.empty()) return {3, res};
    if (dir == ClockingLookupDir::kRead) {
      if (const auto iit = cb.input_skews.find(sig_key); iit != cb.input_skews.end()) {
        res.skew = iit->second;
        return {3, res};
      }
      res.skew = cb.input_skew;
      if (cb.signals.contains(sig_key) || cb.arrays.contains(sig_key) ||
          cb.output_skews.contains(sig_key)) {
        res.direction_mismatch = true;
        return {2, res};
      }
      return {1, res};
    }
    if (const auto oit = cb.output_skews.find(sig_key); oit != cb.output_skews.end()) {
      res.skew = oit->second;
      if (const auto csit = cb.signals.find(sig_key); csit != cb.signals.end())
        res.signal_width = design_.signals[csit->second.Index()].width;
      return {3, res};
    }
    res.skew = cb.output_skew;
    if (cb.signals.contains(sig_key) || cb.arrays.contains(sig_key) ||
        cb.input_skews.contains(sig_key)) {
      res.direction_mismatch = true;
      return {2, res};
    }
    return {1, res};
  };

  auto search_instantiated = [&](std::string_view req_iface) -> std::optional<ResolvedVifClocking> {
    int best_prio = 0;
    std::optional<ResolvedVifClocking> best;
    for (const ir::SimClockingBlock& cb : design_.clockings) {
      if (cb.name != cb_name) continue;
      if (!req_iface.empty()) {
        if (!cb.owner_scope.IsValid() || cb.owner_scope.Index() >= scopes_.size()) continue;
        const ScopeContext& octx = scopes_[cb.owner_scope.Index()];
        if (!octx.elab || StripIfaceParams(octx.elab->module_name) != req_iface) continue;
      }
      auto [prio, cand] = eval_ir_cb(cb);
      if (prio > best_prio) {
        best_prio = prio;
        best = cand;
        if (prio == 3) return best;
      }
    }
    return best;
  };

  const std::string iface_type = ResolveVifInterfaceType(vif_base, sidx, fb);

  // Step 1: Interface-type-scoped search over instantiated clocking blocks.
  if (!iface_type.empty()) {
    if (auto found = search_instantiated(iface_type); found.has_value()) return found;

    // Step 2: Uninstantiated virtual interface fallback via `elab_.module_decls`.
    if (const auto mit = elab_.module_decls.find(iface_type);
        mit != elab_.module_decls.end() && mit->second != nullptr && mit->second->is_interface) {
      ir::TimescaleInfo iface_ts = design_.timescale;
      if (forced_override_timescale_.has_value()) iface_ts = *forced_override_timescale_;
      else if (const auto tsit = element_timescales_.find(iface_type); tsit != element_timescales_.end())
        iface_ts = tsit->second;
      else if (unit_timescale_.has_value()) iface_ts = *unit_timescale_;
      const int32_t gprec = design_.timescale.precision_exp;
      for (const lang::ModuleItem& item : mit->second->items) {
        const auto* cd = std::get_if<lang::ClockingDecl>(&item.node);
        if (cd == nullptr || cd->is_default_ref || cd->name != cb_name) continue;
        if (dir == ClockingLookupDir::kAny || sig_key.empty()) return ResolvedVifClocking{};
        const uint64_t def_in = ParseSkewDetail(cd->default_input_skew, iface_ts, gprec).ticks;
        const uint64_t def_out = ParseSkewDetail(cd->default_output_skew, iface_ts, gprec).ticks;
        for (const lang::ClockingSignalDecl& csig : cd->signals) {
          if (csig.name != sig_key) continue;
          if (dir == ClockingLookupDir::kRead) {
            if (csig.dir != lang::PortDir::kInput && csig.dir != lang::PortDir::kInout)
              return ResolvedVifClocking{.direction_mismatch = true};
            const uint64_t iskew = !csig.skew_text.empty()
                                       ? ParseSkewDetail(csig.skew_text, iface_ts, gprec).ticks : def_in;
            return ResolvedVifClocking{.skew = iskew, .signal_width = 64u};
          }
          if (csig.dir != lang::PortDir::kOutput && csig.dir != lang::PortDir::kInout)
            return ResolvedVifClocking{.direction_mismatch = true};
          const std::string& otxt =
              (csig.dir == lang::PortDir::kInout && !csig.out_skew_text.empty()) ? csig.out_skew_text
              : ((csig.dir == lang::PortDir::kOutput) ? csig.skew_text : csig.out_skew_text);
          const uint64_t oskew = !otxt.empty() ? ParseSkewDetail(otxt, iface_ts, gprec).ticks : def_out;
          return ResolvedVifClocking{.skew = oskew, .signal_width = 64u};
        }
        return ResolvedVifClocking{.skew = (dir == ClockingLookupDir::kRead) ? def_in : def_out,
                                   .signal_width = 64u};
      }
    }
    return std::nullopt;
  }

  // Step 3: Name-only fallback when interface type could not be resolved (direction-aware).
  return search_instantiated({});
}

std::optional<Result<ir::IrExprPtr>> Lowerer::TryLowerClockingOrArrayExpr(
    const lang::Expr& expr, std::optional<size_t> sidx, LocalFrameBuilder* fb,
    const std::string& pkg_ctx) {
  auto emit_iface_handle = [&](const ResolvedIfaceTarget& res) -> Result<ir::IrExprPtr> {
    if (!res.oob_error.empty()) {
      return std::unexpected(Error::Make(ErrorCode::kElaboration, res.oob_error, expr.loc));
    }
    if (res.scope_idx.has_value()) {
      return std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::ScopeHandleIrExpr{.interface_scope = scopes_[*res.scope_idx].scope_id},
          .loc = expr.loc});
    }
    auto idx_ir = LowerExpr(*res.dyn_index_expr, sidx, fb, nullptr, pkg_ctx);
    if (!idx_ir.has_value()) return std::unexpected(std::move(idx_ir).error());
    std::vector<ScopeId> esids;
    esids.reserve(res.dyn_array->elem_scope_indices.size());
    for (const size_t esidx : res.dyn_array->elem_scope_indices) esids.push_back(scopes_[esidx].scope_id);
    return std::make_unique<ir::IrExpr>(
        ir::IrExpr{.node = ir::ScopeArrayIndexIrExpr{.left = res.dyn_array->left,
                                                     .right = res.dyn_array->right,
                                                     .elem_scopes = std::move(esids),
                                                     .index_expr = std::move(*idx_ir)},
                   .loc = expr.loc});
  };

  auto find_iface_array = [&](std::string_view iface_type,
                              const std::string& arr_name) -> std::optional<ArrayId> {
    if (iface_type.empty()) return std::nullopt;
    for (const ScopeContext& sc : scopes_) {
      if (sc.elab != nullptr && sc.elab->is_interface &&
          StripIfaceParams(sc.elab->module_name) == iface_type) {
        if (const auto aid = sc.FindDirectArray(arr_name); aid.has_value()) return aid;
      }
    }
    return std::nullopt;
  };

  // 1. Instance array element handle (`ifs[i]`, `u_sub.if_arr[i]`, `gen[k].if_arr[i]`) OR
  //    indexed clocking/vif unpacked array read (`vif.cb.arr[i]`, `cb.arr[i]`, `vif.arr[i]`).
  if (std::holds_alternative<lang::IndexExpr>(expr.node)) {
    if (const auto res = ResolveHierarchicalIfaceExpr(expr, sidx, fb, false, false);
        res.has_value() &&
        (!res->oob_error.empty() || res->scope_idx.has_value() ||
         (res->dyn_array.has_value() && res->dyn_index_expr != nullptr))) {
      return emit_iface_handle(*res);
    }
    std::vector<const lang::Expr*> idxs;
    const lang::Expr* base = &expr;
    while (const auto* ix = std::get_if<lang::IndexExpr>(&base->node)) {
      idxs.push_back(ix->index.get());
      base = ix->base.get();
    }
    std::ranges::reverse(idxs);
    if (const auto* bmem = std::get_if<lang::MemberExpr>(&base->node); bmem != nullptr) {
      std::optional<ArrayId> sample_arr;
      if (const auto* inner = std::get_if<lang::MemberExpr>(&bmem->base->node); inner != nullptr) {
        const auto if_res = ResolveHierarchicalIfaceExpr(*inner->base, sidx, fb, true, true);
        const std::optional<size_t> tsidx =
            (if_res.has_value() && if_res->scope_idx.has_value())
                ? if_res->scope_idx
                : ResolveHierarchicalScopeTarget(*inner->base, sidx, fb);
        if (tsidx.has_value() && *tsidx < scopes_.size()) {
          for (const ir::SimClockingBlock& cb : design_.clockings) {
            if (cb.owner_scope == scopes_[*tsidx].scope_id && cb.name == inner->member) {
              if (const auto ait = cb.arrays.find(bmem->member); ait != cb.arrays.end())
                sample_arr = ait->second;
              break;
            }
          }
          if (!sample_arr) sample_arr = scopes_[*tsidx].FindDirectArray(bmem->member);
        } else {
          if (const auto vcb = LookupVifClocking(*inner->base, inner->member, bmem->member,
                                                 ClockingLookupDir::kRead, sidx, fb);
              vcb && vcb->ir_cb) {
            if (const auto ait = vcb->ir_cb->arrays.find(bmem->member);
                ait != vcb->ir_cb->arrays.end())
              sample_arr = ait->second;
          }
          if (!sample_arr)
            sample_arr = find_iface_array(ResolveVifInterfaceType(*inner->base, sidx, fb), bmem->member);
        }
      } else if (const auto* bid = std::get_if<lang::IdentExpr>(&bmem->base->node);
                 bid != nullptr && sidx.has_value()) {
        for (const ir::SimClockingBlock& cb : design_.clockings) {
          if (cb.owner_scope == scopes_[*sidx].scope_id && cb.name == bid->name) {
            const auto ait = cb.arrays.find(bmem->member);
            sample_arr = (ait != cb.arrays.end()) ? std::optional<ArrayId>(ait->second)
                                                  : scopes_[*sidx].FindDirectArray(bmem->member);
            break;
          }
        }
      }
      if (!sample_arr.has_value()) {
        const auto base_if = ResolveHierarchicalIfaceExpr(*bmem->base, sidx, fb, true, false);
        if (!base_if.has_value() || !base_if->scope_idx.has_value()) {
          sample_arr = find_iface_array(ResolveVifInterfaceType(*bmem->base, sidx, fb), bmem->member);
        }
      }
      if (sample_arr.has_value() && sample_arr->Index() < design_.arrays.size()) {
        auto base_ir = TryLowerClockingOrArrayExpr(*base, sidx, fb, pkg_ctx);
        if (base_ir.has_value()) {
          if (!base_ir->has_value()) return std::unexpected(std::move(*base_ir).error());
          const ir::SimArray& arr = design_.arrays[sample_arr->Index()];
          const size_t nd = arr.dims.size();
          const size_t nh = std::min(idxs.size(), nd);
          ir::IrExprPtr cur = std::move(**base_ir);
          for (size_t d = 0u; d < nh; ++d) {
            auto ke = LowerExpr(*idxs[d], sidx, fb, nullptr, pkg_ctx);
            if (!ke.has_value()) return std::unexpected(std::move(ke).error());
            const bool is_leaf = (d + 1u == nd);
            cur = std::make_unique<ir::IrExpr>(ir::IrExpr{
                .node = ir::HvlIndexReadIrExpr{.handle_expr = std::move(cur),
                                               .kind = ir::HvlKind::kDynArray,
                                               .elem_kind = is_leaf ? arr.hvl_elem_kind
                                                                    : ir::HvlKind::kDynArray,
                                               .elem_is_real = is_leaf && arr.elem_is_real,
                                               .key_expr = std::move(*ke)},
                .loc = expr.loc});
          }
          const lang::ResolvedType* elem_rt = FindArrayElemType(*sample_arr);
          if (idxs.size() > nd &&
              (arr.elem_is_real || (elem_rt != nullptr && elem_rt->kind == lang::BaseTypeKind::kReal)))
            return std::unexpected(
                Error::Make(ErrorCode::kElaboration, "packed select on a real is illegal", expr.loc));
          for (size_t d = nd; d < idxs.size(); ++d) {
            auto be = LowerExpr(*idxs[d], sidx, fb, nullptr, pkg_ctx);
            if (!be.has_value()) return std::unexpected(std::move(be).error());
            if (IsRealOperand(**be, fb))
              return std::unexpected(Error::Make(
                  ErrorCode::kElaboration, "real index is illegal in a packed select", idxs[d]->loc));
            const OuterPackedDim pdim = (elem_rt != nullptr)
                                            ? OuterPackedDimFromType(*elem_rt, d - nd)
                                            : OuterPackedDim{.four_state = arr.elem_four_state};
            const bool multi = pdim.elem_width > 1u;
            cur = std::make_unique<ir::IrExpr>(ir::IrExpr{
                .node = ir::SliceIrExpr{.base = std::move(cur),
                                        .lsb_expr = multi ? BuildPackedBitLsbExpr(
                                                                std::move(*be), pdim, 0, expr.loc)
                                                          : std::move(*be),
                                        .width = multi ? pdim.elem_width : 1u,
                                        .result_signed = pdim.elem_signed,
                                        .base_lsb = pdim.dim_lsb,
                                        .base_descending = pdim.dim_descending,
                                        .raw_zero_based = multi,
                                        .four_state = arr.elem_four_state},
                .loc = expr.loc});
          }
          return cur;
        }
      }
    }
    return std::nullopt;
  }

  // 2. Member expression: clocking reads (`cb.sig`, `bus.cb.sig`, `u_sub.if_arr[i].cb.sig`,
  //    `vif.cb.sig`), hierarchical interface handles (`gen[i].if_inst`, `u_sub.if_arr[i].modport`),
  //    interface/array signal reads, and modport validation.
  const auto* mem = std::get_if<lang::MemberExpr>(&expr.node);
  if (mem == nullptr) {
    return std::nullopt;
  }

  // 2a. Nested clocking read: `<base>.<cb_name>.<sig>` (child interface or hierarchical scope).
  if (const auto* inner_mem = std::get_if<lang::MemberExpr>(&mem->base->node);
      inner_mem != nullptr) {
    const auto if_res = ResolveHierarchicalIfaceExpr(*inner_mem->base, sidx, fb, true, true);
    if (if_res.has_value() && !if_res->oob_error.empty()) {
      return std::unexpected(Error::Make(ErrorCode::kElaboration, if_res->oob_error, expr.loc));
    }
    const std::optional<size_t> target_sidx =
        (if_res.has_value() && if_res->scope_idx.has_value())
            ? if_res->scope_idx
            : ResolveHierarchicalScopeTarget(*inner_mem->base, sidx, fb);
    if (target_sidx.has_value() && *target_sidx < scopes_.size()) {
      const ScopeId iface_scope = scopes_[*target_sidx].scope_id;
      for (const ir::SimClockingBlock& cb : design_.clockings) {
        if (cb.owner_scope != iface_scope || cb.name != inner_mem->member) continue;
        if (if_res.has_value() && !if_res->modport.empty() && scopes_[*target_sidx].elab) {
          if (auto mst = ValidateModportAccess(scopes_[*target_sidx].elab->module_name,
                                               if_res->modport, cb.name, false, expr.loc); !mst)
            return std::unexpected(std::move(mst).error());
        }
        if (auto mst = ValidateModportExprAccess(*inner_mem->base, cb.name, false, sidx, fb,
                                                 expr.loc); !mst)
          return std::unexpected(std::move(mst).error());
        if (!cb.input_skews.contains(mem->member)) {
          return std::unexpected(Error::Make(
              ErrorCode::kElaboration,
              fmt::format("cannot read non-input clocking signal '{}.{}'", cb.name, mem->member),
              expr.loc));
        }
        return std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::ObjFieldReadIrExpr{
                .obj_expr = std::make_unique<ir::IrExpr>(ir::IrExpr{
                    .node = ir::ScopeHandleIrExpr{.interface_scope = iface_scope}, .loc = expr.loc}),
                .field_name = mem->member, .preponed_sample = true,
                .input_skew = cb.input_skews.at(mem->member), .clocking_name = cb.name},
            .loc = expr.loc});
      }
    }
    if (const auto vif_cb = LookupVifClocking(*inner_mem->base, inner_mem->member, mem->member,
                                              ClockingLookupDir::kRead, sidx, fb);
        vif_cb.has_value()) {
      if (if_res.has_value() && !if_res->modport.empty()) {
        if (auto mst = ValidateModportAccess(ResolveVifInterfaceType(*inner_mem->base, sidx, fb),
                                             if_res->modport, inner_mem->member, false, expr.loc); !mst)
          return std::unexpected(std::move(mst).error());
      }
      if (auto mst = ValidateModportExprAccess(*inner_mem->base, inner_mem->member, false, sidx, fb,
                                               expr.loc); !mst)
        return std::unexpected(std::move(mst).error());
      if (vif_cb->direction_mismatch) {
        return std::unexpected(Error::Make(
            ErrorCode::kElaboration,
            fmt::format("cannot read non-input clocking signal '{}.{}'", inner_mem->member, mem->member),
            expr.loc));
      }
      auto vif_e = LowerExpr(*inner_mem->base, sidx, fb, nullptr, pkg_ctx);
      if (!vif_e.has_value()) return std::unexpected(std::move(vif_e).error());
      return std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::ObjFieldReadIrExpr{.obj_expr = std::move(*vif_e), .field_name = mem->member,
                                         .preponed_sample = true, .input_skew = vif_cb->skew,
                                         .clocking_name = inner_mem->member},
          .loc = expr.loc});
    }
  }

  // 2b. Direct clocking block read in current scope (`cb.data`).
  if (const auto* bid = std::get_if<lang::IdentExpr>(&mem->base->node);
      bid != nullptr && sidx.has_value()) {
    for (const ir::SimClockingBlock& cb : design_.clockings) {
      if (cb.owner_scope != scopes_[*sidx].scope_id || cb.name != bid->name) continue;
      if (!cb.signals.contains(mem->member) && !cb.arrays.contains(mem->member) &&
          !cb.input_skews.contains(mem->member) && !cb.output_skews.contains(mem->member)) {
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
          .node = ir::ObjFieldReadIrExpr{
              .obj_expr = std::make_unique<ir::IrExpr>(ir::IrExpr{
                  .node = ir::ScopeHandleIrExpr{.interface_scope = cb.owner_scope}, .loc = expr.loc}),
              .field_name = mem->member, .preponed_sample = true,
              .input_skew = cb.input_skews.at(mem->member), .clocking_name = cb.name},
          .loc = expr.loc});
    }
  }

  // 2c. Bare hierarchical interface handle (`gen[i].if_inst`, `u_sub.if_port`, `u_sub.if_arr[i].mp`).
  if (const auto self_if = ResolveHierarchicalIfaceExpr(expr, sidx, fb, true, true);
      self_if.has_value() && (!self_if->oob_error.empty() || self_if->scope_idx.has_value() ||
                              (self_if->dyn_array.has_value() && self_if->dyn_index_expr != nullptr))) {
    return emit_iface_handle(*self_if);
  }

  // 2d. Hierarchical interface / instance-array signal read (`u_sub.if_arr[i].data`, `gen[i].if_inst.data`).
  if (const auto base_if = ResolveHierarchicalIfaceExpr(*mem->base, sidx, fb, true, false);
      base_if.has_value()) {
    const bool is_iface_or_arr =
        !base_if->oob_error.empty() || base_if->dyn_array.has_value() ||
        std::holds_alternative<lang::IndexExpr>(mem->base->node) ||
        (base_if->scope_idx.has_value() && *base_if->scope_idx < scopes_.size() &&
         scopes_[*base_if->scope_idx].elab && scopes_[*base_if->scope_idx].elab->is_interface);
    if (is_iface_or_arr) {
      if (!base_if->oob_error.empty())
        return std::unexpected(Error::Make(ErrorCode::kElaboration, base_if->oob_error, expr.loc));
      if (!base_if->modport.empty()) {
        const size_t sample = base_if->scope_idx.value_or(
            (base_if->dyn_array && !base_if->dyn_array->elem_scope_indices.empty())
                ? base_if->dyn_array->elem_scope_indices[0] : scopes_.size());
        if (sample < scopes_.size() && scopes_[sample].elab) {
          if (auto mst = ValidateModportAccess(scopes_[sample].elab->module_name, base_if->modport,
                                               mem->member, false, expr.loc); !mst)
            return std::unexpected(std::move(mst).error());
        }
      }
      if (base_if->scope_idx.has_value()) {
        if (const auto sid = scopes_[*base_if->scope_idx].FindDirectSignal(mem->member); sid) {
          MarkNonLocalRef();
          return std::make_unique<ir::IrExpr>(
              ir::IrExpr{.node = ir::SignalReadExpr{.signal = *sid}, .loc = expr.loc});
        }
      } else if (base_if->dyn_array.has_value()) {
        auto base_e = LowerExpr(*mem->base, sidx, fb, nullptr, pkg_ctx);
        if (!base_e.has_value()) return std::unexpected(std::move(base_e).error());
        return std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::ObjFieldReadIrExpr{.obj_expr = std::move(*base_e), .field_name = mem->member,
                                           .preponed_sample = false},
            .loc = expr.loc});
      }
    }
  }

  // 2e. Validate modport membership for plain `bus.sig` / `vif.sig` reads, and lower virtual
  //     interface unpacked array reads (`vif.arr`) via `EvalClockingOrVifFieldRead`.
  if (auto mst = ValidateModportExprAccess(*mem->base, mem->member, false, sidx, fb, expr.loc); !mst)
    return std::unexpected(std::move(mst).error());
  const std::string vif_iface = ResolveVifInterfaceType(*mem->base, sidx, fb);
  if (!vif_iface.empty() && find_iface_array(vif_iface, mem->member).has_value()) {
    const auto static_if = ResolveHierarchicalIfaceExpr(*mem->base, sidx, fb, true, false);
    if (!static_if.has_value() || !static_if->scope_idx.has_value()) {
      auto vif_e = LowerExpr(*mem->base, sidx, fb, nullptr, pkg_ctx);
      if (!vif_e.has_value()) return std::unexpected(std::move(vif_e).error());
      return std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::ObjFieldReadIrExpr{.obj_expr = std::move(*vif_e), .field_name = mem->member,
                                         .preponed_sample = false, .input_skew = 0u,
                                         .clocking_name = "$vif_arr"},
          .loc = expr.loc});
    }
  }
  return std::nullopt;
}

}  // namespace svpp::frontend::detail
