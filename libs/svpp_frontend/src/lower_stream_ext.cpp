/**
 * @file lower_stream_ext.cpp
 * @brief IEEE 1800-2023 §11.4.14 streaming operator (`{<<{}}`/`{>>{}}`), `$bits`, collection
 * literals, and extended casts.
 */
#include <fmt/format.h>

#include <algorithm>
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

namespace {

constexpr uint32_t kMaxMarshalFixedArrayElems = 65536u;

[[nodiscard]] ir::HvlKind HvlKindForCallDim(lang::RangeDim::Kind kind) noexcept {
  switch (kind) {
    case lang::RangeDim::Kind::kQueue:
      return ir::HvlKind::kQueue;
    case lang::RangeDim::Kind::kAssociative:
      return ir::HvlKind::kAssocArray;
    case lang::RangeDim::Kind::kDynamic:
    case lang::RangeDim::Kind::kSize:
    case lang::RangeDim::Kind::kRange:
      return ir::HvlKind::kDynArray;
  }
  return ir::HvlKind::kDynArray;
}

}  // namespace

std::optional<lang::ResolvedType> Lowerer::ResolveFormalCollectionArgHint(
    uint32_t sub_id, const PendingSubprogram* callee_ps, size_t arg_idx) {
  if (callee_ps == nullptr) {
    callee_ps = FindSubprogramMeta(sub_id);
  }
  if (callee_ps == nullptr || callee_ps->decl == nullptr ||
      arg_idx >= callee_ps->decl->args.size()) {
    return std::nullopt;
  }
  const std::string callee_pkg =
      !callee_ps->pkg_name.empty()
          ? callee_ps->pkg_name
          : ((callee_ps->owner_class.IsValid() &&
              callee_ps->owner_class.Index() < class_pkg_by_id_.size())
                 ? class_pkg_by_id_[callee_ps->owner_class.Index()]
                 : std::string{});
  const ScopedPkgCtx pkg_guard(current_pkg_ctx_, callee_pkg);
  const ScopedClassCtx cls_guard(current_class_, callee_ps->owner_class);
  const ScopedGenCtx gen_guard(active_gen_ctx_, active_gen_scope_, callee_ps->gen_ctx.get(),
                               callee_ps->scope_idx);
  const ScopedActiveLocalFrame fb_guard(nullptr);
  const ScopedValue td_guard(block_typedefs_,
                             std::unordered_map<std::string, lang::ResolvedType>{});
  std::vector<lang::ImportDecl> callee_imps;
  if (!callee_ps->decl->local_imports.empty()) {
    callee_imps.assign(callee_ps->decl->local_imports.begin(),
                       callee_ps->decl->local_imports.end());
  }
  const ScopedValue imp_guard(active_local_imports_,
                              callee_imps.empty()
                                  ? static_cast<const std::vector<lang::ImportDecl>*>(nullptr)
                                  : &callee_imps);

  const lang::SubprogramArg& farg = callee_ps->decl->args[arg_idx];
  const std::optional<size_t> callee_sidx = callee_ps->scope_idx;
  const size_t eval_sidx = callee_sidx.value_or(scopes_.size());
  lang::ResolvedType rt = ResolveDataTypeFull(farg.type, callee_sidx);

  std::vector<lang::ResolvedUnpackedDim> udims;
  for (const lang::RangeDim& d : farg.unpacked_dims) {
    udims.push_back(ResolveUnpackedRangeDim(d, eval_sidx, nullptr));
  }
  const auto td_res = LookupTypedefUnpackedDimsWithPkg(farg.type, callee_sidx);
  if (td_res.dims != nullptr && !td_res.dims->empty()) {
    if (!td_res.defining_pkg.empty()) {
      const ScopedActiveLocalFrame dim_fb_guard(nullptr);
      const ScopedValue<const std::vector<lang::ImportDecl>*> dim_imp_guard(active_local_imports_,
                                                                            nullptr);
      const ScopedGenCtx dim_gen_guard(active_gen_ctx_, active_gen_scope_, nullptr, std::nullopt);
      const ScopedClassCtx dim_cls_guard(current_class_, ClassId::Invalid());
      const ScopedPkgCtx dim_pkg_guard(current_pkg_ctx_, td_res.defining_pkg);
      for (const lang::RangeDim& d : *td_res.dims) {
        udims.push_back(ResolveUnpackedRangeDim(d, scopes_.size(), nullptr));
      }
    } else {
      for (const lang::RangeDim& d : *td_res.dims) {
        udims.push_back(ResolveUnpackedRangeDim(d, eval_sidx, nullptr));
      }
    }
    if (rt.unpacked_dims.size() > td_res.dims->size()) {
      udims.insert(udims.end(),
                   rt.unpacked_dims.begin() + static_cast<std::ptrdiff_t>(td_res.dims->size()),
                   rt.unpacked_dims.end());
    }
  } else if (!rt.unpacked_dims.empty()) {
    udims.insert(udims.end(), rt.unpacked_dims.begin(), rt.unpacked_dims.end());
  }

  NormalizeUnpackedStructLayout(rt);
  if (udims.empty() && rt.struct_fields.empty()) {
    return std::nullopt;
  }
  rt.unpacked_dims = std::move(udims);
  return rt;
}

Result<ir::IrExprPtr> Lowerer::MaybeMarshalFixedArrayCallArg(uint32_t sub_id,
                                                             const PendingSubprogram* callee_ps,
                                                             size_t arg_idx,
                                                             ir::IrExprPtr lowered_arg,
                                                             SourceLoc loc) {
  if (lowered_arg == nullptr || sub_id >= design_.subprograms.size()) {
    return lowered_arg;
  }
  const ir::SimSubprogram& callee_sub = design_.subprograms[sub_id];
  if (callee_sub.is_dpi_import || arg_idx >= callee_sub.args.size() ||
      callee_sub.args[arg_idx].dir == ir::ArgDir::kRef ||
      callee_sub.args[arg_idx].dir == ir::ArgDir::kOutput) {
    return lowered_arg;
  }
  const auto* ar = std::get_if<ir::ArrayReadExpr>(&lowered_arg->node);
  if (ar == nullptr || !ar->array.IsValid() || ar->array.Index() >= design_.arrays.size()) {
    return lowered_arg;
  }
  const ir::SimArray& arr = design_.arrays[ar->array.Index()];
  if (ar->indices.size() >= arr.dims.size()) {
    return lowered_arg;
  }

  std::vector<ir::HvlKind> formal_dims;
  uint32_t formal_elem_w = 0u;
  bool formal_elem_signed = false;
  bool formal_elem_four_state = arr.elem_four_state;
  if (const auto hint = ResolveFormalCollectionArgHint(sub_id, callee_ps, arg_idx);
      hint.has_value()) {
    formal_elem_w = hint->width;
    formal_elem_signed = hint->is_signed;
    formal_elem_four_state = hint->four_state;
    for (const lang::ResolvedUnpackedDim& d : hint->unpacked_dims) {
      formal_dims.push_back(HvlKindForCallDim(d.kind));
    }
  } else {
    const uint32_t slot = callee_sub.args[arg_idx].local_slot;
    if (slot < callee_sub.locals.size()) {
      const ir::LocalSlotMeta& lm = callee_sub.locals[slot];
      if (lm.hvl_kind == ir::HvlKind::kQueue || lm.hvl_kind == ir::HvlKind::kDynArray) {
        formal_dims.push_back(lm.hvl_kind);
        if (lm.hvl_elem_kind != ir::HvlKind::kNone) {
          formal_dims.push_back(lm.hvl_elem_kind);
        }
        formal_elem_w = lm.hvl_elem_width;
        formal_elem_signed = lm.hvl_elem_signed;
        formal_elem_four_state = lm.hvl_elem_four_state;
      }
    }
  }

  if (formal_dims.empty() ||
      (formal_dims[0] != ir::HvlKind::kQueue && formal_dims[0] != ir::HvlKind::kDynArray)) {
    return lowered_arg;
  }

  const bool use_formal_elem = (formal_elem_w > 0u && arr.hvl_elem_kind == ir::HvlKind::kNone);
  const uint32_t elem_w = use_formal_elem ? formal_elem_w : arr.elem_width;
  const bool elem_sg = use_formal_elem ? formal_elem_signed : arr.elem_signed;
  const bool elem_4s = use_formal_elem ? formal_elem_four_state : arr.elem_four_state;
  const bool needs_two_state_conv =
      (arr.elem_four_state && !formal_elem_four_state && arr.hvl_elem_kind == ir::HvlKind::kNone);

  // Fast path: 1-D fixed unpacked array with matching state domain -> O(1) IR concat splice.
  if (ar->indices.empty() && arr.dims.size() == 1u && !needs_two_state_conv) {
    ir::CollectionLitIrExpr clit;
    clit.kind = formal_dims[0];
    clit.is_concat = true;
    clit.elem_width = elem_w;
    clit.elem_signed = elem_sg;
    clit.elem_four_state = elem_4s;
    clit.elem_is_handle = IsGcTracedHvlKind(arr.hvl_elem_kind);
    clit.elem_handle_offsets = arr.embedded_handle_offsets;
    clit.elems.push_back(std::move(lowered_arg));
    return std::make_unique<ir::IrExpr>(
        ir::IrExpr{.node = std::make_unique<ir::CollectionLitIrExpr>(std::move(clit)), .loc = loc});
  }
  if (needs_two_state_conv && arr.total_elems > 1024u) {
    // Large 4-state->2-state fixed array: defer to O(1)-IR runtime marshaling with ToTwoState().
    return lowered_arg;
  }

  // Constant-prefix / multi-dimensional fixed unpacked array -> nested CollectionLitIrExpr tree.
  std::vector<Logic4> prefix_consts;
  prefix_consts.reserve(ar->indices.size());
  for (const ir::IrExprPtr& idx_e : ar->indices) {
    if (idx_e == nullptr) {
      return lowered_arg;
    }
    const auto* ce = std::get_if<ir::ConstExpr>(&idx_e->node);
    if (ce == nullptr || ce->is_real) {
      // Dynamic prefix index (e.g. `matrix[i]`): defer to runtime marshaling in kernel_sync_call.
      return lowered_arg;
    }
    prefix_consts.push_back(ce->value);
  }

  const size_t start_dim = ar->indices.size();
  uint64_t sub_total = 1u;
  for (size_t d = start_dim; d < arr.dims.size(); ++d) {
    sub_total *= std::max<uint32_t>(1u, arr.dims[d].count);
    if (sub_total > kMaxMarshalFixedArrayElems) {
      return lowered_arg;
    }
  }

  std::vector<int64_t> dyn_path;
  dyn_path.reserve(arr.dims.size() - start_dim);
  const auto build_dim = [&](auto&& self, size_t d) -> ir::IrExprPtr {
    const size_t rel_d = d - start_dim;
    const ir::HvlKind dim_kind =
        (rel_d < formal_dims.size()) ? formal_dims[rel_d] : ir::HvlKind::kDynArray;
    const bool is_leaf = (d + 1u == arr.dims.size());
    const ir::ArrayDimInfo& dim = arr.dims[d];

    ir::CollectionLitIrExpr clit;
    clit.kind = dim_kind;
    if (is_leaf) {
      clit.elem_width = elem_w;
      clit.elem_signed = elem_sg;
      clit.elem_four_state = elem_4s;
      clit.elem_is_handle = IsGcTracedHvlKind(arr.hvl_elem_kind);
      clit.elem_handle_offsets = arr.embedded_handle_offsets;
    } else {
      clit.elem_width = 64u;
      clit.elem_signed = false;
      clit.elem_is_handle = true;
      clit.elem_kind =
          (rel_d + 1u < formal_dims.size()) ? formal_dims[rel_d + 1u] : ir::HvlKind::kDynArray;
    }
    clit.elems.reserve(dim.count);
    const bool asc = (dim.left <= dim.right);
    for (uint32_t k = 0u; k < dim.count; ++k) {
      const int64_t sv_idx =
          asc ? (dim.left + static_cast<int64_t>(k)) : (dim.left - static_cast<int64_t>(k));
      if (!is_leaf) {
        dyn_path.push_back(sv_idx);
        clit.elems.push_back(self(self, d + 1u));
        dyn_path.pop_back();
      } else {
        std::vector<ir::IrExprPtr> idxs;
        idxs.reserve(arr.dims.size());
        for (const Logic4& pv : prefix_consts) {
          idxs.push_back(std::make_unique<ir::IrExpr>(
              ir::IrExpr{.node = ir::ConstExpr{.value = pv}, .loc = loc}));
        }
        for (const int64_t sv_p : dyn_path) {
          idxs.push_back(std::make_unique<ir::IrExpr>(
              ir::IrExpr{.node = ir::ConstExpr{.value = Logic4::FromI64(32u, sv_p, true)},
                         .loc = loc}));
        }
        idxs.push_back(std::make_unique<ir::IrExpr>(
            ir::IrExpr{.node = ir::ConstExpr{.value = Logic4::FromI64(32u, sv_idx, true)},
                       .loc = loc}));
        ir::IrExprPtr elem_e = std::make_unique<ir::IrExpr>(
            ir::IrExpr{.node = ir::ArrayReadExpr{.array = arr.id, .indices = std::move(idxs)},
                       .loc = loc});
        if (needs_two_state_conv) {
          elem_e = std::make_unique<ir::IrExpr>(ir::IrExpr{
              .node = ir::CastIrExpr{.target_width = elem_w,
                                     .target_signed = elem_sg,
                                     .to_two_state = true,
                                     .operand = std::move(elem_e)},
              .loc = loc});
        }
        clit.elems.push_back(std::move(elem_e));
      }
    }
    return std::make_unique<ir::IrExpr>(
        ir::IrExpr{.node = std::make_unique<ir::CollectionLitIrExpr>(std::move(clit)), .loc = loc});
  };
  return build_dim(build_dim, start_dim);
}

}  // namespace svpp::frontend::detail
