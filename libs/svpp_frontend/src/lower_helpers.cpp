/**
 * @file lower_helpers.cpp
 * @brief Subprogram/callee lookup, diagnostic suggestion builders, scope symbol lookup, and
 * implicit net allocation.
 */
/// @file lower_helpers.cpp
/// @brief Shared AST formatting, subprogram/type/symbol resolution, static
///        constant evaluation, timescale literal parsing, and implicit net helpers.

#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <unordered_set>

#include "lower_internal.hpp"
#include "sv/sema/type_format.hpp"

namespace svpp::frontend::detail {

Result<lang::Expr> CloneWithoutLocalPrefix(const lang::Expr& expr);
std::pair<uint32_t, bool> InferCapturedIrExprWS(const ir::IrExpr& e, const ir::SimDesign& design,
                                                const LocalFrameBuilder* fb, ClassId cur_cls,
                                                uint32_t fallback_w);

bool ExprContainsLocalPrefix(const lang::Expr& expr) noexcept {
  auto rec = [](auto& self, const lang::Expr* p) noexcept -> bool {
    if (p == nullptr) {
      return false;
    }
    return std::visit(
        [&](const auto& n) noexcept -> bool {
          using T = std::decay_t<decltype(n)>;
          if constexpr (std::is_same_v<T, lang::IdentExpr>) {
            return n.package_scope == "local";
          } else if constexpr (std::is_same_v<T, lang::MemberExpr>) {
            return self(self, n.base.get());
          } else if constexpr (std::is_same_v<T, lang::IndexExpr>) {
            return self(self, n.base.get()) || self(self, n.index.get());
          } else if constexpr (std::is_same_v<T, lang::SliceExpr>) {
            return self(self, n.base.get()) || self(self, n.lhs.get()) || self(self, n.rhs.get());
          } else if constexpr (std::is_same_v<T, lang::UnaryExpr>) {
            return self(self, n.operand.get());
          } else if constexpr (std::is_same_v<T, lang::BinaryExpr>) {
            return self(self, n.lhs.get()) || self(self, n.rhs.get());
          } else if constexpr (std::is_same_v<T, lang::TernaryExpr>) {
            return self(self, n.cond.get()) || self(self, n.then_expr.get()) ||
                   self(self, n.else_expr.get());
          } else if constexpr (std::is_same_v<T, lang::ConcatExpr>) {
            for (const auto& el : n.elements) {
              if (self(self, el.get())) {
                return true;
              }
            }
            return false;
          } else if constexpr (std::is_same_v<T, lang::ReplicateExpr>) {
            if (self(self, n.count.get())) {
              return true;
            }
            for (const auto& el : n.elements) {
              if (self(self, el.get())) {
                return true;
              }
            }
            return false;
          } else if constexpr (std::is_same_v<T, lang::CastExpr>) {
            return self(self, n.operand.get()) || self(self, n.width_expr.get());
          } else if constexpr (std::is_same_v<T, lang::CallExpr>) {
            if (self(self, n.callee.get()) || self(self, n.array_with_expr.get())) {
              return true;
            }
            for (const auto& a : n.args) {
              if (self(self, a.get())) {
                return true;
              }
            }
            return false;
          } else if constexpr (std::is_same_v<T, lang::InsideExpr>) {
            if (self(self, n.value.get())) {
              return true;
            }
            for (const auto& r : n.ranges) {
              if (self(self, r.low.get()) || self(self, r.high.get())) {
                return true;
              }
            }
            return false;
          } else {
            return false;
          }
        },
        p->node);
  };
  return rec(rec, &expr);
}

Result<ir::ConstraintExprPtr> Lowerer::CaptureOuterConstraintExpr(
    const lang::Expr& cap_expr, const std::string& hint_name, std::optional<size_t> sidx,
    LocalFrameBuilder* fb, const std::string& pkg_ctx,
    std::vector<std::pair<std::string, ir::IrExprPtr>>& captures, SourceLoc loc) {
  std::optional<lang::Expr> stripped;
  if (ExprContainsLocalPrefix(cap_expr)) {
    SVPP_ASSIGN_OR_RETURN(stripped, CloneWithoutLocalPrefix(cap_expr));
  }
  const lang::Expr& eff_expr = stripped.has_value() ? *stripped : cap_expr;
  SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr lowered_outer,
                        LowerExpr(eff_expr, sidx, fb, nullptr, pkg_ctx));
  if (const auto* ce = std::get_if<ir::ConstExpr>(&lowered_outer->node); ce != nullptr) {
    return std::make_shared<ir::ConstraintExpr>(
        ir::ConstraintExpr{.node = ir::CConstExpr{.value = ce->value}, .loc = loc});
  }
  const size_t eval_sidx = sidx.value_or(scopes_.size());
  const uint32_t fw = InferAstExprWidth(eff_expr, eval_sidx, fb);
  const auto [w, is_s] = InferCapturedIrExprWS(*lowered_outer, design_, fb, current_class_, fw);
  const std::string cap_key =
      fmt::format("__cap_{}_{}", captures.size(), hint_name.empty() ? "v" : hint_name);
  captures.emplace_back(cap_key, std::move(lowered_outer));
  return std::make_shared<ir::ConstraintExpr>(ir::ConstraintExpr{
      .node = ir::CVarRefExpr{.name = cap_key, .width = w, .is_signed = is_s}, .loc = loc});
}

std::optional<Result<ir::IrExprPtr>> Lowerer::TryLowerBareClassMethodIdent(
    std::string_view name, const LocalFrameBuilder* fb, SourceLoc loc) const {
  if (!current_class_.IsValid() || current_class_.Index() >= design_.classes.size()) {
    return std::nullopt;
  }
  const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
  const std::string key(name);
  bool is_static = false;
  std::optional<uint32_t> sub_id;
  if (const auto smit = cdef.static_methods.find(key); smit != cdef.static_methods.end()) {
    is_static = true;
    sub_id = smit->second;
  } else if (const auto vit = cdef.vtable.find(key); vit != cdef.vtable.end()) {
    sub_id = vit->second;
  }
  if (!sub_id.has_value() || *sub_id >= design_.subprograms.size()) {
    return std::nullopt;
  }
  const ir::SimSubprogram& sub = design_.subprograms[*sub_id];
  if (sub.is_task || sub.returns_void) {
    return std::nullopt;
  }
  const lang::SubprogramDecl* sub_decl = nullptr;
  for (const PendingSubprogram& ps : pending_subprograms_) {
    if (ps.id == *sub_id) {
      sub_decl = ps.decl;
      break;
    }
  }
  if (sub_decl != nullptr) {
    for (const lang::SubprogramArg& arg : sub_decl->args) {
      if (arg.default_value == nullptr) {
        return std::nullopt;
      }
    }
  } else if (!sub.args.empty()) {
    return std::nullopt;
  }
  if (!is_static) {
    const auto is_caller_static = [&]() -> bool {
      if (fb == nullptr) {
        return true;
      }
      if (fb->subprogram == nullptr) {
        return false;
      }
      if (fb->subprogram->is_static) {
        return true;
      }
      const std::string& sname = fb->subprogram->name;
      if (cdef.static_methods.contains(sname)) {
        return true;
      }
      const size_t sep = sname.rfind("::");
      return sep != std::string::npos && cdef.static_methods.contains(sname.substr(sep + 2u));
    };
    if (is_caller_static()) {
      return std::nullopt;
    }
  }
  if (auto acc = CheckMethodAccess(cdef, key, loc); !acc.has_value()) {
    return Result<ir::IrExprPtr>(std::unexpected(std::move(acc).error()));
  }
  if (is_static) {
    return Result<ir::IrExprPtr>(std::make_unique<ir::IrExpr>(
        ir::IrExpr{.node = ir::FuncCallIrExpr{.subprogram_id = *sub_id}, .loc = loc}));
  }
  return Result<ir::IrExprPtr>(std::make_unique<ir::IrExpr>(ir::IrExpr{
      .node = ir::HvlMethodCallIrExpr{.receiver = std::make_unique<ir::IrExpr>(
                                          ir::IrExpr{.node = ir::ThisIrExpr{}, .loc = loc}),
                                      .method = key},
      .loc = loc}));
}

ir::IrExprPtr Lowerer::TryLowerLocalImportIdent(const lang::IdentExpr& node,
                                                std::optional<size_t> sidx,
                                                const LocalFrameBuilder* fb,
                                                const std::string& pkg_ctx, SourceLoc loc) const {
  if (!node.package_scope.empty() || !node.scope_chain.empty()) {
    return nullptr;
  }
  ir::IrExprPtr found;
  (void)ForEachLocalImportPkg(
      node.name,
      [&](const std::string& p) {
        lang::IdentExpr q{.package_scope = lang::CompactString(p), .name = node.name};
        found = TryLowerPackageConstIdent(q, sidx, pkg_ctx, loc);
        return found != nullptr;
      },
      fb);
  return found;
}

std::optional<uint32_t> Lowerer::TryResolveLocalImportSubprogram(
    std::string_view name, const LocalFrameBuilder* fb) const {
  std::optional<uint32_t> found;
  const std::string key(name);
  (void)ForEachLocalImportPkg(
      name,
      [&](const std::string& p) {
        if (const auto pit = pkg_subprograms_.find(p); pit != pkg_subprograms_.end()) {
          if (const auto fit = pit->second.find(key); fit != pit->second.end()) {
            found = fit->second;
            return true;
          }
        }
        return false;
      },
      fb);
  return found;
}

std::optional<SignalId> Lowerer::LookupLocalImportHvlSignal(std::string_view name,
                                                            const LocalFrameBuilder* fb) const {
  std::optional<SignalId> found;
  const std::string key(name);
  (void)ForEachLocalImportPkg(
      name,
      [&](const std::string& p) {
        if (const auto pit = pkg_signals_.find(p); pit != pkg_signals_.end()) {
          if (const auto sit = pit->second.find(key); sit != pit->second.end()) {
            const ir::HvlKind hk = design_.signals[sit->second.Index()].hvl_kind;
            if (hk == ir::HvlKind::kQueue || hk == ir::HvlKind::kDynArray ||
                hk == ir::HvlKind::kAssocArray || hk == ir::HvlKind::kString) {
              found = sit->second;
              return true;
            }
          }
        }
        return false;
      },
      fb);
  return found;
}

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
  std::optional<uint32_t> local_imp_sub;
  if (ForEachLocalImportPkg(name, [&](const std::string& pname) {
        if (const auto pit = pkg_subprograms_.find(pname); pit != pkg_subprograms_.end()) {
          if (const auto fit = pit->second.find(name); fit != pit->second.end()) {
            local_imp_sub = fit->second;
            return true;
          }
        }
        return false;
      })) {
    return local_imp_sub;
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
      for (const auto& [k, _] : sc.elab->Params()) {
        cands.push_back(k);
      }
      for (const auto& [k, _] : sc.elab->EnumConstants()) {
        cands.push_back(k);
      }
      if (const lang::UnitScopeTables* us = sc.elab->UnitScope(); us != nullptr) {
        for (const auto& [k, _] : us->params) {
          cands.push_back(k);
        }
        for (const auto& [k, _] : us->enum_constants) {
          cands.push_back(k);
        }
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
    return scopes_[sidx].elab->FindParam(name);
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
        scope.inout_aliases.contains(name) || inst.FindArrayParam(name) != nullptr ||
        inst.FindAggregateParam(name) != nullptr || inst.FindEnumConstant(name) != nullptr ||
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
  const auto& assigns = inst.Assigns();
  const auto& assign_gen_ctxs = inst.AssignGenCtxs();
  for (size_t i = 0; i < assigns.size(); ++i) {
    const ScopedGenCtx guard(active_gen_ctx_,
                             i < assign_gen_ctxs.size() ? assign_gen_ctxs[i].get() : nullptr);
    collect(collect, assigns[i]->lhs.get());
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
  const auto& gates = inst.Gates();
  const auto& gate_gen_ctxs = inst.GateGenCtxs();
  for (size_t i = 0; i < gates.size(); ++i) {
    const ScopedGenCtx guard(active_gen_ctx_,
                             i < gate_gen_ctxs.size() ? gate_gen_ctxs[i].get() : nullptr);
    for (const auto& term : gates[i]->terminals)
      collect(collect, term.get());
  }
  const auto& aliases = inst.Aliases();
  const auto& alias_gen_ctxs = inst.AliasGenCtxs();
  for (size_t i = 0; i < aliases.size(); ++i) {
    const ScopedGenCtx guard(active_gen_ctx_,
                             i < alias_gen_ctxs.size() ? alias_gen_ctxs[i].get() : nullptr);
    for (const auto& net : aliases[i]->nets)
      collect(collect, net.get());
  }
}

}  // namespace svpp::frontend::detail
