#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <unordered_set>

#include "lower_internal.hpp"
#include "sv/sema/type_format.hpp"

namespace svpp::frontend::detail {

std::string Lowerer::FormatAstExpr(const lang::Expr& expr, uint32_t depth) {
  (void)depth;
  return sv::sema::FormatExpr(expr);
}

ir::IrExprPtr Lowerer::MakeConstU32(uint32_t v, SourceLoc loc) {
  return std::make_unique<ir::IrExpr>(ir::IrExpr{
      .node = ir::ConstExpr{.value = Logic4::FromU64(32, v, false)},
      .loc = loc,
  });
}

std::optional<uint32_t> Lowerer::ResolveSubprogram(const std::string& pkg_scope,
                                                   const std::string& name,
                                                   std::optional<size_t> sidx,
                                                   const std::string& pkg_ctx) const {
  if (!pkg_scope.empty()) {
    if (const auto pit = pkg_subprograms_.find(pkg_scope); pit != pkg_subprograms_.end()) {
      if (const auto fit = pit->second.find(name); fit != pit->second.end()) {
        return fit->second;
      }
    }
    return std::nullopt;
  }
  const std::string& active_pkg = !pkg_ctx.empty() ? pkg_ctx : current_pkg_ctx_;
  if (!active_pkg.empty()) {
    if (const auto pit = pkg_subprograms_.find(active_pkg); pit != pkg_subprograms_.end()) {
      if (const auto fit = pit->second.find(name); fit != pit->second.end()) {
        return fit->second;
      }
    }
    // IEEE 1800-2023 §26.3: Package-level `import other_pkg::*;` / `import other_pkg::fn;`
    // makes imported functions/tasks visible unqualified in package functions and classes.
    if (const auto pdit = elab_.packages.find(active_pkg);
        pdit != elab_.packages.end() && pdit->second != nullptr) {
      for (const lang::ModuleItem& item : pdit->second->items) {
        const auto* imp = std::get_if<lang::ImportDecl>(&item.node);
        if (imp == nullptr || (imp->symbol_name != "*" && imp->symbol_name != name)) {
          continue;
        }
        if (const auto ipit = pkg_subprograms_.find(imp->package_name);
            ipit != pkg_subprograms_.end()) {
          if (const auto fit = ipit->second.find(name); fit != ipit->second.end()) {
            return fit->second;
          }
        }
      }
    }
  }
  if (current_class_.IsValid() && current_class_.Index() < class_ast_by_id_.size() &&
      class_ast_by_id_[current_class_.Index()] != nullptr) {
    for (const lang::ImportDecl& imp : class_ast_by_id_[current_class_.Index()]->imports) {
      if (imp.symbol_name != "*" && imp.symbol_name != name) {
        continue;
      }
      if (const auto pit = pkg_subprograms_.find(imp.package_name); pit != pkg_subprograms_.end()) {
        if (const auto fit = pit->second.find(name); fit != pit->second.end()) {
          return fit->second;
        }
      }
    }
  }
  if (sidx.has_value()) {
    if (const auto sit = scopes_[*sidx].subprograms.find(name);
        sit != scopes_[*sidx].subprograms.end()) {
      return sit->second;
    }
    if (scopes_[*sidx].elab != nullptr && scopes_[*sidx].elab->decl != nullptr) {
      for (const lang::ModuleItem& item : scopes_[*sidx].elab->decl->items) {
        const auto* imp = std::get_if<lang::ImportDecl>(&item.node);
        if (imp == nullptr || (imp->symbol_name != "*" && imp->symbol_name != name)) {
          continue;
        }
        if (const auto pit = pkg_subprograms_.find(imp->package_name);
            pit != pkg_subprograms_.end()) {
          if (const auto fit = pit->second.find(name); fit != pit->second.end()) {
            return fit->second;
          }
        }
      }
    }
  }
  if (const auto uit = unit_subprograms_.find(name); uit != unit_subprograms_.end()) {
    return uit->second;
  }
  // IEEE 1800-2023 §23.8 / Verilog-AMS §6.8: Upward lexical/instance name referencing.
  if (sidx.has_value() && *sidx < scopes_.size()) {
    std::optional<size_t> walk = scopes_[*sidx].parent_ctx_idx;
    for (uint32_t guard = 0; guard < 128u && walk.has_value(); ++guard) {
      if (const auto sit = scopes_[*walk].subprograms.find(name);
          sit != scopes_[*walk].subprograms.end()) {
        return sit->second;
      }
      walk = scopes_[*walk].parent_ctx_idx;
    }
  }
  return std::nullopt;
}

void Lowerer::RecordLowerError(const Error& err, DiagnosticCode code, uint32_t span_len) const {
  if (diags_ == nullptr) {
    return;
  }
  DiagnosticCode resolved = code;
  if (resolved == DiagnosticCode::kElabGeneral) {
    if (err.message.starts_with("unknown identifier") ||
        err.message.starts_with("unknown lvalue identifier") ||
        err.message.starts_with("inout port connection")) {
      resolved = DiagnosticCode::kElabUnknownIdent;
    } else if (err.message.starts_with("unknown function/task") ||
               err.message.starts_with("unknown hierarchical task/function")) {
      resolved = DiagnosticCode::kElabUnknownSubprogram;
    } else if (err.message.starts_with("unsupported assignment target")) {
      resolved = DiagnosticCode::kElabUnsupportedTarget;
    }
  }
  uint32_t len = span_len;
  if (len <= 1u) {
    const size_t q1 = err.message.find('\'');
    if (q1 != std::string::npos) {
      const size_t q2 = err.message.find('\'', q1 + 1);
      if (q2 != std::string::npos && q2 > q1 + 1) {
        len = static_cast<uint32_t>(q2 - q1 - 1);
      }
    }
  }
  Diagnostic d = Diagnostic::MakeError(resolved, err.message, sources_.MakeSpan(err.loc, len));
  d.suggestions = err.suggestions;
  sources_.EnrichDiagnostic(d, err.loc, 0);
  diags_->Emit(std::move(d));
}

std::vector<std::string> Lowerer::SuggestIdentifier(std::string_view needle,
                                                    std::optional<size_t> sidx,
                                                    const LocalFrameBuilder* fb) const {
  std::vector<std::string_view> cands;
  if (fb != nullptr) {
    for (const auto& [k, _] : fb->slot_by_name) {
      cands.push_back(k);
    }
    for (const auto& [k, _] : fb->static_signals) {
      cands.push_back(k);
    }
  }
  if (sidx.has_value() && *sidx < scopes_.size()) {
    const ScopeContext& sc = scopes_[*sidx];
    for (const auto& [k, _] : sc.signals) {
      cands.push_back(k);
    }
    for (const auto& [k, _] : sc.arrays) {
      cands.push_back(k);
    }
    for (const auto& [k, _] : sc.inout_aliases) {
      cands.push_back(k);
    }
    if (sc.elab != nullptr) {
      for (const auto& [k, _] : sc.elab->params) {
        cands.push_back(k);
      }
      for (const auto& [k, _] : sc.elab->enum_constants) {
        cands.push_back(k);
      }
    }
  }
  if (current_class_.IsValid() && current_class_.Index() < design_.classes.size()) {
    for (const auto& [k, _] : design_.classes[current_class_.Index()].field_index) {
      cands.push_back(k);
    }
  }
  return DidYouMean(needle, cands);
}

std::vector<std::string> Lowerer::SuggestSubprogram(std::string_view needle,
                                                    std::optional<size_t> sidx,
                                                    const std::string& pkg_ctx) const {
  std::vector<std::string_view> cands;
  const std::string& active_pkg = !pkg_ctx.empty() ? pkg_ctx : current_pkg_ctx_;
  if (!active_pkg.empty()) {
    if (const auto pit = pkg_subprograms_.find(active_pkg); pit != pkg_subprograms_.end()) {
      for (const auto& [k, _] : pit->second) {
        cands.push_back(k);
      }
    }
    if (const auto pdit = elab_.packages.find(active_pkg);
        pdit != elab_.packages.end() && pdit->second != nullptr) {
      for (const lang::ModuleItem& item : pdit->second->items) {
        const auto* imp = std::get_if<lang::ImportDecl>(&item.node);
        if (imp == nullptr) {
          continue;
        }
        if (const auto ipit = pkg_subprograms_.find(imp->package_name);
            ipit != pkg_subprograms_.end()) {
          for (const auto& [k, _] : ipit->second) {
            if (imp->symbol_name == "*" || imp->symbol_name == k) {
              cands.push_back(k);
            }
          }
        }
      }
    }
  }
  if (sidx.has_value() && *sidx < scopes_.size()) {
    std::optional<size_t> walk = sidx;
    for (uint32_t guard = 0; guard < 128u && walk.has_value(); ++guard) {
      for (const auto& [k, _] : scopes_[*walk].subprograms) {
        cands.push_back(k);
      }
      walk = scopes_[*walk].parent_ctx_idx;
    }
  }
  for (const auto& [k, _] : unit_subprograms_) {
    cands.push_back(k);
  }
  return DidYouMean(needle, cands);
}

std::vector<std::string> Lowerer::SuggestParentSignal(std::string_view needle,
                                                      size_t parent_idx) const {
  if (parent_idx >= scopes_.size()) {
    return {};
  }
  std::vector<std::string_view> cands;
  for (const auto& [k, _] : scopes_[parent_idx].signals) {
    cands.push_back(k);
  }
  for (const auto& [k, _] : scopes_[parent_idx].inout_aliases) {
    cands.push_back(k);
  }
  return DidYouMean(needle, cands);
}

Result<uint32_t> Lowerer::ResolveCallee(const lang::Expr& callee, std::optional<size_t> sidx,
                                        const std::string& pkg_ctx) const {
  if (const auto* id = std::get_if<lang::IdentExpr>(&callee.node); id != nullptr) {
    if (!id->scope_chain.empty() || !id->package_scope.empty()) {
      SVPP_RETURN_IF_ERROR(CheckClassScope(*id, sidx, callee.loc));
      if (const auto csub = TryResolveScopedClassMethod(*id, sidx); csub.has_value()) {
        if (const auto cid = ResolveScopedClassTarget(*id, sidx); cid.has_value()) {
          SVPP_RETURN_IF_ERROR(
              CheckMethodAccess(design_.classes[cid->Index()], id->name, callee.loc));
        }
        return *csub;
      }
    }
    if (const auto sid = ResolveSubprogram(id->package_scope, id->name, sidx, pkg_ctx);
        sid.has_value()) {
      return *sid;
    }
    return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                       fmt::format("unknown function/task '{}'", id->name),
                                       callee.loc)
                               .WithSuggestions(SuggestSubprogram(id->name, sidx, pkg_ctx)));
  }
  // Hierarchical task/function call: downward (`u_b0.do_write(...)`), upward (§23.8
  // `parent_mod.uvm_ms_info(...)`), or rooted (`top.bridge.fn(...)`).
  if (const auto* mem = std::get_if<lang::MemberExpr>(&callee.node); mem != nullptr) {
    if (mem->base != nullptr) {
      if (const auto target_sidx = ResolveHierarchicalScopeTarget(*mem->base, sidx, nullptr);
          target_sidx.has_value()) {
        if (const auto fit = scopes_[*target_sidx].subprograms.find(mem->member);
            fit != scopes_[*target_sidx].subprograms.end()) {
          return fit->second;
        }
        std::vector<std::string_view> cands;
        for (const auto& [k, _] : scopes_[*target_sidx].subprograms) {
          cands.push_back(k);
        }
        return std::unexpected(
            Error::Make(ErrorCode::kElaboration,
                        fmt::format("unknown hierarchical task/function '.{}'", mem->member),
                        callee.loc)
                .WithSuggestions(DidYouMean(mem->member, cands)));
      }
    }
    return std::unexpected(Error::Make(
        ErrorCode::kElaboration,
        fmt::format("unknown hierarchical task/function '.{}'", mem->member), callee.loc));
  }
  return std::unexpected(
      Error::Make(ErrorCode::kElaboration, "unsupported callee expression", callee.loc));
}

lang::ResolvedType Lowerer::ResolveAstTypeQuick(const lang::DataType& dt,
                                                std::optional<size_t> sidx) const {
  if (dt.kind == lang::BaseTypeKind::kStructPacked || dt.kind == lang::BaseTypeKind::kUnionPacked ||
      dt.kind == lang::BaseTypeKind::kUnionTagged) {
    return ResolveDataTypeFull(dt, sidx);
  }
  if (dt.kind == lang::BaseTypeKind::kNamed) {
    // IEEE 1800-2023 §8.23: Class-scoped typedef (`uvm_resource_types::rsrc_q_t`, `C::my_t`).
    if (!dt.package_name.empty()) {
      if (const auto ptit = elab_.package_typedefs.find(dt.package_name);
          ptit != elab_.package_typedefs.end()) {
        if (const auto tit = ptit->second.find(dt.type_name); tit != ptit->second.end()) {
          return tit->second;
        }
      }
      if (const auto pit = elab_.packages.find(dt.package_name);
          pit != elab_.packages.end() && pit->second != nullptr) {
        for (const lang::ModuleItem& pitem : pit->second->items) {
          if (const auto* td = std::get_if<lang::TypedefDecl>(&pitem.node);
              td != nullptr && td->name == dt.type_name &&
              (td->type.kind != lang::BaseTypeKind::kNamed || td->type.type_name != dt.type_name)) {
            return ResolveDataTypeFull(td->type, sidx);
          }
        }
      }
      // IEEE 1800-2023 §8.25: Inside a specialized class method (`function codec::ham_t
      // codec::mask_ham(...)`), resolve `codec::ham_t` in the active specialization first.
      // Also dereference class-local typedefs/type params (e.g. `typedef ref_c#(T, D) ref_t;
      // typedef ref_t::step_res_t step_res_t;`) and block/scope typedefs.
      std::optional<ClassId> scoped_cid;
      if (current_class_.IsValid() && current_class_.Index() < class_ast_by_id_.size() &&
          class_ast_by_id_[current_class_.Index()] != nullptr &&
          class_ast_by_id_[current_class_.Index()]->name == dt.package_name) {
        scoped_cid = current_class_;
      } else {
        scoped_cid = LookupClassByName(dt.package_name, sidx);
      }
      if (!scoped_cid.has_value() && current_class_.IsValid()) {
        ClassId walk = current_class_;
        for (uint32_t g = 0; g < 32u && walk.IsValid() && !scoped_cid.has_value(); ++g) {
          if (walk.Index() < class_param_envs_.size()) {
            const auto& penv = class_param_envs_[walk.Index()];
            if (const auto tdit = penv.typedefs.find(dt.package_name);
                tdit != penv.typedefs.end() && tdit->second.kind == lang::BaseTypeKind::kNamed &&
                !tdit->second.type_name.empty()) {
              scoped_cid = LookupClassByName(tdit->second.type_name, sidx);
            } else if (const auto tpit = penv.type_params.find(dt.package_name);
                       tpit != penv.type_params.end() &&
                       tpit->second.kind == lang::BaseTypeKind::kNamed &&
                       !tpit->second.type_name.empty()) {
              scoped_cid = LookupClassByName(tpit->second.type_name, sidx);
            }
          }
          walk = design_.classes[walk.Index()].base_class;
        }
      }
      if (!scoped_cid.has_value()) {
        if (const auto bit = block_typedefs_.find(dt.package_name);
            bit != block_typedefs_.end() && bit->second.kind == lang::BaseTypeKind::kNamed &&
            !bit->second.type_name.empty()) {
          scoped_cid = LookupClassByName(bit->second.type_name, sidx);
        }
      }
      if (!scoped_cid.has_value() && sidx.has_value() && *sidx < scopes_.size() &&
          scopes_[*sidx].elab != nullptr) {
        if (const auto stit = scopes_[*sidx].elab->typedefs.find(dt.package_name);
            stit != scopes_[*sidx].elab->typedefs.end() &&
            stit->second.kind == lang::BaseTypeKind::kNamed && !stit->second.type_name.empty()) {
          scoped_cid = LookupClassByName(stit->second.type_name, sidx);
        }
      }
      if (scoped_cid.has_value()) {
        ClassId walk = *scoped_cid;
        for (uint32_t g = 0; g < 32u && walk.IsValid(); ++g) {
          if (walk.Index() < class_param_envs_.size()) {
            const auto& penv = class_param_envs_[walk.Index()];
            if (const auto tdit = penv.typedefs.find(dt.type_name); tdit != penv.typedefs.end()) {
              return tdit->second;
            }
            if (const auto tpit = penv.type_params.find(dt.type_name);
                tpit != penv.type_params.end()) {
              return tpit->second;
            }
          }
          walk = design_.classes[walk.Index()].base_class;
        }
      }
    }
    if (const auto bit = block_typedefs_.find(dt.type_name); bit != block_typedefs_.end()) {
      return bit->second;
    }
    if (current_class_.IsValid() && current_class_.Index() < class_param_envs_.size()) {
      const auto& penv = class_param_envs_[current_class_.Index()];
      if (const auto tpit = penv.type_params.find(dt.type_name); tpit != penv.type_params.end()) {
        return tpit->second;
      }
      if (const auto tdit = penv.typedefs.find(dt.type_name); tdit != penv.typedefs.end()) {
        return tdit->second;
      }
    }
    if (dt.package_name.empty() && current_class_.IsValid() &&
        current_class_.Index() < class_ast_by_id_.size() &&
        class_ast_by_id_[current_class_.Index()] != nullptr) {
      for (const lang::ImportDecl& imp : class_ast_by_id_[current_class_.Index()]->imports) {
        if (imp.symbol_name != "*" && imp.symbol_name != dt.type_name) {
          continue;
        }
        if (const auto pit = elab_.packages.find(imp.package_name);
            pit != elab_.packages.end() && pit->second != nullptr) {
          for (const lang::ModuleItem& pitem : pit->second->items) {
            if (const auto* td = std::get_if<lang::TypedefDecl>(&pitem.node);
                td != nullptr && td->name == dt.type_name &&
                (td->type.kind != lang::BaseTypeKind::kNamed ||
                 td->type.type_name != dt.type_name)) {
              return ResolveDataTypeFull(td->type, sidx);
            }
          }
        }
      }
    }
    if (sidx.has_value()) {
      if (const auto tit = scopes_[*sidx].elab->typedefs.find(dt.type_name);
          tit != scopes_[*sidx].elab->typedefs.end()) {
        return tit->second;
      }
    } else {
      if (current_class_.IsValid() && current_class_.Index() < class_owner_inst_by_id_.size()) {
        if (const lang::ElaboratedInstance* owner = class_owner_inst_by_id_[current_class_.Index()];
            owner != nullptr) {
          if (const auto tit = owner->typedefs.find(dt.type_name); tit != owner->typedefs.end()) {
            return tit->second;
          }
        }
      }
      for (const ScopeContext& sc : scopes_) {
        if (const auto tit = sc.elab->typedefs.find(dt.type_name); tit != sc.elab->typedefs.end()) {
          return tit->second;
        }
      }
      if (scopes_.empty()) {
        for (const lang::ElaboratedInstance& root : elab_.roots) {
          if (const auto tit = root.typedefs.find(dt.type_name); tit != root.typedefs.end()) {
            return tit->second;
          }
        }
      }
    }
    if (dt.package_name.empty() && dt.class_param_args.empty() &&
        !design_.class_by_name.contains(dt.type_name)) {
      if (current_class_.IsValid() && current_class_.Index() < class_pkg_by_id_.size() &&
          !class_pkg_by_id_[current_class_.Index()].empty()) {
        if (const auto ptit = elab_.package_typedefs.find(class_pkg_by_id_[current_class_.Index()]);
            ptit != elab_.package_typedefs.end()) {
          if (const auto tit = ptit->second.find(dt.type_name); tit != ptit->second.end()) {
            return tit->second;
          }
        }
      }
      for (const auto& [pname, ptds] : elab_.package_typedefs) {
        (void)pname;
        if (const auto tit = ptds.find(dt.type_name); tit != ptds.end()) {
          return tit->second;
        }
      }
    }
  }
  lang::ResolvedType rt;
  rt.kind = dt.kind;
  rt.is_signed = dt.is_signed;
  rt.type_name = dt.type_name;
  rt.modport_name = dt.modport_name;
  if (dt.kind == lang::BaseTypeKind::kNamed && !dt.class_param_args.empty()) {
    rt.type_name = ResolveClassSpecMangledName(dt.type_name, dt.class_param_args, sidx);
  } else if (dt.kind == lang::BaseTypeKind::kVirtualInterface && !dt.class_param_args.empty()) {
    rt.type_name = FormatVirtualInterfaceTypeQuick(dt, sidx);
  }
  switch (dt.kind) {
    case lang::BaseTypeKind::kInt:
      rt.width = 32;
      rt.is_signed = !dt.explicit_unsigned;
      rt.four_state = false;
      break;
    case lang::BaseTypeKind::kInteger:
      rt.width = 32;
      rt.is_signed = !dt.explicit_unsigned;
      rt.four_state = true;
      break;
    case lang::BaseTypeKind::kShortint:
      rt.width = 16;
      rt.is_signed = !dt.explicit_unsigned;
      rt.four_state = false;
      break;
    case lang::BaseTypeKind::kLongint:
      rt.width = 64;
      rt.is_signed = !dt.explicit_unsigned;
      rt.four_state = false;
      break;
    case lang::BaseTypeKind::kByte:
      rt.width = 8;
      rt.is_signed = !dt.explicit_unsigned;
      rt.four_state = false;
      break;
    case lang::BaseTypeKind::kTime:
      rt.width = 64;
      rt.four_state = true;
      break;
    case lang::BaseTypeKind::kBit:
      rt.width = 1;
      rt.four_state = false;
      break;
    case lang::BaseTypeKind::kReal:
      rt.width = 64;
      rt.is_signed = true;
      rt.four_state = false;
      rt.is_shortreal = dt.is_shortreal;
      break;
    case lang::BaseTypeKind::kString:
    case lang::BaseTypeKind::kEvent:
    case lang::BaseTypeKind::kChandle:
    case lang::BaseTypeKind::kVirtualInterface:
    case lang::BaseTypeKind::kNamed:
      rt.width = 64;
      rt.four_state = false;
      break;
    case lang::BaseTypeKind::kEnum: {
      rt.width = 32;
      rt.is_signed = true;
      rt.four_state = false;
      if (dt.enum_base != nullptr) {
        const lang::ResolvedType brt = ResolveAstTypeQuick(*dt.enum_base, sidx);
        rt.width = brt.width;
        rt.is_signed = brt.is_signed;
        rt.four_state = brt.four_state;
        rt.msb = brt.msb;
        rt.lsb = brt.lsb;
      }
      int64_t next_val = 0;
      for (const lang::EnumMemberDecl& m : dt.enum_members) {
        Logic4 mv = Logic4::FromI64(rt.width, next_val, rt.is_signed);
        if (m.value != nullptr) {
          if (auto cv = EvalStaticLogic(*m.value, sidx.value_or(0)); cv.has_value()) {
            mv = cv->Resize(rt.width, rt.is_signed);
            next_val = static_cast<int64_t>(mv.Resize(64, rt.is_signed).ToU64().value_or(0));
          }
        }
        rt.enum_members.emplace_back(m.name, mv);
        ++next_val;
      }
      break;
    }
    default:
      rt.width = 1;
      rt.four_state = true;
      break;
  }
  if (!dt.packed_dims.empty() && dt.packed_dims[0].msb != nullptr &&
      dt.packed_dims[0].lsb != nullptr) {
    const auto hi = EvalStaticI64(*dt.packed_dims[0].msb, sidx.value_or(0));
    const auto lo = EvalStaticI64(*dt.packed_dims[0].lsb, sidx.value_or(0));
    if (hi.has_value() && lo.has_value()) {
      rt.width = static_cast<uint32_t>(std::abs(*hi - *lo) + 1);
      rt.msb = static_cast<int32_t>(*hi);
      rt.lsb = static_cast<int32_t>(*lo);
    }
  }
  return rt;
}

Lowerer::ParsedTimeLiteral Lowerer::EvalTimeLiteral(std::string_view raw,
                                                    std::optional<size_t> sidx) const noexcept {
  // IEEE 1800-2023 §5.8: Parse `<number><unit>` (`s`, `ms`, `us`, `ns`, `ps`, `fs`, `step`),
  // scale to active scope's `timeunit`, and round to active scope's `timeprecision`.
  const ir::TimescaleInfo ts = ActiveScopeTimescale(sidx);
  std::string num_str;
  num_str.reserve(raw.size());
  bool has_dot = false;
  size_t pos = 0;
  while (pos < raw.size()) {
    const char c = raw[pos];
    if (c >= '0' && c <= '9') {
      num_str.push_back(c);
      ++pos;
    } else if (c == '.') {
      has_dot = true;
      num_str.push_back(c);
      ++pos;
    } else if (c == '_') {
      ++pos;
    } else {
      break;
    }
  }
  const std::string_view unit = raw.substr(pos);
  const uint64_t ticks_per_unit = ts.TicksPerUnit();
  if (unit == "step") {
    const uint64_t global_ticks_per_unit = ts.GlobalTicksPerUnit(design_.timescale.precision_exp);
    return ParsedTimeLiteral{
        .int_units = (global_ticks_per_unit <= 1u) ? 1u : 0u,
        .real_units = 1.0 / static_cast<double>(global_ticks_per_unit),
        .is_real = (global_ticks_per_unit > 1u),
        .is_step = true,
    };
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
  const int32_t exp_diff = lit_exp - ts.unit_exp;
  // Exact integer fast path when the literal has no decimal point and unit >= module timeunit.
  if (!has_dot && exp_diff >= 0 && !num_str.empty()) {
    uint64_t v = std::strtoull(num_str.c_str(), nullptr, 10);
    bool overflow = false;
    for (int32_t i = 0; i < exp_diff; ++i) {
      if (v > std::numeric_limits<uint64_t>::max() / 10u) {
        overflow = true;
        break;
      }
      v *= 10u;
    }
    if (!overflow) {
      return ParsedTimeLiteral{
          .int_units = v,
          .real_units = static_cast<double>(v),
          .is_real = false,
          .is_step = false,
      };
    }
  }
  double val = 0.0;
  if (!num_str.empty()) {
    val = std::strtod(num_str.c_str(), nullptr);
  }
  double scaled_units = val;
  if (exp_diff > 0) {
    for (int32_t i = 0; i < exp_diff; ++i) {
      scaled_units *= 10.0;
    }
  } else if (exp_diff < 0) {
    for (int32_t i = 0; i < -exp_diff; ++i) {
      scaled_units *= 0.1;
    }
  }
  if (scaled_units <= 0.0 || !std::isfinite(scaled_units)) {
    return ParsedTimeLiteral{};
  }
  // Round to design precision (`10^{precision_exp}` s).
  const double raw_ticks = scaled_units * static_cast<double>(ticks_per_unit);
  const auto rounded_ticks = static_cast<uint64_t>(std::llround(raw_ticks));
  if (ticks_per_unit <= 1u || (rounded_ticks % ticks_per_unit) == 0u) {
    const uint64_t int_u = rounded_ticks / ticks_per_unit;
    return ParsedTimeLiteral{
        .int_units = int_u,
        .real_units = static_cast<double>(int_u),
        .is_real = false,
        .is_step = false,
    };
  }
  const double quantized_units =
      static_cast<double>(rounded_ticks) / static_cast<double>(ticks_per_unit);
  return ParsedTimeLiteral{
      .int_units = static_cast<uint64_t>(std::llround(quantized_units)),
      .real_units = quantized_units,
      .is_real = true,
      .is_step = false,
  };
}

uint64_t Lowerer::EvalTimeLiteralTicks(std::string_view raw,
                                       std::optional<size_t> sidx) const noexcept {
  const ParsedTimeLiteral tl = EvalTimeLiteral(raw, sidx);
  return tl.int_units;
}

Result<Logic4> Lowerer::EvalStaticLogic(const lang::Expr& e, size_t sidx) const {
  if (const auto* il = std::get_if<lang::IntLiteralExpr>(&e.node); il != nullptr) {
    if (auto parsed = Logic4::ParseSvLiteral(il->raw); parsed.has_value()) {
      return *parsed;
    }
  }
  if (const auto* tl = std::get_if<lang::TimeLiteralExpr>(&e.node); tl != nullptr) {
    return Logic4::FromU64(64u, EvalTimeLiteralTicks(tl->raw, sidx), false);
  }
  if (const auto* id = std::get_if<lang::IdentExpr>(&e.node); id != nullptr) {
    if (current_class_.IsValid() && current_class_.Index() < class_param_envs_.size()) {
      const auto& vparams = class_param_envs_[current_class_.Index()].val_params;
      if (const auto vpit = vparams.find(id->name); vpit != vparams.end()) {
        return vpit->second;
      }
    }
    if (id->package_scope.empty() && current_class_.IsValid() &&
        current_class_.Index() < class_owner_inst_by_id_.size()) {
      if (const lang::ElaboratedInstance* owner = class_owner_inst_by_id_[current_class_.Index()];
          owner != nullptr) {
        if (const auto pit = owner->params.find(id->name); pit != owner->params.end()) {
          if (const auto* lv = std::get_if<Logic4>(&pit->second)) {
            return *lv;
          }
        }
        if (const auto eit = owner->enum_constants.find(id->name);
            eit != owner->enum_constants.end()) {
          return eit->second;
        }
      }
    }
    auto lookup_pkg = [&](const std::string& pname) -> std::optional<Logic4> {
      if (pname.empty()) {
        return std::nullopt;
      }
      if (const auto pit = elab_.package_params.find(pname); pit != elab_.package_params.end()) {
        if (const auto vit = pit->second.find(id->name); vit != pit->second.end()) {
          if (const auto* lv = std::get_if<Logic4>(&vit->second)) {
            return *lv;
          }
        }
      }
      if (const auto eit = elab_.package_enums.find(pname); eit != elab_.package_enums.end()) {
        if (const auto vit = eit->second.find(id->name); vit != eit->second.end()) {
          return vit->second;
        }
      }
      return std::nullopt;
    };
    if (auto pv = lookup_pkg(id->package_scope); pv.has_value()) {
      return *pv;
    }
    if (auto pv = lookup_pkg(current_pkg_ctx_); pv.has_value()) {
      return *pv;
    }
    if (id->package_scope.empty() && current_class_.IsValid() &&
        current_class_.Index() < class_ast_by_id_.size() &&
        class_ast_by_id_[current_class_.Index()] != nullptr) {
      for (const lang::ImportDecl& imp : class_ast_by_id_[current_class_.Index()]->imports) {
        if (imp.symbol_name != "*" && imp.symbol_name != id->name) {
          continue;
        }
        if (auto pv = lookup_pkg(imp.package_name); pv.has_value()) {
          return *pv;
        }
      }
    }
  }
  if (const auto* id = std::get_if<lang::IdentExpr>(&e.node);
      id != nullptr && sidx < scopes_.size()) {
    if (const lang::ConstValue* pv = LookupScopeParam(sidx, id->name); pv != nullptr) {
      if (const auto* lv = std::get_if<Logic4>(pv)) {
        return *lv;
      }
    }
    const auto& enums = scopes_[sidx].elab->enum_constants;
    if (const auto eit = enums.find(id->name); eit != enums.end()) {
      return eit->second;
    }
  }
  if (const auto* u = std::get_if<lang::UnaryExpr>(&e.node); u != nullptr) {
    SVPP_ASSIGN_OR_RETURN(const int64_t v, EvalStaticI64(*u->operand, sidx));
    if (u->op == lang::UnaryOp::kMinus)
      return Logic4::FromI64(32, -v, true);
    if (u->op == lang::UnaryOp::kPlus)
      return Logic4::FromI64(32, v, true);
  }
  if (const auto* b = std::get_if<lang::BinaryExpr>(&e.node); b != nullptr) {
    SVPP_ASSIGN_OR_RETURN(const int64_t l, EvalStaticI64(*b->lhs, sidx));
    SVPP_ASSIGN_OR_RETURN(const int64_t r, EvalStaticI64(*b->rhs, sidx));
    if (b->op == lang::BinaryOp::kAdd)
      return Logic4::FromI64(32, l + r, true);
    if (b->op == lang::BinaryOp::kSub)
      return Logic4::FromI64(32, l - r, true);
    if (b->op == lang::BinaryOp::kMul)
      return Logic4::FromI64(32, l * r, true);
    if (b->op == lang::BinaryOp::kDiv && r != 0)
      return Logic4::FromI64(32, l / r, true);
  }
  return EvalStaticLogicRealIp(e, sidx);
}

Result<int64_t> Lowerer::EvalStaticI64(const lang::Expr& e, size_t sidx) const {
  SVPP_ASSIGN_OR_RETURN(Logic4 lv, EvalStaticLogic(e, sidx));
  const auto u = lv.Resize(64, lv.IsSigned()).ToU64();
  if (!u.has_value()) {
    return std::unexpected(Error::Make(ErrorCode::kElaboration, "constant has X/Z", e.loc));
  }
  return static_cast<int64_t>(*u);
}

uint32_t Lowerer::InferAstExprWidth(const lang::Expr& e, size_t sidx,
                                    const LocalFrameBuilder* fb) const {
  if (const auto* id = std::get_if<lang::IdentExpr>(&e.node); id != nullptr) {
    if (sidx < scopes_.size()) {
      if (const auto sig = LookupScopeSignal(sidx, id->name); sig.has_value()) {
        return design_.signals[sig->Index()].width;
      }
      if (const auto ait = scopes_[sidx].inout_aliases.find(id->name);
          ait != scopes_[sidx].inout_aliases.end()) {
        uint32_t w = 0;
        for (const InoutSlice& sl : ait->second)
          w += sl.width;
        return w;
      }
    }
    if (fb != nullptr) {
      if (const auto lit = fb->slot_by_name.find(id->name); lit != fb->slot_by_name.end()) {
        return (*fb->slots)[lit->second].width;
      }
    }
  }
  if (const auto* sl = std::get_if<lang::SliceExpr>(&e.node); sl != nullptr) {
    const auto a = EvalStaticI64(*sl->lhs, sidx);
    const auto b = EvalStaticI64(*sl->rhs, sidx);
    if (a.has_value() && b.has_value()) {
      if (sl->kind == lang::SliceKind::kConstRange) {
        return static_cast<uint32_t>(std::abs(*a - *b) + 1);
      }
      return static_cast<uint32_t>(std::max<int64_t>(1, *b));
    }
  }
  if (const auto* ix = std::get_if<lang::IndexExpr>(&e.node); ix != nullptr) {
    const uint32_t ew = LookupPackedElemWidth(*ix->base, sidx, fb);
    return ew > 0u ? ew : 1u;
  }
  return 1;
}

std::optional<SignalId> Lowerer::LookupScopeSignal(size_t sidx, const std::string& name) const {
  if (sidx >= scopes_.size()) {
    return std::nullopt;
  }
  const ScopeContext& ctx = scopes_[sidx];
  if (active_gen_ctx_ != nullptr && !active_gen_ctx_->prefix.empty()) {
    std::string_view pfx = active_gen_ctx_->prefix;
    while (!pfx.empty()) {
      std::string qualified;
      qualified.reserve(pfx.size() + 1 + name.size());
      qualified.append(pfx);
      qualified.push_back('.');
      qualified.append(name);
      if (const auto sit = ctx.signals.find(qualified); sit != ctx.signals.end()) {
        return sit->second;
      }
      const size_t dot = pfx.rfind('.');
      if (dot == std::string_view::npos) {
        break;
      }
      pfx = pfx.substr(0, dot);
    }
  }
  if (const auto sit = ctx.signals.find(name); sit != ctx.signals.end()) {
    return sit->second;
  }
  return std::nullopt;
}

std::optional<ArrayId> Lowerer::LookupScopeArray(size_t sidx, const std::string& name) const {
  if (sidx >= scopes_.size()) {
    return std::nullopt;
  }
  const ScopeContext& ctx = scopes_[sidx];
  if (active_gen_ctx_ != nullptr && !active_gen_ctx_->prefix.empty()) {
    std::string_view pfx = active_gen_ctx_->prefix;
    while (!pfx.empty()) {
      std::string qualified;
      qualified.reserve(pfx.size() + 1 + name.size());
      qualified.append(pfx);
      qualified.push_back('.');
      qualified.append(name);
      if (const auto ait = ctx.arrays.find(qualified); ait != ctx.arrays.end()) {
        return ait->second;
      }
      const size_t dot = pfx.rfind('.');
      if (dot == std::string_view::npos) {
        break;
      }
      pfx = pfx.substr(0, dot);
    }
  }
  if (const auto ait = ctx.arrays.find(name); ait != ctx.arrays.end()) {
    return ait->second;
  }
  return std::nullopt;
}

const lang::ConstValue* Lowerer::LookupScopeParam(size_t sidx, const std::string& name) const {
  if (active_gen_ctx_ != nullptr) {
    if (const auto pit = active_gen_ctx_->params.find(name); pit != active_gen_ctx_->params.end()) {
      return &pit->second;
    }
  }
  if (sidx < scopes_.size()) {
    const auto& params = scopes_[sidx].elab->params;
    if (const auto pit = params.find(name); pit != params.end()) {
      return &pit->second;
    }
  }
  return nullptr;
}

// §6.10. Collect declarations before lowering drivers and binding inout ports.
// Do not infer declarations from ordinary expressions, hierarchical references,
// procedural assignments or abbreviated port connections (§23.3.2.3).
void Lowerer::AllocateImplicitNets(size_t index, const lang::ElaboratedInstance& inst,
                                   lang::NetKind kind) {
  const auto& scope = scopes_[index];
  std::unordered_set<std::string> child_names;
  for (const auto& child : inst.children) {
    child_names.insert(child.inst_name.substr(0, child.inst_name.find_first_of(".[")));
  }
  const auto collect = [&](auto& self, const lang::Expr* expr) -> void {
    if (expr == nullptr)
      return;
    if (const auto* cat = std::get_if<lang::ConcatExpr>(&expr->node)) {
      for (const auto& part : cat->elements)
        self(self, part.get());
      return;
    }
    if (const auto* op = std::get_if<lang::BinaryExpr>(&expr->node)) {
      self(self, op->lhs.get());
      self(self, op->rhs.get());
      return;
    }
    if (const auto* op = std::get_if<lang::UnaryExpr>(&expr->node)) {
      self(self, op->operand.get());
      return;
    }
    if (const auto* op = std::get_if<lang::TernaryExpr>(&expr->node)) {
      self(self, op->cond.get());
      self(self, op->then_expr.get());
      self(self, op->else_expr.get());
      return;
    }
    const auto* id = std::get_if<lang::IdentExpr>(&expr->node);
    if (!id || !id->scope_chain.empty() || !id->package_scope.empty())
      return;
    const auto& name = id->name;
    if (name.empty() || name.front() == '$' || LookupScopeSignal(index, name) ||
        LookupScopeArray(index, name) || LookupScopeParam(index, name) ||
        scope.inout_aliases.contains(name) || inst.array_params.contains(name) ||
        inst.aggregate_params.contains(name) || inst.enum_constants.contains(name) ||
        elab_.unit_enums.contains(name) || child_names.contains(name) ||
        TryLowerPackageConstIdent(*id, index, {}, expr->loc))
      return;
    if (kind == lang::NetKind::kNone) {
      RecordLowerError(Error::Make(ErrorCode::kElaboration,
                                   fmt::format("implicit net '{}' is not allowed when "
                                               "`default_nettype is 'none' (IEEE 1800-2023 §22.8)",
                                               name),
                                   expr->loc),
                       DiagnosticCode::kElabDefaultNettypeNone);
      // Keep a recovery symbol to avoid cascading unknown identifier errors.
    }
    std::string qualified = name;
    if (active_gen_ctx_ && !active_gen_ctx_->prefix.empty()) {
      qualified = active_gen_ctx_->prefix + "." + name;
    }
    lang::ElaboratedSignal net;
    net.name = std::move(qualified);
    net.type.net_kind = kind == lang::NetKind::kNone ? lang::NetKind::kWire : kind;
    net.loc = expr->loc;
    AllocateSignalOrArray(index, net, false);
  };
  for (size_t i = 0; i < inst.assigns.size(); ++i) {
    const ScopedGenCtx guard(
        active_gen_ctx_, i < inst.assign_gen_ctxs.size() ? inst.assign_gen_ctxs[i].get() : nullptr);
    collect(collect, inst.assigns[i]->lhs.get());
  }
  for (const auto& child : inst.children) {
    if (child.inst_ast == nullptr)
      continue;
    const ScopedGenCtx guard(active_gen_ctx_, child.gen_ctx.get());
    for (const auto& conn : child.inst_ast->port_conns) {
      if (!conn.is_wildcard && !conn.is_unconnected)
        collect(collect, conn.expr.get());
    }
  }
  for (size_t i = 0; i < inst.gates.size(); ++i) {
    const ScopedGenCtx guard(active_gen_ctx_,
                             i < inst.gate_gen_ctxs.size() ? inst.gate_gen_ctxs[i].get() : nullptr);
    for (const auto& term : inst.gates[i]->terminals)
      collect(collect, term.get());
  }
  for (const auto* alias : inst.aliases) {
    for (const auto& net : alias->nets)
      collect(collect, net.get());
  }
}

}  // namespace svpp::frontend::detail
