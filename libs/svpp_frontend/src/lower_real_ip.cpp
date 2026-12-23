/**
 * @file lower_real_ip.cpp
 * @brief 2D packed/array-parameter indexing, package/`$unit` globals, HVL argument lowering, and
 * real-IP compatibility helpers.
 */
#include <fmt/format.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

std::array<uint32_t, 5> LocationKey(SourceLoc loc) {
  return {loc.file, loc.line, loc.column, loc.expansion_file, loc.expansion_line};
}

uint32_t Clog2U64(uint64_t v) noexcept {
  if (v <= 1u) {
    return 0u;
  }
  uint64_t x = v - 1u;
  uint32_t bits = 0;
  while (x > 0u) {
    x >>= 1u;
    ++bits;
  }
  return bits;
}

bool IsShadowedInFrame(const LocalFrameBuilder* fb, const lang::IdentExpr& id) noexcept {
  return fb != nullptr && id.scope_chain.empty() && id.package_scope.empty() &&
         (fb->slot_by_name.contains(id.name) || fb->static_signals.contains(id.name) ||
          fb->static_arrays.contains(id.name));
}

}  // namespace

const std::vector<lang::ConstValue>* Lowerer::LookupScopeArrayParam(size_t sidx,
                                                                    const std::string& name) const {
  if (active_gen_ctx_ != nullptr) {
    if (const auto it = active_gen_ctx_->array_params.find(name);
        it != active_gen_ctx_->array_params.end()) {
      return &it->second;
    }
  }
  if (sidx < scopes_.size() && scopes_[sidx].elab != nullptr) {
    return scopes_[sidx].elab->FindArrayParam(name);
  }
  return nullptr;
}

uint32_t Lowerer::LookupPackedElemWidth(const lang::Expr& base, std::optional<size_t> sidx,
                                        const LocalFrameBuilder* fb) const {
  const uint32_t ew = ResolveOuterPackedDim(base, sidx, fb, current_pkg_ctx_).elem_width;
  return ew > 1u ? ew : 0u;
}

ir::IrExprPtr Lowerer::MakeConstI64(int64_t v, SourceLoc loc) {
  return std::make_unique<ir::IrExpr>(ir::IrExpr{
      .node = ir::ConstExpr{.value = Logic4::FromI64(64, v, true)},
      .loc = loc,
  });
}

ir::IrExprPtr Lowerer::BuildPackedBitLsbExpr(ir::IrExprPtr base_idx, const OuterPackedDim& dim,
                                             int64_t elem_off, SourceLoc loc) const {
  // Widen index to 64-bit signed (preserving unsigned zero-extension and signed sign-extension)
  // so ascending/offset subtraction never wraps through unsigned 32-bit arithmetic.
  ir::IrExprPtr phys = std::make_unique<ir::IrExpr>(ir::IrExpr{
      .node = ir::CastIrExpr{.target_width = 64u,
                             .target_signed = true,
                             .self_determined_operand = true,
                             .operand = std::move(base_idx)},
      .loc = loc,
  });
  if (dim.dim_descending) {
    const int64_t net_off = elem_off - static_cast<int64_t>(dim.dim_lsb);
    if (net_off != 0) {
      phys = std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kAdd,
                                   .lhs = std::move(phys),
                                   .rhs = MakeConstI64(net_off, loc)},
          .loc = loc,
      });
    }
  } else {
    const int64_t anchor = static_cast<int64_t>(dim.dim_lsb) - elem_off;
    phys = std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kSub,
                                 .lhs = MakeConstI64(anchor, loc),
                                 .rhs = std::move(phys)},
        .loc = loc,
    });
  }
  if (dim.elem_width > 1u) {
    phys = std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kMul,
                                 .lhs = std::move(phys),
                                 .rhs = MakeConstI64(static_cast<int64_t>(dim.elem_width), loc)},
        .loc = loc,
    });
  }
  return phys;
}

ir::IrExprPtr Lowerer::TryLowerPackageConstIdent(const lang::IdentExpr& node,
                                                 std::optional<size_t> sidx,
                                                 const std::string& pkg_ctx, SourceLoc loc) const {
  auto lookup_const_value = [&](const lang::ConstValue& cv) -> ir::IrExprPtr {
    if (const auto* lv = std::get_if<Logic4>(&cv); lv != nullptr) {
      return std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::ConstExpr{.value = *lv}, .loc = loc});
    }
    if (const auto* sv = std::get_if<std::string>(&cv); sv != nullptr) {
      return std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::StringConstExpr{.value = *sv}, .loc = loc});
    }
    if (const auto* rv = std::get_if<double>(&cv); rv != nullptr) {
      return std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::ConstExpr{.value = Logic4::FromU64(64, std::bit_cast<uint64_t>(*rv), false),
                                .is_real = true},
          .loc = loc});
    }
    return nullptr;
  };
  auto lookup_in_pkg = [&](const std::string& pname) -> ir::IrExprPtr {
    if (pname == "$unit") {
      if (const auto upit = unit_params_.find(node.name); upit != unit_params_.end()) {
        if (auto e = lookup_const_value(upit->second); e != nullptr) {
          return e;
        }
      }
      if (const auto ueit = elab_.unit_enums.find(node.name); ueit != elab_.unit_enums.end()) {
        return std::make_unique<ir::IrExpr>(
            ir::IrExpr{.node = ir::ConstExpr{.value = ueit->second}, .loc = loc});
      }
    }
    if (const auto pit = elab_.package_params.find(pname); pit != elab_.package_params.end()) {
      if (const auto it = pit->second.find(node.name); it != pit->second.end()) {
        if (auto e = lookup_const_value(it->second); e != nullptr) {
          return e;
        }
      }
    }
    if (const auto eit = elab_.package_enums.find(pname); eit != elab_.package_enums.end()) {
      if (const auto it = eit->second.find(node.name); it != eit->second.end()) {
        return std::make_unique<ir::IrExpr>(
            ir::IrExpr{.node = ir::ConstExpr{.value = it->second}, .loc = loc});
      }
    }
    if (const auto sit = pkg_signals_.find(pname); sit != pkg_signals_.end()) {
      if (const auto it = sit->second.find(node.name); it != sit->second.end()) {
        return std::make_unique<ir::IrExpr>(
            ir::IrExpr{.node = ir::SignalReadExpr{.signal = it->second}, .loc = loc});
      }
    }
    return nullptr;
  };
  if (!node.package_scope.empty()) {
    return lookup_in_pkg(node.package_scope);
  }
  if (!pkg_ctx.empty()) {
    if (auto found = lookup_in_pkg(pkg_ctx); found != nullptr) {
      return found;
    }
    if (const auto pit = elab_.packages.find(pkg_ctx);
        pit != elab_.packages.end() && pit->second != nullptr) {
      for (const lang::ModuleItem& item : pit->second->items) {
        if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node);
            imp != nullptr && (imp->symbol_name == "*" || imp->symbol_name == node.name)) {
          if (auto found = lookup_in_pkg(imp->package_name); found != nullptr) {
            return found;
          }
        }
      }
    }
  }
  if (sidx.has_value() && *sidx < scopes_.size() && scopes_[*sidx].elab != nullptr &&
      scopes_[*sidx].elab->decl != nullptr) {
    for (const lang::ModuleItem& item : scopes_[*sidx].elab->decl->items) {
      if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node);
          imp != nullptr && (imp->symbol_name == "*" || imp->symbol_name == node.name)) {
        if (auto found = lookup_in_pkg(imp->package_name); found != nullptr) {
          return found;
        }
      }
    }
  }
  // A declaration in $unit precedes wildcard imports from the same scope.
  if (pkg_ctx.empty()) {
    if (const auto upit = unit_params_.find(node.name); upit != unit_params_.end()) {
      if (auto e = lookup_const_value(upit->second); e != nullptr) {
        return e;
      }
    }
    if (const auto ueit = elab_.unit_enums.find(node.name); ueit != elab_.unit_enums.end()) {
      return std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::ConstExpr{.value = ueit->second}, .loc = loc});
    }
    if (const auto sid = LookupUnitVariable(node, loc); sid.has_value()) {
      return std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::SignalReadExpr{.signal = *sid}, .loc = loc});
    }
  }
  for (const lang::ImportDecl& imp : elab_.unit_imports) {
    if (imp.symbol_name == "*" || imp.symbol_name == node.name) {
      if (auto found = lookup_in_pkg(imp.package_name); found != nullptr) {
        return found;
      }
    }
  }
  return nullptr;
}

// IEEE 1800-2023 §3.12.1, §26.2. Only an unqualified name outside a package may
// fall back to $unit, after locals, class members and enclosing scopes.
std::optional<SignalId> Lowerer::LookupUnitVariable(const lang::IdentExpr& id,
                                                    SourceLoc use) const {
  if (!id.package_scope.empty() || !id.scope_chain.empty() || !current_pkg_ctx_.empty() ||
      (current_class_.IsValid() && current_class_.Index() < class_pkg_by_id_.size() &&
       !class_pkg_by_id_[current_class_.Index()].empty())) {
    return std::nullopt;
  }
  const auto unit = pkg_signals_.find("$unit");
  if (unit == pkg_signals_.end()) {
    return std::nullopt;
  }
  const auto it = unit->second.find(id.name);
  if (it == unit->second.end()) {
    return std::nullopt;
  }
  if (early_unit_uses_.contains(LocationKey(use))) {
    return std::nullopt;
  }
  return it->second;
}

void Lowerer::RegisterGlobalVars(std::span<const lang::ModuleItem> unit_items,
                                 std::span<const lang::Token> tokens) {
  const ScopeId root_scope = design_.scopes.empty() ? ScopeId::Invalid() : design_.scopes[0].id;
  auto register_vars = [&](const std::string& pname, std::span<const lang::ModuleItem> items) {
    const bool is_unit = pname == "$unit";
    auto& pmap = pkg_signals_[pname];
    for (const lang::ModuleItem& item : items) {
      const auto* vd = std::get_if<lang::VarDecl>(&item.node);
      if (vd == nullptr) {
        continue;
      }
      if (pmap.contains(vd->name)) {
        if (is_unit) {
          RecordLowerError(Error::Make(
              ErrorCode::kElaboration,
              fmt::format("duplicate compilation-unit variable '{}'", vd->name), vd->loc));
        }
        continue;
      }
      const lang::ResolvedType rt = ResolveAstTypeQuick(vd->type, std::nullopt);
      ir::HvlKind hk = ir::HvlKind::kNone;
      ClassId cid = ClassId::Invalid();
      if (rt.kind == lang::BaseTypeKind::kString) {
        hk = ir::HvlKind::kString;
      } else if (rt.kind == lang::BaseTypeKind::kNamed) {
        if (const auto cit = design_.class_by_name.find(rt.type_name);
            cit != design_.class_by_name.end()) {
          hk = ir::HvlKind::kClassObject;
          cid = cit->second;
        }
      }
      bool key_is_str = false;
      ClassId key_cid = ClassId::Invalid();
      std::optional<uint32_t> key_eid;
      if (!vd->unpacked_dims.empty()) {
        const lang::RangeDim& ud = vd->unpacked_dims[0];
        if (ud.kind == lang::RangeDim::Kind::kQueue) {
          hk = ir::HvlKind::kQueue;
        } else if (ud.kind == lang::RangeDim::Kind::kDynamic) {
          hk = ir::HvlKind::kDynArray;
        } else if (const auto aki = TryResolveAssocKeyDim(ud); aki.has_value()) {
          hk = ir::HvlKind::kAssocArray;
          key_is_str = aki->is_string;
          key_cid = aki->key_class_id;
          key_eid = aki->key_enum_id;
        }
        if (is_unit && (vd->unpacked_dims.size() != 1 ||
                        (hk != ir::HvlKind::kQueue && hk != ir::HvlKind::kDynArray &&
                         hk != ir::HvlKind::kAssocArray))) {
          RecordLowerError(
              Error::Make(
                  ErrorCode::kUnsupportedConstruct,
                  fmt::format(
                      "fixed or multidimensional compilation-unit array '{}' is unsupported",
                      vd->name),
                  vd->loc),
              DiagnosticCode::kParseUnsupportedConstruct);
          continue;
        }
      }
      const bool is_real = rt.kind == lang::BaseTypeKind::kReal;
      Logic4 init_val =
          (hk != ir::HvlKind::kNone) ? Logic4::Zero(64, false) : DefaultInitForType(rt);
      bool needs_init = vd->init != nullptr;
      if (needs_init && hk == ir::HvlKind::kNone && !is_real) {
        // Never fold a $unit initializer against the first module's parameters.
        const size_t eval_scope = is_unit ? scopes_.size() : 0;
        if (auto cv = EvalStaticLogic(*vd->init, eval_scope); cv.has_value()) {
          init_val = cv->Resize(rt.width, rt.is_signed);
          needs_init = false;
        }
      }
      const SignalId sid(static_cast<uint32_t>(design_.signals.size()));
      design_.signals.push_back(ir::SimSignal{
          .id = sid,
          .scope = root_scope,
          .name = pname + "::" + vd->name,
          .full_path = pname + "::" + vd->name,
          .width = (hk != ir::HvlKind::kNone) ? 64u : rt.width,
          .msb = rt.msb,
          .lsb = rt.lsb,
          .is_signed = rt.is_signed,
          .four_state = (hk != ir::HvlKind::kNone) ? false : rt.four_state,
          .net_kind = NetKind::kVar,
          .hvl_kind = hk,
          .class_id = cid,
          .enum_id = (hk == ir::HvlKind::kNone) ? RegisterEnumType(rt) : std::nullopt,
          .hvl_key_is_string = key_is_str,
          .hvl_key_class_id = key_cid,
          .hvl_key_enum_id = key_eid,
          .hvl_elem_is_string = (rt.kind == lang::BaseTypeKind::kString),
          .hvl_elem_is_real = is_real && hk != ir::HvlKind::kNone,
          .hvl_elem_kind =
              vd->unpacked_dims.size() == 1u && ClassifyHvlKind(rt, {}) == ir::HvlKind::kProcess
                  ? ir::HvlKind::kProcess
                  : LookupInnerElemHvlKind(vd->type, vd->unpacked_dims, std::nullopt),
          .hvl_elem_width = rt.width,
          .hvl_elem_signed = rt.is_signed,
          .queue_capacity = QueueCapacity(
              *EffectiveUnpackedDims(vd->type, &vd->unpacked_dims, std::nullopt), scopes_.size()),
          .elem_queue_capacity = InnerQueueCapacity(vd->type, vd->unpacked_dims, std::nullopt),
          .is_port = false,
          .is_inout = false,
          .init_val = std::move(init_val),
          .backing_net = NetId::Invalid(),
          .loc = vd->loc,
          .is_real = is_real && hk == ir::HvlKind::kNone,
          .is_shortreal = rt.is_shortreal,
      });
      if (vd->unpacked_dims.size() == 1u) {
        BindStaticProcessArray(design_.signals.back(), vd->unpacked_dims[0], scopes_.size());
      }
      pmap.emplace(vd->name, sid);
      if (needs_init) {
        global_inits_.push_back({.decl = vd, .signal = sid, .pkg_name = is_unit ? "" : pname});
      }
    }
  };
  for (const auto& [pname, pdecl] : elab_.packages) {
    if (pdecl != nullptr) {
      register_vars(pname, pdecl->items);
    }
  }
  for (const lang::ModuleItem& item : unit_items) {
    const auto* pd = std::get_if<lang::ParamDecl>(&item.node);
    if (pd == nullptr || pd->default_value == nullptr) {
      continue;
    }
    if (const auto* sl = std::get_if<lang::StringLiteralExpr>(&pd->default_value->node);
        sl != nullptr) {
      unit_params_.insert_or_assign(pd->name, sl->value);
    } else if (const auto* rl = std::get_if<lang::RealLiteralExpr>(&pd->default_value->node);
               rl != nullptr) {
      unit_params_.insert_or_assign(pd->name, rl->value);
    } else if (auto cv = EvalStaticLogic(*pd->default_value, scopes_.size()); cv.has_value()) {
      const lang::ResolvedType rt = ResolveAstTypeQuick(pd->type, std::nullopt);
      unit_params_.insert_or_assign(pd->name,
                                    rt.width > 0u ? cv->Resize(rt.width, rt.is_signed) : *cv);
    }
  }
  register_vars("$unit", unit_items);

  // The preprocessor has already flattened files, includes and macro expansions.
  // Record only uses preceding their declaration. Physical file IDs and macro
  // definition lines alone cannot establish compilation-unit order.
  auto pending = pkg_signals_.at("$unit");
  for (const auto& token : tokens) {
    if (pending.empty()) {
      break;
    }
    if (token.kind != lang::TokenKind::kIdent) {
      continue;
    }
    const auto it = pending.find(token.text);
    if (it == pending.end()) {
      continue;
    }
    if (token.loc == design_.signals[it->second.Index()].loc) {
      pending.erase(it);
    } else {
      early_unit_uses_.insert(LocationKey(token.loc));
    }
  }
}

std::optional<ir::IrLvalue> Lowerer::TryLowerPackageVarLval(const lang::IdentExpr& id,
                                                            std::optional<size_t> sidx,
                                                            SourceLoc loc) const {
  auto make_lval = [&](SignalId sid) -> ir::IrLvalue {
    const ir::SimSignal& s = design_.signals[sid.Index()];
    return ir::IrLvalue{
        .target = ir::SignalLval{.signal = sid, .slice = std::nullopt},
        .width = s.width,
        .is_signed = s.is_signed,
        .four_state = s.four_state,
        .is_real = s.is_real,
        .hvl_kind = s.hvl_kind,
        .class_id = s.class_id,
        .enum_id = s.enum_id,
    };
  };
  std::string target_pkg = id.package_scope;
  if (target_pkg.empty() && !current_pkg_ctx_.empty()) {
    target_pkg = current_pkg_ctx_;
  }
  if (target_pkg.empty() && current_class_.IsValid() &&
      current_class_.Index() < class_pkg_by_id_.size()) {
    target_pkg = class_pkg_by_id_[current_class_.Index()];
  }
  if (!target_pkg.empty()) {
    if (const auto pit = pkg_signals_.find(target_pkg); pit != pkg_signals_.end()) {
      if (const auto it = pit->second.find(id.name); it != pit->second.end()) {
        return make_lval(it->second);
      }
    }
    if (id.package_scope.empty()) {
      if (const auto pit = elab_.packages.find(target_pkg);
          pit != elab_.packages.end() && pit->second != nullptr) {
        for (const lang::ModuleItem& item : pit->second->items) {
          if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node);
              imp != nullptr && (imp->symbol_name == "*" || imp->symbol_name == id.name)) {
            if (const auto ipit = pkg_signals_.find(imp->package_name);
                ipit != pkg_signals_.end()) {
              if (const auto it = ipit->second.find(id.name); it != ipit->second.end()) {
                return make_lval(it->second);
              }
            }
          }
        }
      }
    }
  }
  if (sidx.has_value() && *sidx < scopes_.size() && scopes_[*sidx].elab != nullptr &&
      scopes_[*sidx].elab->decl != nullptr) {
    for (const lang::ModuleItem& item : scopes_[*sidx].elab->decl->items) {
      if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node);
          imp != nullptr && (imp->symbol_name == "*" || imp->symbol_name == id.name)) {
        if (const auto pit = pkg_signals_.find(imp->package_name); pit != pkg_signals_.end()) {
          if (const auto it = pit->second.find(id.name); it != pit->second.end()) {
            return make_lval(it->second);
          }
        }
      }
    }
  }
  if (const auto sid = LookupUnitVariable(id, loc); sid.has_value()) {
    return make_lval(*sid);
  }
  return std::nullopt;
}

Result<Logic4> Lowerer::EvalStaticLogicRealIp(const lang::Expr& e, size_t sidx,
                                              const LocalFrameBuilder* fb) const {
  if (const auto* cast = std::get_if<lang::CastExpr>(&e.node);
      cast != nullptr && cast->operand != nullptr) {
    SVPP_ASSIGN_OR_RETURN(Logic4 inner, EvalStaticLogic(*cast->operand, sidx, fb));
    if (cast->target_type == "signed") {
      return inner.Resize(inner.Width(), true);
    }
    if (cast->target_type == "unsigned") {
      return inner.Resize(inner.Width(), false);
    }
    if (cast->width_expr != nullptr) {
      SVPP_ASSIGN_OR_RETURN(const int64_t w, EvalStaticI64(*cast->width_expr, sidx, fb));
      return inner.Resize(static_cast<uint32_t>(std::max<int64_t>(1, w)), inner.IsSigned());
    }
    if (!cast->target_type.empty() && sidx < scopes_.size() && scopes_[sidx].elab != nullptr) {
      if (const auto* td = scopes_[sidx].elab->FindTypedef(cast->target_type); td != nullptr) {
        return inner.Resize(td->width, td->is_signed);
      }
    }
    return inner;
  }
  if (const auto* call = std::get_if<lang::CallExpr>(&e.node);
      call != nullptr && call->callee != nullptr) {
    if (const auto* id = std::get_if<lang::IdentExpr>(&call->callee->node); id != nullptr) {
      if (id->name == "$clog2" && call->args.size() == 1 && call->args[0] != nullptr) {
        SVPP_ASSIGN_OR_RETURN(const int64_t v, EvalStaticI64(*call->args[0], sidx, fb));
        const uint32_t res = (v <= 1) ? 0u : Clog2U64(static_cast<uint64_t>(v));
        return Logic4::FromU64(32, res, true);
      }
      if (id->name == "$bits" && call->args.size() == 1 && call->args[0] != nullptr) {
        const std::optional<size_t> opt_sidx =
            (sidx < scopes_.size()) ? std::optional<size_t>{sidx} : std::nullopt;
        if (const auto* ta = std::get_if<lang::TypeArgExpr>(&call->args[0]->node);
            ta != nullptr && ta->type != nullptr) {
          const lang::ResolvedType rt = ResolveDataTypeFull(*ta->type, opt_sidx);
          return Logic4::FromU64(32, rt.width, true);
        }
        if (const auto* aid = std::get_if<lang::IdentExpr>(&call->args[0]->node); aid != nullptr) {
          // IEEE 1800-2023 §20.6.2: `$bits(typedef_name)` parsed as IdentExpr in constant ranges.
          lang::DataType named_dt;
          named_dt.kind = lang::BaseTypeKind::kNamed;
          named_dt.type_name = aid->name;
          named_dt.package_name = aid->package_scope;
          const lang::ResolvedType rt = ResolveDataTypeFull(named_dt, opt_sidx);
          if (rt.kind != lang::BaseTypeKind::kNamed || !rt.struct_fields.empty() ||
              !rt.enum_members.empty()) {
            return Logic4::FromU64(32, rt.width, true);
          }
        }
        return Logic4::FromU64(32, InferAstExprWidth(*call->args[0], sidx, fb), true);
      }
      const std::optional<size_t> opt_sidx =
          (sidx < scopes_.size()) ? std::optional<size_t>{sidx} : std::nullopt;
      if (const ArrayQueryEvalResult aq = EvalArrayQuery(*call, opt_sidx, fb, current_pkg_ctx_);
          aq.is_query_fn) {
        if (!aq.error_msg.empty()) {
          return std::unexpected(Error::Make(ErrorCode::kElaboration, aq.error_msg, e.loc));
        }
        if (aq.const_value.has_value()) {
          return *aq.const_value;
        }
        return std::unexpected(
            Error::Make(ErrorCode::kElaboration, "non-constant array query expression", e.loc));
      }
    }
  }
  if (const auto* b = std::get_if<lang::BinaryExpr>(&e.node); b != nullptr) {
    SVPP_ASSIGN_OR_RETURN(const int64_t l, EvalStaticI64(*b->lhs, sidx, fb));
    SVPP_ASSIGN_OR_RETURN(const int64_t r, EvalStaticI64(*b->rhs, sidx, fb));
    switch (b->op) {
      case lang::BinaryOp::kMod:
        return Logic4::FromI64(32, r != 0 ? (l % r) : 0, true);
      case lang::BinaryOp::kPow: {
        int64_t acc = 1;
        for (int64_t k = 0; k < r && k < 63; ++k) {
          acc *= l;
        }
        return Logic4::FromI64(32, acc, true);
      }
      case lang::BinaryOp::kBitAnd:
        return Logic4::FromI64(
            32, static_cast<int64_t>(static_cast<uint64_t>(l) & static_cast<uint64_t>(r)), true);
      case lang::BinaryOp::kBitOr:
        return Logic4::FromI64(
            32, static_cast<int64_t>(static_cast<uint64_t>(l) | static_cast<uint64_t>(r)), true);
      case lang::BinaryOp::kBitXor:
        return Logic4::FromI64(
            32, static_cast<int64_t>(static_cast<uint64_t>(l) ^ static_cast<uint64_t>(r)), true);
      case lang::BinaryOp::kShl:
      case lang::BinaryOp::kAShl:
        return Logic4::FromI64(
            32, static_cast<int64_t>(static_cast<uint64_t>(l) << (static_cast<uint64_t>(r) & 63u)),
            true);
      case lang::BinaryOp::kShr:
        return Logic4::FromI64(
            32, static_cast<int64_t>(static_cast<uint64_t>(l) >> (static_cast<uint64_t>(r) & 63u)),
            true);
      case lang::BinaryOp::kEq:
      case lang::BinaryOp::kCaseEq:
      case lang::BinaryOp::kWildEq:
        return Logic4::FromU64(1, l == r ? 1u : 0u);
      case lang::BinaryOp::kNeq:
      case lang::BinaryOp::kCaseNeq:
      case lang::BinaryOp::kWildNeq:
        return Logic4::FromU64(1, l != r ? 1u : 0u);
      case lang::BinaryOp::kLt:
        return Logic4::FromU64(1, l < r ? 1u : 0u);
      case lang::BinaryOp::kLe:
        return Logic4::FromU64(1, l <= r ? 1u : 0u);
      case lang::BinaryOp::kGt:
        return Logic4::FromU64(1, l > r ? 1u : 0u);
      case lang::BinaryOp::kGe:
        return Logic4::FromU64(1, l >= r ? 1u : 0u);
      case lang::BinaryOp::kLogAnd:
        return Logic4::FromU64(1, (l != 0 && r != 0) ? 1u : 0u);
      case lang::BinaryOp::kLogOr:
        return Logic4::FromU64(1, (l != 0 || r != 0) ? 1u : 0u);
      default:
        break;
    }
  }
  if (const auto* u = std::get_if<lang::UnaryExpr>(&e.node); u != nullptr) {
    SVPP_ASSIGN_OR_RETURN(const int64_t v, EvalStaticI64(*u->operand, sidx, fb));
    if (u->op == lang::UnaryOp::kBitNot) {
      return Logic4::FromI64(32, static_cast<int64_t>(~static_cast<uint64_t>(v)), true);
    }
    if (u->op == lang::UnaryOp::kLogNot) {
      return Logic4::FromU64(1, v == 0 ? 1u : 0u);
    }
  }
  if (const auto* t = std::get_if<lang::TernaryExpr>(&e.node); t != nullptr) {
    SVPP_ASSIGN_OR_RETURN(const int64_t c, EvalStaticI64(*t->cond, sidx, fb));
    return EvalStaticLogic(c != 0 ? *t->then_expr : *t->else_expr, sidx, fb);
  }
  if (const auto* ix = std::get_if<lang::IndexExpr>(&e.node); ix != nullptr) {
    if (const auto* bid = std::get_if<lang::IdentExpr>(&ix->base->node);
        bid != nullptr && !IsShadowedInFrame(fb, *bid)) {
      if (const auto* apar = LookupScopeArrayParam(sidx, bid->name); apar != nullptr) {
        SVPP_ASSIGN_OR_RETURN(const int64_t idx, EvalStaticI64(*ix->index, sidx, fb));
        if (idx >= 0 && static_cast<size_t>(idx) < apar->size()) {
          if (const auto* lv = std::get_if<Logic4>(&(*apar)[static_cast<size_t>(idx)]);
              lv != nullptr) {
            return *lv;
          }
        }
      }
    }
  }
  return std::unexpected(Error::Make(ErrorCode::kElaboration, "non-constant expression", e.loc));
}

std::optional<Result<ir::IrExprPtr>> Lowerer::TryLower2dPackedOrArrayParamRval(
    const lang::IndexExpr& node, std::optional<size_t> sidx, LocalFrameBuilder* fb,
    const std::string& pkg_ctx, SourceLoc loc) {
  // 1. Unpacked array `parameter`/`localparam` read (`SHUFFLE_MASK_L[i]`).
  if (const auto* bid = std::get_if<lang::IdentExpr>(&node.base->node);
      bid != nullptr && sidx.has_value() && !IsShadowedInFrame(fb, *bid)) {
    if (const auto* apar = LookupScopeArrayParam(*sidx, bid->name);
        apar != nullptr && !apar->empty()) {
      if (auto cidx = EvalStaticI64(*node.index, *sidx, fb); cidx.has_value()) {
        const size_t idx = (*cidx >= 0 && static_cast<size_t>(*cidx) < apar->size())
                               ? static_cast<size_t>(*cidx)
                               : 0u;
        if (const auto* lv = std::get_if<Logic4>(&(*apar)[idx]); lv != nullptr) {
          return Result<ir::IrExprPtr>(std::make_unique<ir::IrExpr>(
              ir::IrExpr{.node = ir::ConstExpr{.value = *lv}, .loc = loc}));
        }
      }
      // Dynamic index into small constant parameter table -> balanced ternary mux chain.
      auto idx_e_res = LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx);
      if (!idx_e_res.has_value()) {
        return Result<ir::IrExprPtr>(std::unexpected(std::move(idx_e_res).error()));
      }
      const Logic4* first_lv = std::get_if<Logic4>(&(*apar)[0]);
      const uint32_t elem_w = first_lv != nullptr ? first_lv->Width() : 32u;
      ir::IrExprPtr acc = std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::ConstExpr{.value = Logic4::Zero(elem_w, false)},
          .loc = loc,
      });
      for (size_t i = apar->size(); i-- > 0;) {
        const auto* lv = std::get_if<Logic4>(&(*apar)[i]);
        if (lv == nullptr) {
          continue;
        }
        auto idx_copy = LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx);
        if (!idx_copy.has_value()) {
          return Result<ir::IrExprPtr>(std::unexpected(std::move(idx_copy).error()));
        }
        ir::IrExprPtr cmp = std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kEq,
                                     .lhs = std::move(*idx_copy),
                                     .rhs = MakeConstU32(static_cast<uint32_t>(i), loc)},
            .loc = loc,
        });
        ir::IrExprPtr val = std::make_unique<ir::IrExpr>(
            ir::IrExpr{.node = ir::ConstExpr{.value = *lv}, .loc = loc});
        acc = std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::TernaryIrExpr{.cond = std::move(cmp),
                                      .then_expr = std::move(val),
                                      .else_expr = std::move(acc)},
            .loc = loc,
        });
      }
      return Result<ir::IrExprPtr>(std::move(acc));
    }
  }

  // 2. Multi-dim packed array signal/port/local read (`index_nodes[Idx0]`, `asc_bus[k]`,
  // `a3d[i][j]`).
  const OuterPackedDim dim = ResolveOuterPackedDim(*node.base, sidx, fb, pkg_ctx);
  if (dim.elem_width <= 1u) {
    return std::nullopt;
  }
  auto base_res = LowerExpr(*node.base, sidx, fb, nullptr, pkg_ctx);
  if (!base_res.has_value()) {
    return Result<ir::IrExprPtr>(std::unexpected(std::move(base_res).error()));
  }
  ir::IrExprPtr lsb_e;
  const size_t eval_sidx = sidx.value_or(scopes_.size());
  if (auto cidx = EvalStaticI64(*node.index, eval_sidx, fb); cidx.has_value()) {
    lsb_e = MakeConstI64(
        SafePackedConstBitLsb(*cidx, dim.dim_lsb, dim.dim_descending, dim.elem_width), loc);
  }
  if (lsb_e == nullptr) {
    auto idx_res = LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx);
    if (!idx_res.has_value()) {
      return Result<ir::IrExprPtr>(std::unexpected(std::move(idx_res).error()));
    }
    lsb_e = BuildPackedBitLsbExpr(std::move(*idx_res), dim, 0, loc);
  }
  return Result<ir::IrExprPtr>(std::make_unique<ir::IrExpr>(ir::IrExpr{
      .node = ir::SliceIrExpr{.base = std::move(*base_res),
                              .lsb_expr = std::move(lsb_e),
                              .width = dim.elem_width,
                              .result_signed = false,
                              .base_lsb = dim.dim_lsb,
                              .base_descending = dim.dim_descending,
                              .raw_zero_based = true},
      .loc = loc,
  }));
}

std::optional<Result<ir::IrLvalue>> Lowerer::TryLower2dPackedIndexLval(const lang::IndexExpr& ix,
                                                                       std::optional<size_t> sidx,
                                                                       LocalFrameBuilder* fb,
                                                                       SourceLoc loc) {
  const OuterPackedDim dim = ResolveOuterPackedDim(*ix.base, sidx, fb, current_pkg_ctx_);
  if (dim.elem_width <= 1u) {
    return std::nullopt;
  }
  auto root_res = LowerLvalue(*ix.base, sidx, fb);
  if (!root_res.has_value()) {
    return Result<ir::IrLvalue>(std::unexpected(std::move(root_res).error()));
  }
  ir::IrLvalue root_lv = std::move(*root_res);
  const size_t eval_sidx = sidx.value_or(scopes_.size());
  if (auto cidx = EvalStaticI64(*ix.index, eval_sidx, fb); cidx.has_value()) {
    const int64_t phys_bit =
        SafePackedConstBitLsb(*cidx, dim.dim_lsb, dim.dim_descending, dim.elem_width);
    if (phys_bit < 0 || phys_bit >= static_cast<int64_t>(root_lv.width)) {
      ComposeSliceOntoLval(root_lv, 0, dim.elem_width, MakeConstI64(phys_bit, loc));
    } else {
      ComposeSliceOntoLval(root_lv, static_cast<uint32_t>(phys_bit), dim.elem_width, nullptr);
    }
    return Result<ir::IrLvalue>(std::move(root_lv));
  }
  auto idx_res = LowerExpr(*ix.index, sidx, fb, nullptr, current_pkg_ctx_);
  if (!idx_res.has_value()) {
    return Result<ir::IrLvalue>(std::unexpected(std::move(idx_res).error()));
  }
  ir::IrExprPtr scaled = BuildPackedBitLsbExpr(std::move(*idx_res), dim, 0, loc);
  ComposeSliceOntoLval(root_lv, 0, dim.elem_width, std::move(scaled));
  return Result<ir::IrLvalue>(std::move(root_lv));
}

Status Lowerer::LowerHvlCallArgs(const std::vector<lang::ExprPtr>& ast_args,
                                 std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                 const std::string& pkg_ctx, const lang::ResolvedType* elem_hint,
                                 bool insert_shift, SourceLoc loc,
                                 std::vector<ir::IrExprPtr>& out_args,
                                 std::vector<std::optional<ir::IrLvalue>>& out_lvals,
                                 std::optional<uint32_t> callee_sub_id) {
  for (size_t ai = 0; ai < ast_args.size(); ++ai) {
    const lang::ExprPtr& a = ast_args[ai];
    if (a == nullptr) {
      out_args.push_back(MakeConstU32(0u, loc));
      out_lvals.emplace_back(std::nullopt);
      continue;
    }
    const lang::ResolvedType* ah =
        callee_sub_id.has_value() ? LookupSubprogramArgType(*callee_sub_id, ai) : nullptr;
    if (ah == nullptr) {
      ah = insert_shift ? (ai == 1u ? elem_hint : nullptr) : elem_hint;
    }
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ae, LowerExpr(*a, sidx, fb, ah, pkg_ctx));
    out_args.push_back(std::move(ae));
    if (auto lv = LowerLvalue(*a, sidx, fb); lv.has_value()) {
      out_lvals.emplace_back(std::move(*lv));
    } else {
      out_lvals.emplace_back(std::nullopt);
    }
  }
  return OkStatus();
}

}  // namespace svpp::frontend::detail
