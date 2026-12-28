/**
 * @file lower_port_collapse.cpp
 * @brief Guarded input/output port feedthrough collapsing via `svpp::ir::SimSignalAlias`.
 */
#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "lower_gate_switch_util.hpp"
#include "lower_internal.hpp"
#include "lower_port_conn_util.hpp"

namespace svpp::frontend::detail {

namespace {

bool MapHasModName(
    const std::unordered_map<const lang::ModuleDecl*, std::unordered_set<std::string>>& tbl,
    const lang::ModuleDecl* mod, const std::string& name) noexcept {
  if (mod == nullptr) {
    return false;
  }
  const auto it = tbl.find(mod);
  return it != tbl.end() && it->second.contains(name);
}

bool StructFieldsEqual(const std::vector<ir::StructFieldInfo>& psig_fields,
                       const std::vector<lang::ResolvedStructField>& port_fields) noexcept {
  if (psig_fields.size() != port_fields.size()) {
    return false;
  }
  for (size_t i = 0u; i < psig_fields.size(); ++i) {
    const ir::StructFieldInfo& a = psig_fields[i];
    const lang::ResolvedStructField& b = port_fields[i];
    if (a.name != b.name || a.lsb_offset != b.lsb_offset || a.width != b.width ||
        a.is_signed != b.is_signed || a.four_state != b.four_state || a.is_real != b.is_real) {
      return false;
    }
  }
  return true;
}

}  // namespace

bool Lowerer::HasPortDelayToken(SourceLoc name_loc) const noexcept {
  if (!name_loc.IsKnown() || tokens_.empty()) {
    return false;
  }
  const auto lit = token_idx_by_loc_.find(PackLocKey(name_loc));
  if (lit == token_idx_by_loc_.end()) {
    return false;
  }
  int paren_depth = 0;
  int bracket_depth = 0;
  for (size_t back = lit->second; back > 0u;) {
    const lang::Token& prev = tokens_[--back];
    if (prev.kind == lang::TokenKind::kRParen) {
      ++paren_depth;
    } else if (prev.kind == lang::TokenKind::kLParen) {
      if (paren_depth == 0) {
        break;
      }
      --paren_depth;
    } else if (prev.kind == lang::TokenKind::kRBracket) {
      ++bracket_depth;
    } else if (prev.kind == lang::TokenKind::kLBracket) {
      if (bracket_depth > 0) {
        --bracket_depth;
      }
    } else if (paren_depth == 0 && bracket_depth == 0) {
      if (prev.kind == lang::TokenKind::kHash || prev.text == "#") {
        return true;
      }
      if (prev.kind == lang::TokenKind::kSemicolon || prev.kind == lang::TokenKind::kKwInput ||
          prev.kind == lang::TokenKind::kKwOutput || prev.kind == lang::TokenKind::kKwInout ||
          prev.kind == lang::TokenKind::kKwModule || prev.kind == lang::TokenKind::kKwBegin ||
          prev.kind == lang::TokenKind::kKwEnd) {
        break;
      }
    }
  }
  // Also scan forward when `name_loc` points to the net/direction keyword before `#delay`.
  int fwd_paren = 0;
  int fwd_bracket = 0;
  const size_t fwd_end = std::min(tokens_.size(), lit->second + 32u);
  for (size_t fwd = lit->second + 1u; fwd < fwd_end; ++fwd) {
    const lang::Token& tok = tokens_[fwd];
    if (tok.kind == lang::TokenKind::kLParen) {
      ++fwd_paren;
    } else if (tok.kind == lang::TokenKind::kRParen) {
      if (fwd_paren == 0) {
        break;
      }
      --fwd_paren;
    } else if (tok.kind == lang::TokenKind::kLBracket) {
      ++fwd_bracket;
    } else if (tok.kind == lang::TokenKind::kRBracket) {
      if (fwd_bracket > 0) {
        --fwd_bracket;
      }
    } else if (fwd_paren == 0 && fwd_bracket == 0) {
      if (tok.kind == lang::TokenKind::kHash || tok.text == "#") {
        return true;
      }
      if (tok.kind == lang::TokenKind::kSemicolon || tok.kind == lang::TokenKind::kComma ||
          tok.text == "=" || tok.kind == lang::TokenKind::kIdent) {
        break;
      }
    }
  }
  return false;
}

void Lowerer::PopulateChildWriterCounts(size_t ctx_idx) {
  if (preserve_port_signals_ || ctx_idx >= scopes_.size()) {
    return;
  }
  ScopeContext& ctx = scopes_[ctx_idx];
  if (ctx.elab == nullptr) {
    return;
  }
  for (const lang::ElaboratedSignal& esig : ctx.elab->Signals()) {
    if (esig.init_expr != nullptr) {
      ctx.signals_with_init.insert(esig.name);
    }
  }
  for (const lang::ElaboratedSignal& esig : ctx.elab->Ports()) {
    if (esig.init_expr != nullptr) {
      ctx.signals_with_init.insert(esig.name);
    }
  }
  for (const lang::ElaboratedInstance& child : ctx.elab->children) {
    if (child.inst_ast == nullptr) {
      continue;
    }
    const auto pmap = BuildPortConnMap(*child.inst_ast, child.Ports());
    for (const lang::ElaboratedSignal& cport : child.Ports()) {
      if (cport.port_dir == lang::PortDir::kInput) {
        continue;
      }
      const auto pit = pmap.find(cport.name);
      if (pit == pmap.end()) {
        continue;
      }
      if (pit->second.expr == nullptr) {
        ctx.child_non_input_port_writers[cport.name] += 1u;
      } else {
        std::unordered_set<std::string> touched;
        CollectAllPlainIdents(pit->second.expr, touched, &port_collapse_.xmr_written_leaf_names);
        for (const std::string& id : touched) {
          ctx.child_non_input_port_writers[id] += 1u;
        }
      }
    }
  }
}

bool Lowerer::TryCollapsePort(size_t ctx_idx, size_t parent_ctx_idx,
                              const lang::ElaboratedSignal& eff_port,
                              const std::unordered_map<std::string, PortConnEntry>& port_conn_map,
                              const lang::PortDecl* port_decl,
                              const lang::ElaboratedSignal* body_sig, bool esig_is_borrowed) {
  if (preserve_port_signals_) {
    return false;
  }
  if (eff_port.port_dir != lang::PortDir::kInput && eff_port.port_dir != lang::PortDir::kOutput) {
    return false;
  }

  ScopeContext& ctx = scopes_[ctx_idx];
  ScopeContext& pctx = scopes_[parent_ctx_idx];
  if (ctx.elab == nullptr || pctx.elab == nullptr) {
    return false;
  }
  const lang::ElaboratedInstance& inst = *ctx.elab;
  const lang::ElaboratedInstance& parent_inst = *pctx.elab;

  // Common predicate 1: regular non-root, non-array, non-protected, non-specify module.
  if (inst.is_interface || inst.is_program || inst.is_checker ||
      (inst.decl != nullptr && inst.decl->is_primitive) || inst.array_elem_index.has_value()) {
    return false;
  }
  const ir::SimScope& child_sc = design_.scopes[ctx.scope_id.Index()];
  const ir::SimScope& parent_sc = design_.scopes[pctx.scope_id.Index()];
  if (child_sc.ip_protected || parent_sc.ip_protected ||
      protected_modules_.contains(child_sc.module_name) ||
      protected_modules_.contains(parent_sc.module_name)) {
    return false;
  }
  if (inst.decl != nullptr && port_collapse_.modules_with_specify.contains(inst.decl)) {
    return false;
  }

  // Common predicate 2: no init_expr, drive/charge strength, #delay, force, or clocking ref.
  if (eff_port.init_expr != nullptr || (body_sig != nullptr && body_sig->init_expr != nullptr) ||
      (port_decl != nullptr && port_decl->default_value != nullptr)) {
    return false;
  }
  if (!eff_port.type.drive_strength.Empty() ||
      eff_port.type.charge_strength != lang::ChargeStrength::kNone) {
    return false;
  }
  if (HasPortDelayToken(eff_port.loc) ||
      (body_sig != nullptr && HasPortDelayToken(body_sig->loc))) {
    return false;
  }
  if (port_collapse_.forced_xmr_leaf_names.contains(eff_port.name) ||
      port_collapse_.xmr_written_leaf_names.contains(eff_port.name) ||
      port_collapse_.clocking_xmr_leaf_names.contains(eff_port.name) ||
      MapHasModName(port_collapse_.has_strength_or_delay, inst.decl, eff_port.name) ||
      MapHasModName(port_collapse_.forced_local_names, inst.decl, eff_port.name) ||
      MapHasModName(port_collapse_.clocking_local_names, inst.decl, eff_port.name)) {
    return false;
  }

  // Common predicate 3: explicit plain whole-signal IdentExpr or implicit `.name`/`.*`.
  const auto cit = port_conn_map.find(eff_port.name);
  if (cit == port_conn_map.end()) {
    return false;
  }
  if (cit->second.expr == nullptr && inst.is_bind && cit->second.from_wildcard &&
      !ParentHasWildcardPortMatch(parent_ctx_idx, eff_port.name)) {
    return false;
  }
  std::string parent_name;
  if (cit->second.expr == nullptr) {
    parent_name = eff_port.name;
  } else if (const auto* pid = std::get_if<lang::IdentExpr>(&cit->second.expr->node);
             pid != nullptr && pid->package_scope.empty() && pid->scope_chain.empty()) {
    parent_name = pid->name;
  } else {
    return false;
  }
  if (pctx.inout_aliases.contains(parent_name) ||
      LookupScopeArray(parent_ctx_idx, parent_name).has_value()) {
    return false;
  }
  const auto psig_opt = LookupScopeSignal(parent_ctx_idx, parent_name);
  if (!psig_opt.has_value() || psig_opt->Index() >= design_.signals.size()) {
    return false;
  }
  const SignalId psig_id = *psig_opt;
  const ir::SimSignal& psig = design_.signals[psig_id.Index()];

  // Common predicate 4: exact type/layout match with parent SimSignal.
  if (psig.hvl_kind != ir::HvlKind::kNone || !eff_port.unpacked_dims.empty() ||
      ClassifyHvlKind(eff_port.type, eff_port.unpacked_dims, ctx_idx) != ir::HvlKind::kNone) {
    return false;
  }
  if (!eff_port.type.is_packed && !eff_port.type.struct_fields.empty()) {
    return false;
  }
  if (psig.width != eff_port.type.width || psig.msb != eff_port.type.msb ||
      psig.lsb != eff_port.type.lsb || psig.is_signed != eff_port.type.is_signed ||
      psig.four_state != eff_port.type.four_state) {
    return false;
  }
  const bool child_is_real = (eff_port.type.kind == lang::BaseTypeKind::kReal);
  if (psig.is_real != child_is_real || psig.is_shortreal != eff_port.type.is_shortreal ||
      psig.is_user_nettype || eff_port.type.is_user_nettype) {
    return false;
  }
  const NetKind child_nk = ConvertNetKind(eff_port.type.net_kind);
  const auto is_var_or_wire = [](NetKind nk) noexcept {
    return nk == NetKind::kVar || nk == NetKind::kWire;
  };
  if (!is_var_or_wire(psig.net_kind) || !is_var_or_wire(child_nk)) {
    return false;
  }
  if (psig.enum_id.has_value() != !eff_port.type.enum_members.empty()) {
    return false;
  }
  if (psig.enum_id.has_value() && psig.enum_id != RegisterEnumType(eff_port.type)) {
    return false;
  }
  if (!StructFieldsEqual(psig.struct_fields, eff_port.type.struct_fields)) {
    return false;
  }

  // Direction-specific predicates.
  if (eff_port.port_dir == lang::PortDir::kInput) {
    // Input predicate 5: strictly read-only in child.
    if (ctx.child_non_input_port_writers.contains(eff_port.name) ||
        MapHasModName(port_collapse_.body_written_local_names, inst.decl, eff_port.name) ||
        MapHasModName(port_collapse_.child_written_local_names, inst.decl, eff_port.name)) {
      return false;
    }
  } else {
    // Output predicate 5: exact net_kind match so CheckProceduralTarget stays 100% sound.
    if (child_nk != psig.net_kind || psig.is_const) {
      return false;
    }
    // Output predicate 6: parent signal not forced, no XMR/clocking ref, no net delay/strength,
    // no parent-body writer/init/input/inout, and strictly single child output writer.
    if (port_collapse_.forced_xmr_leaf_names.contains(parent_name) ||
        port_collapse_.xmr_written_leaf_names.contains(parent_name) ||
        port_collapse_.clocking_xmr_leaf_names.contains(parent_name) ||
        HasPortDelayToken(psig.loc) ||
        MapHasModName(port_collapse_.has_strength_or_delay, parent_inst.decl, parent_name) ||
        pctx.signals_with_init.contains(parent_name) ||
        MapHasModName(port_collapse_.forced_local_names, parent_inst.decl, parent_name) ||
        MapHasModName(port_collapse_.body_written_local_names, parent_inst.decl, parent_name) ||
        MapHasModName(port_collapse_.clocking_local_names, parent_inst.decl, parent_name)) {
      return false;
    }
    for (const lang::ElaboratedSignal& pp : parent_inst.Ports()) {
      if (pp.name == parent_name && pp.port_dir != lang::PortDir::kOutput) {
        return false;
      }
    }
    if (const auto wit = pctx.child_non_input_port_writers.find(parent_name);
        wit != pctx.child_non_input_port_writers.end() && wit->second > 1u) {
      return false;
    }
    if (!pctx.collapsed_output_claimed.insert(psig_id.raw).second) {
      return false;
    }
  }

  // Collapse port onto parent SimSignal and emit SimSignalAlias metadata!
  ctx.signals.emplace(eff_port.name, psig_id);
  ctx.signal_types.emplace(eff_port.name, InternScopeType(eff_port.type, esig_is_borrowed));
  ctx.collapsed_ports.insert(eff_port.name);

  const auto alias_idx = static_cast<uint32_t>(design_.signal_aliases.size());
  design_.signal_aliases.push_back(ir::SimSignalAlias{
      .scope = ctx.scope_id,
      .name = eff_port.name,
      .full_path = child_sc.full_path + "." + eff_port.name,
      .target = psig_id,
      .net_kind = child_nk,
      .is_port = true,
      .is_input_port = (eff_port.port_dir == lang::PortDir::kInput),
      .is_inout = false,
      .ip_protected = false,
  });
  design_.scopes[ctx.scope_id.Index()].signal_aliases.push_back(alias_idx);
  design_.InsertSignalAliasPath(alias_idx);
  return true;
}

}  // namespace svpp::frontend::detail
