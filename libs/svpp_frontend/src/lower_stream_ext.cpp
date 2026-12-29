/**
 * @file lower_stream_ext.cpp
 * @brief IEEE 1800-2023 §11.4.14 streaming operator (`{<<{}}`/`{>>{}}`), `$bits`, collection
 * literals, and extended casts.
 */
#include <fmt/format.h>

#include <algorithm>
#include <charconv>
#include <cstdlib>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

// IEEE 1800-2023 §11.4.14.2. The same constant-size rules apply to both directions.
Result<uint32_t> Lowerer::StreamSliceSize(const lang::StreamExpr& stream,
                                          std::optional<size_t> sidx, const LocalFrameBuilder* fb) {
  if (stream.slice_type) {
    return std::max<uint32_t>(1u, ResolveDataTypeFull(*stream.slice_type, sidx).width);
  }
  if (!stream.slice_expr) {
    return 1u;
  }
  const auto& size = *stream.slice_expr;
  const auto* name = std::get_if<lang::IdentExpr>(&size.node);
  if (name != nullptr) {
    auto lookup_pkg_td = [&](const std::string& pname) -> std::optional<uint32_t> {
      if (const auto ptit = elab_.package_typedefs.find(pname);
          ptit != elab_.package_typedefs.end()) {
        if (const auto tit = ptit->second.find(name->name); tit != ptit->second.end()) {
          return std::max<uint32_t>(1u, tit->second.width);
        }
      }
      if (const auto pit = pkg_typedef_asts_by_pkg_.find(pname);
          pit != pkg_typedef_asts_by_pkg_.end()) {
        if (const auto tdit = pit->second.find(name->name);
            tdit != pit->second.end() && tdit->second != nullptr) {
          return std::max<uint32_t>(1u, ResolveDataTypeFull(tdit->second->type, sidx).width);
        }
      }
      if (pname == "$unit" && elab_.unit_scope != nullptr) {
        if (const auto tit = elab_.unit_scope->typedefs.find(name->name);
            tit != elab_.unit_scope->typedefs.end()) {
          return std::max<uint32_t>(1u, tit->second.width);
        }
      }
      return std::nullopt;
    };

    if (!name->package_scope.empty()) {
      if (const auto w = lookup_pkg_td(name->package_scope); w.has_value()) {
        return *w;
      }
      std::optional<uint32_t> via_graph;
      std::unordered_set<std::string> visited;
      (void)VisitPackageGraph(elab_, name->package_scope, name->name, visited, 0u, false,
                              [&](const std::string& p) {
                                via_graph = lookup_pkg_td(p);
                                return via_graph.has_value();
                              });
      if (via_graph.has_value()) {
        return *via_graph;
      }
    } else if (name->scope_chain.empty()) {
      if (const auto it = block_typedefs_.find(name->name); it != block_typedefs_.end()) {
        return std::max<uint32_t>(1u, it->second.width);
      }
      std::optional<uint32_t> local_imp_w;
      (void)ForEachLocalImportPkg(
          name->name,
          [&](const std::string& p) {
            local_imp_w = lookup_pkg_td(p);
            return local_imp_w.has_value();
          },
          fb);
      if (local_imp_w.has_value()) {
        return *local_imp_w;
      }
      if (current_class_.IsValid()) {
        ClassId walk = current_class_;
        for (uint32_t guard = 0; guard < 32u && walk.IsValid(); ++guard) {
          if (walk.Index() < class_param_envs_.size()) {
            const ClassParamEnv& penv = class_param_envs_[walk.Index()];
            if (const auto tpit = penv.type_params.find(name->name);
                tpit != penv.type_params.end()) {
              return std::max<uint32_t>(1u, tpit->second.width);
            }
            if (const auto tdit = penv.typedefs.find(name->name); tdit != penv.typedefs.end()) {
              return std::max<uint32_t>(1u, tdit->second.width);
            }
            if (const auto vpit = penv.val_params.find(name->name); vpit != penv.val_params.end()) {
              const auto sv = static_cast<int64_t>(
                  vpit->second.Resize(64, vpit->second.IsSigned()).ToU64().value_or(0));
              if (sv <= 0 || !std::in_range<uint32_t>(sv)) {
                return std::unexpected(Error::Make(
                    ErrorCode::kElaboration,
                    "stream slice size must be a positive integral constant or a simple type "
                    "(IEEE 1800 §11.4.14.2)",
                    size.loc));
              }
              return static_cast<uint32_t>(sv);
            }
          }
          walk = design_.classes[walk.Index()].base_class;
        }
      }
      if (sidx.has_value()) {
        if (const auto* td = scopes_[*sidx].elab->FindTypedef(name->name); td != nullptr) {
          return std::max<uint32_t>(1u, td->width);
        }
      }
      const std::string eff_pkg =
          !current_pkg_ctx_.empty()
              ? current_pkg_ctx_
              : ((current_class_.IsValid() && current_class_.Index() < class_pkg_by_id_.size())
                     ? class_pkg_by_id_[current_class_.Index()]
                     : std::string{});
      if (!eff_pkg.empty()) {
        if (const auto w = lookup_pkg_td(eff_pkg); w.has_value()) {
          return *w;
        }
        if (const auto iit = pkg_imports_by_pkg_.find(eff_pkg); iit != pkg_imports_by_pkg_.end()) {
          for (const lang::ImportDecl* imp : iit->second.imports) {
            if (imp->symbol_name == "*" || imp->symbol_name == name->name) {
              if (const auto w = lookup_pkg_td(imp->package_name); w.has_value()) {
                return *w;
              }
            }
          }
        }
      }
      for (const lang::ImportDecl& imp : elab_.unit_imports) {
        if (imp.symbol_name == "*" || imp.symbol_name == name->name) {
          if (const auto w = lookup_pkg_td(imp.package_name); w.has_value()) {
            return *w;
          }
        }
      }
      if (const auto w = lookup_pkg_td("$unit"); w.has_value()) {
        return *w;
      }
    }
  }
  const auto value = EvalStaticI64(size, sidx.value_or(scopes_.size()), fb);
  if (!value) {
    if (name != nullptr && name->package_scope.empty() && name->scope_chain.empty()) {
      if (const auto ait = all_package_typedefs_.find(name->name);
          ait != all_package_typedefs_.end() && ait->second != nullptr) {
        return std::max<uint32_t>(1u, ait->second->width);
      }
    }
    return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                       "stream slice size must be a positive integral constant or "
                                       "a simple type (IEEE 1800 §11.4.14.2)",
                                       size.loc));
  }
  if (*value <= 0 || !std::in_range<uint32_t>(*value)) {
    return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                       "stream slice size must be a positive integral constant or "
                                       "a simple type (IEEE 1800 §11.4.14.2)",
                                       size.loc));
  }
  return static_cast<uint32_t>(*value);
}

namespace {
// Only infer sizes that are fixed before simulation. Never count a dynamic container handle
// as the bit width of the payload it references.
std::optional<uint64_t> FixedStreamBits(const ir::SimDesign& design, const ir::IrExpr& expr,
                                        const LocalFrameBuilder* fb) {
  if (const auto* signal = std::get_if<ir::SignalReadExpr>(&expr.node)) {
    const auto& sig = design.signals[signal->signal.Index()];
    if (sig.hvl_kind == ir::HvlKind::kNone)
      return sig.width;
  } else if (const auto* top_local = std::get_if<ir::LocalReadExpr>(&expr.node)) {
    if (fb != nullptr && fb->slots != nullptr && top_local->slot < fb->slots->size() &&
        (*fb->slots)[top_local->slot].hvl_kind != ir::HvlKind::kNone) {
      return std::nullopt;
    }
    return top_local->width;
  } else if (const auto* value = std::get_if<ir::ConstExpr>(&expr.node)) {
    return value->value.Width();
  } else if (const auto* slice = std::get_if<ir::SliceIrExpr>(&expr.node)) {
    return slice->width;
  } else if (const auto* cat = std::get_if<ir::ConcatIrExpr>(&expr.node)) {
    uint64_t width = 0;
    for (const auto& part : cat->parts) {
      if (!part) {
        return std::nullopt;
      }
      if (const auto bits = FixedStreamBits(design, *part, fb)) {
        width += *bits;
      } else {
        return std::nullopt;
      }
    }
    return width;
  } else if (const auto* cast = std::get_if<ir::CastIrExpr>(&expr.node);
             cast != nullptr && cast->target_width > 0u) {
    return cast->target_width;
  } else if (const auto* stream = std::get_if<ir::StreamIrExpr>(&expr.node)) {
    uint64_t width = 0;
    for (const auto& item : stream->items) {
      if (item.fixed_array.IsValid()) {
        width += static_cast<uint64_t>(design.arrays[item.fixed_array.Index()].total_elems) *
                 item.elem_width;
      } else if (item.hvl_kind != ir::HvlKind::kNone || !item.expr) {
        return std::nullopt;
      } else if (auto bits = FixedStreamBits(design, *item.expr, fb)) {
        width += *bits;
      } else {
        return std::nullopt;
      }
    }
    return width;
  }
  return std::nullopt;
}
}  // namespace

Status Lowerer::CheckStreamAssignment(const ir::IrLvalue& lhs, const ir::IrExpr& rhs,
                                      const LocalFrameBuilder* fb) const {
  // §11.4.14.3 permits padding a packed result and discarding surplus source
  // bits on unpack. The converse cases lose data or leave destinations unfilled.
  const bool unpack = std::holds_alternative<std::unique_ptr<ir::StreamLval>>(lhs.target);
  if (!unpack &&
      (!std::holds_alternative<ir::StreamIrExpr>(rhs.node) || lhs.hvl_kind != ir::HvlKind::kNone))
    return OkStatus();
  // Object fields can carry a handle-sized placeholder until the receiver
  // is resolved. Only compare statically known packed destination widths.
  if (const auto* targets = ir::GetBoxedIf<ir::StreamLval>(lhs.target)) {
    for (const auto& item : targets->items) {
      if (item.hvl_kind != ir::HvlKind::kNone ||
          (item.lval &&
           std::holds_alternative<std::unique_ptr<ir::ObjFieldLval>>(item.lval->target))) {
        return OkStatus();
      }
    }
  } else if (std::holds_alternative<std::unique_ptr<ir::ObjFieldLval>>(lhs.target)) {
    return OkStatus();
  }
  const auto bits = FixedStreamBits(design_, rhs, fb);
  if (bits && (unpack ? *bits < lhs.width : *bits > lhs.width)) {
    return std::unexpected(Error::Make(
        ErrorCode::kElaboration,
        fmt::format(
            "stream size mismatch: {} source bits for {} target bits (IEEE 1800 §11.4.14.3)", *bits,
            lhs.width),
        rhs.loc));
  }
  return OkStatus();
}

// Static streams can depend on module variables. Use the ordinary stream assignment path
// (including left alignment and right padding), once at startup, outside the enclosing process.
Status Lowerer::LowerStaticStreamInit(const lang::VarDecl& lv, const lang::ResolvedType& rt,
                                      SignalId target, std::optional<size_t> sidx,
                                      const LocalFrameBuilder& fb, const std::string& pkg_ctx) {
  ir::SimProcess init{.scope = design_.signals[target.Index()].scope,
                      .kind = ir::SimProcessKind::kInitial,
                      .loc = lv.loc};
  LocalFrameBuilder frame{.assignment_forbidden = true,
                          .slots = &init.locals,
                          .static_signals = fb.static_signals,
                          .static_arrays = fb.static_arrays,
                          .static_types = fb.static_types};
  SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr rhs, LowerExpr(*lv.init, sidx, &frame, &rt, pkg_ctx));
  ir::IrLvalue lhs{.target = ir::SignalLval{.signal = target},
                   .width = rt.width,
                   .is_signed = rt.is_signed,
                   .four_state = rt.four_state};
  SVPP_RETURN_IF_ERROR(CheckStreamAssignment(lhs, *rhs, &frame));
  init.body = std::make_unique<ir::IrStmt>(ir::IrStmt{
      .node = ir::AssignIrStmt{.lhs = std::move(lhs), .rhs = std::move(rhs)}, .loc = lv.loc});
  static_stream_inits_.push_back(std::move(init));
  return OkStatus();
}

std::optional<SignalId> Lowerer::LookupStreamPkgSignal(const lang::IdentExpr& id,
                                                       const LocalFrameBuilder* fb,
                                                       const std::string& pkg_ctx) const {
  auto in_pkg = [&](const std::string& pname) -> std::optional<SignalId> {
    if (const auto pit = pkg_signals_.find(pname); pit != pkg_signals_.end()) {
      if (const auto sit = pit->second.find(id.name); sit != pit->second.end()) {
        return sit->second;
      }
    }
    return std::nullopt;
  };
  if (!id.package_scope.empty()) {
    return in_pkg(id.package_scope);
  }
  if (const auto lsig = LookupLocalImportHvlSignal(id.name, fb); lsig.has_value()) {
    return lsig;
  }
  const std::string& eff_pkg = !pkg_ctx.empty() ? pkg_ctx : current_pkg_ctx_;
  if (!eff_pkg.empty()) {
    if (const auto sig = in_pkg(eff_pkg); sig.has_value()) {
      return sig;
    }
    if (const auto iit = pkg_imports_by_pkg_.find(eff_pkg); iit != pkg_imports_by_pkg_.end()) {
      for (const lang::ImportDecl* imp : iit->second.imports) {
        if (imp->symbol_name == "*" || imp->symbol_name == id.name) {
          if (const auto sig = in_pkg(imp->package_name); sig.has_value()) {
            return sig;
          }
        }
      }
    }
  }
  for (const lang::ImportDecl& imp : elab_.unit_imports) {
    if (imp.symbol_name == "*" || imp.symbol_name == id.name) {
      if (const auto sig = in_pkg(imp.package_name); sig.has_value()) {
        return sig;
      }
    }
  }
  return in_pkg("$unit");
}

Result<ir::IrExprPtr> Lowerer::LowerStreamExpr(const lang::StreamExpr& se,
                                               std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                               const std::string& pkg_ctx, SourceLoc loc) {
  ir::StreamIrExpr ir_se;
  ir_se.is_left = se.is_left;
  SVPP_ASSIGN_OR_RETURN(ir_se.slice_size, StreamSliceSize(se, sidx, fb));
  auto fill_hvl = [&](ir::StreamIrItem& item, ir::HvlKind hk, uint32_t ew, bool estr) {
    if (hk == ir::HvlKind::kQueue || hk == ir::HvlKind::kDynArray || hk == ir::HvlKind::kString) {
      item.hvl_kind = hk;
      item.elem_width = ew;
      item.elem_is_string = estr;
    }
  };
  for (const lang::ExprPtr& el : se.elements) {
    ir::StreamIrItem item;
    if (const auto* id = std::get_if<lang::IdentExpr>(&el->node); id && id->scope_chain.empty()) {
      if (id->package_scope.empty()) {
        if (sidx) {
          if (const auto aid = LookupFrameArray(*sidx, id->name, fb)) {
            item.fixed_array = *aid;
            item.elem_width = design_.arrays[aid->Index()].elem_width;
            ir_se.items.push_back(std::move(item));
            continue;
          }
        }
        bool bound = false;
        if (fb) {
          if (const auto lit = fb->slot_by_name.find(id->name); lit != fb->slot_by_name.end()) {
            const auto& lm = (*fb->slots)[lit->second];
            fill_hvl(item, lm.hvl_kind, lm.hvl_elem_width, lm.hvl_elem_is_string);
            bound = true;
          } else if (const auto sit = fb->static_signals.find(id->name);
                     sit != fb->static_signals.end()) {
            const auto& s = design_.signals[sit->second.Index()];
            fill_hvl(item, s.hvl_kind, s.hvl_elem_width, s.hvl_elem_is_string);
            bound = true;
          }
        }
        if (!bound && sidx)
          if (const auto sig = LookupScopeSignal(*sidx, id->name)) {
            const auto& s = design_.signals[sig->Index()];
            fill_hvl(item, s.hvl_kind, s.hvl_elem_width, s.hvl_elem_is_string);
            bound = true;
          }
        if (!bound && current_class_.IsValid()) {
          const auto& cdef = design_.classes[current_class_.Index()];
          if (const auto fit = cdef.field_index.find(id->name); fit != cdef.field_index.end()) {
            const auto& fm = cdef.fields[fit->second];
            fill_hvl(item, fm.hvl_kind, fm.elem_width, fm.hvl_elem_is_string);
            bound = true;
          }
        }
        if (!bound) {
          if (const auto psig = LookupStreamPkgSignal(*id, fb, pkg_ctx); psig.has_value()) {
            const auto& s = design_.signals[psig->Index()];
            fill_hvl(item, s.hvl_kind, s.hvl_elem_width, s.hvl_elem_is_string);
          }
        }
      } else if (const auto psig = LookupStreamPkgSignal(*id, fb, pkg_ctx); psig.has_value()) {
        const auto& s = design_.signals[psig->Index()];
        fill_hvl(item, s.hvl_kind, s.hvl_elem_width, s.hvl_elem_is_string);
      }
    } else if (const auto* mem = std::get_if<lang::MemberExpr>(&el->node)) {
      if (const auto* cdef = ResolveExprClassDef(*mem->base, sidx, fb))
        if (const auto fit = cdef->field_index.find(mem->member); fit != cdef->field_index.end()) {
          const auto& fm = cdef->fields[fit->second];
          fill_hvl(item, fm.hvl_kind, fm.elem_width, fm.hvl_elem_is_string);
        }
    }
    SVPP_ASSIGN_OR_RETURN(item.expr, LowerExpr(*el, sidx, fb, nullptr, pkg_ctx));
    ir_se.items.push_back(std::move(item));
  }
  return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(ir_se), .loc = loc});
}

Result<ir::IrLvalue> Lowerer::LowerStreamLvalue(const lang::StreamExpr& se,
                                                std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                                SourceLoc loc) {
  ir::StreamLval slv;
  slv.is_left = se.is_left;
  SVPP_ASSIGN_OR_RETURN(slv.slice_size, StreamSliceSize(se, sidx, fb));
  auto fill_hvl = [&](ir::StreamLvalItem& item, ir::HvlKind hk, uint32_t ew, bool esg, bool estr) {
    if (hk == ir::HvlKind::kQueue || hk == ir::HvlKind::kDynArray || hk == ir::HvlKind::kString) {
      item.hvl_kind = hk;
      item.elem_width = ew;
      item.elem_signed = esg;
      item.elem_is_string = estr;
    }
  };
  uint32_t total_w = 0;
  for (const lang::ExprPtr& el : se.elements) {
    SVPP_RETURN_IF_ERROR(CheckNotConstRefWrite(*el, fb, loc));
    ir::StreamLvalItem item;
    if (const auto* id = std::get_if<lang::IdentExpr>(&el->node); id && id->scope_chain.empty()) {
      if (id->package_scope.empty()) {
        if (sidx) {
          if (const auto aid = LookupFrameArray(*sidx, id->name, fb)) {
            const auto& arr = design_.arrays[aid->Index()];
            item.fixed_array = *aid;
            item.elem_width = arr.elem_width;
            item.elem_signed = arr.elem_signed;
            total_w += arr.total_elems * arr.elem_width;
            slv.items.push_back(std::move(item));
            continue;
          }
        }
        bool bound = false;
        if (fb) {
          if (const auto lit = fb->slot_by_name.find(id->name); lit != fb->slot_by_name.end()) {
            const auto& lm = (*fb->slots)[lit->second];
            fill_hvl(item, lm.hvl_kind, lm.hvl_elem_width, lm.hvl_elem_signed,
                     lm.hvl_elem_is_string);
            bound = true;
          } else if (const auto sit = fb->static_signals.find(id->name);
                     sit != fb->static_signals.end()) {
            const auto& s = design_.signals[sit->second.Index()];
            fill_hvl(item, s.hvl_kind, s.hvl_elem_width, s.hvl_elem_signed, s.hvl_elem_is_string);
            bound = true;
          }
        }
        if (!bound && sidx)
          if (const auto sig = LookupScopeSignal(*sidx, id->name)) {
            const auto& s = design_.signals[sig->Index()];
            fill_hvl(item, s.hvl_kind, s.hvl_elem_width, s.hvl_elem_signed, s.hvl_elem_is_string);
            bound = true;
          }
        if (!bound && current_class_.IsValid()) {
          const auto& cdef = design_.classes[current_class_.Index()];
          if (const auto fit = cdef.field_index.find(id->name); fit != cdef.field_index.end()) {
            const auto& fm = cdef.fields[fit->second];
            fill_hvl(item, fm.hvl_kind, fm.elem_width, fm.elem_signed, fm.hvl_elem_is_string);
            bound = true;
          }
        }
        if (!bound) {
          if (const auto psig = LookupStreamPkgSignal(*id, fb, current_pkg_ctx_);
              psig.has_value()) {
            const auto& s = design_.signals[psig->Index()];
            fill_hvl(item, s.hvl_kind, s.hvl_elem_width, s.hvl_elem_signed, s.hvl_elem_is_string);
          }
        }
      } else if (const auto psig = LookupStreamPkgSignal(*id, fb, current_pkg_ctx_);
                 psig.has_value()) {
        const auto& s = design_.signals[psig->Index()];
        fill_hvl(item, s.hvl_kind, s.hvl_elem_width, s.hvl_elem_signed, s.hvl_elem_is_string);
      }
    } else if (const auto* mem = std::get_if<lang::MemberExpr>(&el->node)) {
      if (const auto* cdef = ResolveExprClassDef(*mem->base, sidx, fb))
        if (const auto fit = cdef->field_index.find(mem->member); fit != cdef->field_index.end()) {
          const auto& fm = cdef->fields[fit->second];
          fill_hvl(item, fm.hvl_kind, fm.elem_width, fm.elem_signed, fm.hvl_elem_is_string);
        }
    }
    SVPP_ASSIGN_OR_RETURN(ir::IrLvalue part_lv, LowerLvalue(*el, sidx, fb));
    if (item.hvl_kind == ir::HvlKind::kNone)
      total_w += part_lv.width;
    item.lval = std::make_unique<ir::IrLvalue>(std::move(part_lv));
    slv.items.push_back(std::move(item));
  }
  return ir::IrLvalue{.target = std::make_unique<ir::StreamLval>(std::move(slv)),
                      .width = std::max<uint32_t>(1u, total_w),
                      .is_signed = false};
}

bool Lowerer::IsCollectionLiteral(const lang::Expr& expr, ir::HvlKind kind) {
  if (kind == ir::HvlKind::kAssocArray) {
    return std::holds_alternative<lang::AssignPatternExpr>(expr.node);
  }
  return (kind == ir::HvlKind::kQueue || kind == ir::HvlKind::kDynArray) &&
         (std::holds_alternative<lang::AssignPatternExpr>(expr.node) ||
          std::holds_alternative<lang::ConcatExpr>(expr.node));
}

Result<ir::IrExprPtr> Lowerer::LowerCollectionLiteral(
    const lang::Expr& expr, const ir::IrLvalue& lhs, std::optional<size_t> sidx,
    LocalFrameBuilder* fb, const std::string& pkg_ctx, SourceLoc loc, const lang::Expr* lhs_ast) {
  ir::CollectionLitIrExpr clit;
  clit.kind = lhs.hvl_kind;
  clit.elem_width = 32;
  clit.elem_signed = true;
  const lang::ResolvedType* raw_elem_type = nullptr;
  lang::ResolvedType struct_field_elem_rt;
  const bool resolved_struct_field =
      lhs_ast != nullptr &&
      PopulateStructFieldCollectionLit(*lhs_ast, sidx, fb, clit, struct_field_elem_rt);
  if (resolved_struct_field && !struct_field_elem_rt.struct_fields.empty()) {
    raw_elem_type = &struct_field_elem_rt;
  }
  auto resolve_owner = [&](const ir::IrExpr& obj_e) -> ClassId {
    if (std::holds_alternative<ir::ThisIrExpr>(obj_e.node))
      return current_class_;
    if (const auto* sig = std::get_if<ir::SignalReadExpr>(&obj_e.node))
      return design_.signals[sig->signal.Index()].class_id;
    if (const auto* local = std::get_if<ir::LocalReadExpr>(&obj_e.node);
        local != nullptr && fb != nullptr && local->slot < fb->slots->size())
      return (*fb->slots)[local->slot].class_id;
    return ClassId::Invalid();
  };
  auto lookup_sig_type = [&](const ir::SimSignal& s) -> const lang::ResolvedType* {
    if (const auto* rt = FindSignalType(s.id))
      return rt;
    if (fb)
      if (const auto it = fb->static_types.find(s.name); it != fb->static_types.end())
        return &it->second;
    return nullptr;
  };
  auto copy_coll = [&](uint32_t ew, bool es, bool e4s, bool estr, bool eh, bool kstr, uint32_t kw,
                       bool ks, ir::HvlKind ek, const std::vector<uint32_t>& offs,
                       const std::vector<ir::HvlKind>& kinds) {
    clit.elem_width = ew, clit.elem_signed = es, clit.elem_four_state = e4s,
    clit.elem_is_string = estr, clit.elem_is_handle = eh, clit.key_is_string = kstr,
    clit.key_width = kw, clit.key_signed = ks, clit.elem_kind = ek,
    clit.elem_handle_offsets = offs, clit.elem_handle_kinds = kinds;
  };
  if (resolved_struct_field) {
  } else if (const auto* sl = std::get_if<ir::SignalLval>(&lhs.target)) {
    const ir::SimSignal& s = design_.signals[sl->signal.Index()];
    copy_coll(s.hvl_elem_width, s.hvl_elem_signed, s.hvl_elem_four_state, s.hvl_elem_is_string,
              s.class_id.IsValid() || IsGcTracedHvlKind(s.hvl_elem_kind), s.hvl_key_is_string,
              s.hvl_key_width, s.hvl_key_signed, s.hvl_elem_kind, s.embedded_handle_offsets,
              s.embedded_handle_kinds);
    if (s.hvl_elem_kind == ir::HvlKind::kNone)
      raw_elem_type = lookup_sig_type(s);
  } else if (const auto* ll = std::get_if<ir::LocalLval>(&lhs.target);
             ll && fb && ll->slot < fb->slots->size()) {
    const ir::LocalSlotMeta& lm = (*fb->slots)[ll->slot];
    copy_coll(lm.hvl_elem_width, lm.hvl_elem_signed, lm.hvl_elem_four_state, lm.hvl_elem_is_string,
              lm.class_id.IsValid() || IsGcTracedHvlKind(lm.hvl_elem_kind), lm.hvl_key_is_string,
              lm.hvl_key_width, lm.hvl_key_signed, lm.hvl_elem_kind, lm.embedded_handle_offsets,
              lm.embedded_handle_kinds);
    if (lm.hvl_elem_kind == ir::HvlKind::kNone)
      if (const auto it = fb->type_by_name.find(lm.name); it != fb->type_by_name.end())
        raw_elem_type = &it->second;
  } else if (const auto* field = ir::GetBoxedIf<ir::ObjFieldLval>(lhs.target)) {
    const ClassId owner = resolve_owner(*field->obj_expr);
    const ir::ClassFieldMeta* meta = nullptr;
    if (owner.IsValid() && owner.Index() < design_.classes.size()) {
      const auto& cls = design_.classes[owner.Index()];
      if (const auto it = cls.field_index.find(field->field_name); it != cls.field_index.end())
        meta = &cls.fields[it->second];
    }
    if (meta) {
      copy_coll(meta->elem_width, meta->elem_signed, meta->four_state, meta->hvl_elem_is_string,
                meta->class_id.IsValid() || meta->hvl_elem_is_handle ||
                    IsGcTracedHvlKind(meta->hvl_elem_kind),
                meta->hvl_key_is_string, meta->hvl_key_width, meta->hvl_key_signed,
                meta->hvl_elem_kind, meta->embedded_handle_offsets, meta->embedded_handle_kinds);
      if (meta->hvl_elem_kind == ir::HvlKind::kNone && owner.Index() < class_field_types_.size())
        if (const auto it = class_field_types_[owner.Index()].find(field->field_name);
            it != class_field_types_[owner.Index()].end())
          raw_elem_type = &it->second;
    } else if (lhs.hvl_kind == ir::HvlKind::kQueue &&
               std::holds_alternative<lang::ConcatExpr>(expr.node)) {
      return LowerExpr(expr, sidx, fb, nullptr, pkg_ctx);
    }
  } else if (const auto* hidx = ir::GetBoxedIf<ir::HvlIndexLval>(lhs.target); hidx != nullptr) {
    auto apply_aki = [&](const std::optional<AssocKeyInfo>& aki) {
      if (aki.has_value())
        clit.key_is_string = aki->is_string, clit.key_width = aki->key_width,
        clit.key_signed = aki->key_signed;
    };
    auto infer_inner_assoc_key_is_string = [&](const lang::ResolvedType* rt) {
      if (rt != nullptr && !rt->unpacked_dims.empty() &&
          rt->unpacked_dims.front().kind == lang::RangeDim::Kind::kAssociative) {
        lang::RangeDim tmp;
        tmp.kind = lang::RangeDim::Kind::kAssociative;
        tmp.assoc_key_type = rt->unpacked_dims.front().assoc_key_type;
        apply_aki(TryResolveAssocKeyDim(tmp, sidx));
      }
    };
    if (hidx->handle_sig.IsValid()) {
      const ir::SimSignal& s = design_.signals[hidx->handle_sig.Index()];
      copy_coll(s.hvl_elem_width, s.hvl_elem_signed, s.hvl_elem_four_state, s.hvl_elem_is_string,
                s.class_id.IsValid(), false, 0u, true, ir::HvlKind::kNone,
                s.embedded_handle_offsets, s.embedded_handle_kinds);
      raw_elem_type = lookup_sig_type(s);
      infer_inner_assoc_key_is_string(raw_elem_type);
      if (!clit.key_is_string && clit.kind == ir::HvlKind::kAssocArray && sidx.has_value() &&
          scopes_[*sidx].elab != nullptr) {
        for (const lang::ElaboratedSignal& es : scopes_[*sidx].elab->Signals()) {
          if (es.name == s.name && es.unpacked_dims.size() >= 2u &&
              es.unpacked_dims[1].kind == lang::RangeDim::Kind::kAssociative) {
            lang::RangeDim tmp;
            tmp.kind = lang::RangeDim::Kind::kAssociative;
            tmp.assoc_key_type = es.unpacked_dims[1].assoc_key_type;
            apply_aki(TryResolveAssocKeyDim(tmp, sidx));
            break;
          }
        }
      }
    } else if (hidx->local_slot.has_value() && fb != nullptr &&
               *hidx->local_slot < fb->slots->size()) {
      const ir::LocalSlotMeta& lm = (*fb->slots)[*hidx->local_slot];
      copy_coll(lm.hvl_elem_width, lm.hvl_elem_signed, lm.hvl_elem_four_state,
                lm.hvl_elem_is_string, lm.class_id.IsValid(), false, 0u, true, ir::HvlKind::kNone,
                lm.embedded_handle_offsets, lm.embedded_handle_kinds);
      if (const auto it = fb->type_by_name.find(lm.name); it != fb->type_by_name.end())
        raw_elem_type = &it->second;
      infer_inner_assoc_key_is_string(raw_elem_type);
      if (!clit.key_is_string && clit.kind == ir::HvlKind::kAssocArray &&
          fb->subprogram != nullptr) {
        for (const lang::VarDecl& lv : fb->subprogram->local_vars) {
          if (lv.name == lm.name && lv.unpacked_dims.size() >= 2u) {
            apply_aki(TryResolveAssocKeyDim(lv.unpacked_dims[1], sidx));
            break;
          }
        }
      }
    } else if (hidx->handle_expr != nullptr) {
      if (const auto* of = std::get_if<ir::ObjFieldReadIrExpr>(&hidx->handle_expr->node)) {
        const ClassId owner = resolve_owner(*of->obj_expr);
        if (owner.IsValid() && owner.Index() < design_.classes.size()) {
          const auto& cls = design_.classes[owner.Index()];
          if (const auto it = cls.field_index.find(of->field_name); it != cls.field_index.end()) {
            const ir::ClassFieldMeta& meta = cls.fields[it->second];
            copy_coll(meta.elem_width, meta.elem_signed, meta.four_state, meta.hvl_elem_is_string,
                      meta.class_id.IsValid() || meta.hvl_elem_is_handle, false, 0u, true,
                      ir::HvlKind::kNone, meta.embedded_handle_offsets, meta.embedded_handle_kinds);
            if (meta.unpacked_dims.size() >= 2u &&
                meta.unpacked_dims[1].kind == ir::HvlKind::kAssocArray) {
              clit.key_is_string = meta.unpacked_dims[1].key_is_string;
              clit.key_width = meta.unpacked_dims[1].key_width;
              clit.key_signed = meta.unpacked_dims[1].key_signed;
            }
            if (owner.Index() < class_field_types_.size())
              if (const auto ft = class_field_types_[owner.Index()].find(of->field_name);
                  ft != class_field_types_[owner.Index()].end())
                raw_elem_type = &ft->second;
            if (!clit.key_is_string)
              infer_inner_assoc_key_is_string(raw_elem_type);
          }
        }
      }
    }
  }
  lang::ResolvedType elem_hint_storage;
  const lang::ResolvedType* elem_hint = nullptr;
  if (raw_elem_type != nullptr && !raw_elem_type->struct_fields.empty()) {
    elem_hint_storage = *raw_elem_type;
    elem_hint_storage.unpacked_dims.clear();
    elem_hint = &elem_hint_storage;
    if (clit.elem_handle_offsets.empty() ||
        clit.elem_handle_kinds.size() != clit.elem_handle_offsets.size()) {
      clit.elem_handle_offsets.clear(), clit.elem_handle_kinds.clear();
      CollectEmbeddedStructHandles(elem_hint_storage.struct_fields, 0u, clit.elem_handle_offsets,
                                   clit.elem_handle_kinds);
    }
  }
  if (clit.elem_kind == ir::HvlKind::kQueue || clit.elem_kind == ir::HvlKind::kDynArray ||
      clit.elem_kind == ir::HvlKind::kAssocArray)
    clit.elem_width = 64u, clit.elem_signed = false, clit.elem_is_string = false;
  auto append = [&](const lang::Expr& element) -> Status {
    const auto* ep = std::get_if<lang::AssignPatternExpr>(&element.node);
    const lang::ResolvedType* eh = (ep != nullptr && !ep->items.empty()) ? elem_hint : nullptr;
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ev, LowerExpr(element, sidx, fb, eh, pkg_ctx));
    if (clit.elem_kind == ir::HvlKind::kQueue || clit.elem_kind == ir::HvlKind::kDynArray) {
      if (auto* inner_clit = ir::GetBoxedIf<ir::CollectionLitIrExpr>(ev->node);
          inner_clit != nullptr) {
        inner_clit->kind = clit.elem_kind;
      }
    }
    clit.elems.push_back(std::move(ev));
    return OkStatus();
  };
  if (const auto* pat = std::get_if<lang::AssignPatternExpr>(&expr.node)) {
    for (const lang::PatternItem& it : pat->items) {
      if (it.value != nullptr) {
        if (clit.kind == ir::HvlKind::kAssocArray) {
          if (!it.key && it.key_expr == nullptr) {
            return std::unexpected(
                Error::Make(ErrorCode::kElaboration, "expected associative array key", loc));
          }
          if (it.key && *it.key == "default") {
            if (clit.key_is_string) {
              clit.assoc_str_keys.emplace_back();
            } else {
              clit.assoc_keys.emplace_back();
            }
          } else if (clit.key_is_string) {
            std::optional<std::string> parsed_str;
            if (it.key_expr != nullptr) {
              if (const auto* sl = std::get_if<lang::StringLiteralExpr>(&it.key_expr->node);
                  sl != nullptr) {
                parsed_str = sl->value;
              } else if (auto sk =
                             EvalStaticString(*it.key_expr, sidx.value_or(scopes_.size()), fb);
                         sk.has_value()) {
                parsed_str = std::move(*sk);
              }
            }
            if (!parsed_str.has_value()) {
              return std::unexpected(
                  Error::Make(ErrorCode::kElaboration, "unsupported associative array key", loc));
            }
            clit.assoc_str_keys.emplace_back(std::move(*parsed_str));
          } else {
            std::optional<int64_t> parsed_key;
            if (it.key && !it.key->empty()) {
              int64_t k = 0;
              const char* end = it.key->data() + it.key->size();
              const auto res = std::from_chars(it.key->data(), end, k);
              if (res.ec == std::errc{} && res.ptr == end) {
                parsed_key = k;
              }
            }
            const size_t eval_sidx = sidx.value_or(scopes_.size());
            if (!parsed_key && it.key_expr != nullptr) {
              if (auto ev = EvalStaticI64(*it.key_expr, eval_sidx, fb); ev.has_value()) {
                parsed_key = *ev;
              }
            }
            if (!parsed_key && it.key && !it.key->empty()) {
              if (auto lv = Logic4::ParseSvLiteral(*it.key); lv.has_value() && lv->IsKnown()) {
                if (auto u = lv->Resize(64u, lv->IsSigned()).ToU64(); u.has_value()) {
                  parsed_key = static_cast<int64_t>(*u);
                }
              } else {
                lang::IdentExpr tmp_id;
                const size_t sep = it.key->rfind("::");
                if (sep != std::string::npos) {
                  tmp_id.package_scope = it.key->substr(0, sep);
                  tmp_id.name = it.key->substr(sep + 2u);
                } else {
                  tmp_id.name = *it.key;
                }
                lang::Expr tmp_e{.node = std::move(tmp_id), .loc = loc};
                if (auto ev = EvalStaticI64(tmp_e, eval_sidx, fb); ev.has_value()) {
                  parsed_key = *ev;
                } else if (sep == std::string::npos) {
                  auto find_enum = [&](const auto& td_map) {
                    for (const auto& [_, trt] : td_map) {
                      for (const auto& [ename, eval] : trt.enum_members) {
                        if (ename == *it.key && eval.IsKnown()) {
                          if (auto u = eval.Resize(64u, eval.IsSigned()).ToU64(); u.has_value()) {
                            parsed_key = static_cast<int64_t>(*u);
                            return true;
                          }
                        }
                      }
                    }
                    return false;
                  };
                  if (!find_enum(block_typedefs_) && current_class_.IsValid()) {
                    ClassId walk = current_class_;
                    for (uint32_t g = 0u;
                         g < 32u && walk.IsValid() && walk.Index() < design_.classes.size();
                         ++g, walk = design_.classes[walk.Index()].base_class) {
                      if (walk.Index() < class_param_envs_.size() &&
                          find_enum(class_param_envs_[walk.Index()].typedefs)) {
                        break;
                      }
                    }
                  }
                }
              }
            }
            if (!parsed_key) {
              return std::unexpected(
                  Error::Make(ErrorCode::kElaboration, "unsupported associative array key", loc));
            }
            clit.assoc_keys.emplace_back(*parsed_key);
          }
        }
        SVPP_RETURN_IF_ERROR(append(*it.value));
      }
    }
  } else {
    clit.is_concat = true;
    for (const auto& element : std::get<lang::ConcatExpr>(expr.node).elements) {
      SVPP_RETURN_IF_ERROR(append(*element));
    }
  }
  return std::make_unique<ir::IrExpr>(
      ir::IrExpr{.node = std::make_unique<ir::CollectionLitIrExpr>(std::move(clit)), .loc = loc});
}

}  // namespace svpp::frontend::detail
