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
                                          std::optional<size_t> sidx) {
  if (stream.slice_type) {
    return ResolveDataTypeFull(*stream.slice_type, sidx).width;
  }
  if (!stream.slice_expr) {
    return 1u;
  }
  const auto& size = *stream.slice_expr;
  if (const auto* name = std::get_if<lang::IdentExpr>(&size.node)) {
    if (const auto it = block_typedefs_.find(name->name); it != block_typedefs_.end()) {
      return it->second.width;
    }
    if (current_class_.IsValid()) {
      ClassId walk = current_class_;
      for (uint32_t guard = 0; guard < 32u && walk.IsValid(); ++guard) {
        if (walk.Index() < class_param_envs_.size()) {
          const ClassParamEnv& penv = class_param_envs_[walk.Index()];
          if (const auto tpit = penv.type_params.find(name->name); tpit != penv.type_params.end()) {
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
    if (sidx) {
      if (const auto* td = scopes_[*sidx].elab->FindTypedef(name->name); td != nullptr) {
        return td->width;
      }
    }
  }
  const auto value = EvalStaticI64(size, sidx.value_or(0));
  if (!value || *value <= 0 || !std::in_range<uint32_t>(*value)) {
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
std::optional<uint64_t> FixedStreamBits(const ir::SimDesign& design, const ir::IrExpr& expr) {
  if (const auto* signal = std::get_if<ir::SignalReadExpr>(&expr.node)) {
    const auto& sig = design.signals[signal->signal.Index()];
    if (sig.hvl_kind == ir::HvlKind::kNone)
      return sig.width;
  } else if (const auto* top_local = std::get_if<ir::LocalReadExpr>(&expr.node)) {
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
      if (const auto bits = FixedStreamBits(design, *part)) {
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
      } else if (const auto* local = std::get_if<ir::LocalReadExpr>(&item.expr->node)) {
        width += local->width;
      } else if (auto bits = FixedStreamBits(design, *item.expr)) {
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

Status Lowerer::CheckStreamAssignment(const ir::IrLvalue& lhs, const ir::IrExpr& rhs) const {
  // §11.4.14.3 permits padding a packed result and discarding surplus source
  // bits on unpack. The converse cases lose data or leave destinations unfilled.
  const bool unpack = std::holds_alternative<ir::StreamLval>(lhs.target);
  if (!unpack &&
      (!std::holds_alternative<ir::StreamIrExpr>(rhs.node) || lhs.hvl_kind != ir::HvlKind::kNone))
    return OkStatus();
  // Object fields can carry a handle-sized placeholder until the receiver
  // is resolved. Only compare statically known packed destination widths.
  if (const auto* targets = std::get_if<ir::StreamLval>(&lhs.target)) {
    for (const auto& item : targets->items) {
      if (item.hvl_kind != ir::HvlKind::kNone ||
          (item.lval && std::holds_alternative<ir::ObjFieldLval>(item.lval->target))) {
        return OkStatus();
      }
    }
  } else if (std::holds_alternative<ir::ObjFieldLval>(lhs.target)) {
    return OkStatus();
  }
  const auto bits = FixedStreamBits(design_, rhs);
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
  SVPP_RETURN_IF_ERROR(CheckStreamAssignment(lhs, *rhs));
  init.body = std::make_unique<ir::IrStmt>(ir::IrStmt{
      .node = ir::AssignIrStmt{.lhs = std::move(lhs), .rhs = std::move(rhs)}, .loc = lv.loc});
  static_stream_inits_.push_back(std::move(init));
  return OkStatus();
}

Result<ir::IrExprPtr> Lowerer::LowerStreamExpr(const lang::StreamExpr& se,
                                               std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                               const std::string& pkg_ctx, SourceLoc loc) {
  ir::StreamIrExpr ir_se;
  ir_se.is_left = se.is_left;
  SVPP_ASSIGN_OR_RETURN(ir_se.slice_size, StreamSliceSize(se, sidx));
  auto fill_hvl = [&](ir::StreamIrItem& item, ir::HvlKind hk, uint32_t ew, bool estr) {
    if (hk == ir::HvlKind::kQueue || hk == ir::HvlKind::kDynArray || hk == ir::HvlKind::kString) {
      item.hvl_kind = hk;
      item.elem_width = ew;
      item.elem_is_string = estr;
    }
  };
  for (const lang::ExprPtr& el : se.elements) {
    ir::StreamIrItem item;
    if (const auto* id = std::get_if<lang::IdentExpr>(&el->node);
        id && id->package_scope.empty() && id->scope_chain.empty()) {
      if (sidx) {
        if (const auto aid = LookupFrameArray(*sidx, id->name, fb)) {
          item.fixed_array = *aid;
          item.elem_width = design_.arrays[aid->Index()].elem_width;
          ir_se.items.push_back(std::move(item));
          continue;
        }
      }
      if (fb)
        if (const auto lit = fb->slot_by_name.find(id->name); lit != fb->slot_by_name.end()) {
          const auto& lm = (*fb->slots)[lit->second];
          fill_hvl(item, lm.hvl_kind, lm.hvl_elem_width, lm.hvl_elem_is_string);
        }
      if (item.hvl_kind == ir::HvlKind::kNone && sidx)
        if (const auto sig = LookupScopeSignal(*sidx, id->name)) {
          const auto& s = design_.signals[sig->Index()];
          fill_hvl(item, s.hvl_kind, s.hvl_elem_width, s.hvl_elem_is_string);
        }
      if (item.hvl_kind == ir::HvlKind::kNone && current_class_.IsValid()) {
        const auto& cdef = design_.classes[current_class_.Index()];
        if (const auto fit = cdef.field_index.find(id->name); fit != cdef.field_index.end()) {
          const auto& fm = cdef.fields[fit->second];
          fill_hvl(item, fm.hvl_kind, fm.elem_width, fm.hvl_elem_is_string);
        }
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
  SVPP_ASSIGN_OR_RETURN(slv.slice_size, StreamSliceSize(se, sidx));
  auto fill_hvl = [&](ir::StreamLvalItem& item, ir::HvlKind hk, uint32_t ew, bool esg, bool estr) {
    if (hk == ir::HvlKind::kQueue || hk == ir::HvlKind::kDynArray) {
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
    if (const auto* id = std::get_if<lang::IdentExpr>(&el->node);
        id && id->package_scope.empty() && id->scope_chain.empty()) {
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
      if (fb)
        if (const auto lit = fb->slot_by_name.find(id->name); lit != fb->slot_by_name.end()) {
          const auto& lm = (*fb->slots)[lit->second];
          fill_hvl(item, lm.hvl_kind, lm.hvl_elem_width, lm.hvl_elem_signed, lm.hvl_elem_is_string);
        }
      if (item.hvl_kind == ir::HvlKind::kNone && sidx)
        if (const auto sig = LookupScopeSignal(*sidx, id->name)) {
          const auto& s = design_.signals[sig->Index()];
          fill_hvl(item, s.hvl_kind, s.hvl_elem_width, s.hvl_elem_signed, s.hvl_elem_is_string);
        }
      if (item.hvl_kind == ir::HvlKind::kNone && current_class_.IsValid()) {
        const auto& cdef = design_.classes[current_class_.Index()];
        if (const auto fit = cdef.field_index.find(id->name); fit != cdef.field_index.end()) {
          const auto& fm = cdef.fields[fit->second];
          fill_hvl(item, fm.hvl_kind, fm.elem_width, fm.elem_signed, fm.hvl_elem_is_string);
        }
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
  return ir::IrLvalue{
      .target = std::move(slv), .width = std::max<uint32_t>(1u, total_w), .is_signed = false};
}

std::optional<Result<ir::IrExprPtr>> Lowerer::TryLowerBitsCall(const lang::CallExpr& call,
                                                               std::optional<size_t> sidx,
                                                               LocalFrameBuilder* fb,
                                                               const std::string& pkg_ctx,
                                                               SourceLoc loc) {
  (void)pkg_ctx;
  if (call.args.size() != 1u || call.args[0] == nullptr) {
    return std::nullopt;
  }
  const lang::Expr& arg = *call.args[0];
  if (const auto* ta = std::get_if<lang::TypeArgExpr>(&arg.node);
      ta != nullptr && ta->type != nullptr) {
    const lang::ResolvedType rt = ResolveDataTypeFull(*ta->type, sidx);
    return std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::ConstExpr{.value = Logic4::FromU64(32u, rt.width, true)},
        .loc = loc,
    });
  }
  if (const auto* id = std::get_if<lang::IdentExpr>(&arg.node); id != nullptr) {
    if (const auto bit = block_typedefs_.find(id->name); bit != block_typedefs_.end()) {
      return std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::ConstExpr{.value = Logic4::FromU64(32u, bit->second.width, true)},
          .loc = loc,
      });
    }
    if (current_class_.IsValid() && current_class_.Index() < class_param_envs_.size()) {
      const auto& penv = class_param_envs_[current_class_.Index()];
      if (const auto tpit = penv.type_params.find(id->name); tpit != penv.type_params.end()) {
        return std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::ConstExpr{.value = Logic4::FromU64(32u, tpit->second.width, true)},
            .loc = loc,
        });
      }
      if (const auto tdit = penv.typedefs.find(id->name); tdit != penv.typedefs.end()) {
        return std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::ConstExpr{.value = Logic4::FromU64(32u, tdit->second.width, true)},
            .loc = loc,
        });
      }
    }
    std::string target_pkg = id->package_scope;
    if (target_pkg.empty()) {
      target_pkg = pkg_ctx;
    }
    if (target_pkg.empty() && current_class_.IsValid() &&
        current_class_.Index() < class_pkg_by_id_.size()) {
      target_pkg = class_pkg_by_id_[current_class_.Index()];
    }
    auto search_pkg_typedef =
        [&](const std::string& pname) -> std::optional<Result<ir::IrExprPtr>> {
      if (const auto ptit = elab_.package_typedefs.find(pname);
          ptit != elab_.package_typedefs.end()) {
        if (const auto tit = ptit->second.find(id->name); tit != ptit->second.end()) {
          return std::make_unique<ir::IrExpr>(ir::IrExpr{
              .node = ir::ConstExpr{.value = Logic4::FromU64(32u, tit->second.width, true)},
              .loc = loc,
          });
        }
      }
      if (const auto pit = elab_.packages.find(pname); pit != elab_.packages.end()) {
        for (const lang::ModuleItem& pitem : pit->second->items) {
          if (const auto* td = std::get_if<lang::TypedefDecl>(&pitem.node);
              td != nullptr && td->name == id->name) {
            const lang::ResolvedType rt = ResolveDataTypeFull(td->type, sidx);
            return std::make_unique<ir::IrExpr>(ir::IrExpr{
                .node = ir::ConstExpr{.value = Logic4::FromU64(32u, rt.width, true)},
                .loc = loc,
            });
          }
        }
      }
      return std::nullopt;
    };
    if (!target_pkg.empty()) {
      if (auto found = search_pkg_typedef(target_pkg); found.has_value()) {
        return found;
      }
      if (const auto pit = elab_.packages.find(target_pkg);
          pit != elab_.packages.end() && pit->second != nullptr) {
        for (const lang::ModuleItem& pitem : pit->second->items) {
          if (const auto* imp = std::get_if<lang::ImportDecl>(&pitem.node);
              imp != nullptr && (imp->symbol_name == "*" || imp->symbol_name == id->name)) {
            if (auto found = search_pkg_typedef(imp->package_name); found.has_value()) {
              return found;
            }
          }
        }
      }
    }
    if (id->package_scope.empty()) {
      for (const lang::ImportDecl& imp : elab_.unit_imports) {
        if (imp.symbol_name == "*" || imp.symbol_name == id->name) {
          if (auto found = search_pkg_typedef(imp.package_name); found.has_value()) {
            return found;
          }
        }
      }
    }
    if (sidx.has_value()) {
      if (const auto* td = scopes_[*sidx].elab->FindTypedef(id->name); td != nullptr) {
        return std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::ConstExpr{.value = Logic4::FromU64(32u, td->width, true)},
            .loc = loc,
        });
      }
      if (const auto aid = LookupFrameArray(*sidx, id->name, fb); aid.has_value()) {
        const ir::SimArray& arr = design_.arrays[aid->Index()];
        return std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::ConstExpr{.value = Logic4::FromU64(
                                      32u, static_cast<uint64_t>(arr.total_elems) * arr.elem_width,
                                      true)},
            .loc = loc,
        });
      }
    }
  }
  return std::nullopt;
}

bool Lowerer::IsCollectionLiteral(const lang::Expr& expr, ir::HvlKind kind) {
  if (kind == ir::HvlKind::kAssocArray) {
    return std::holds_alternative<lang::AssignPatternExpr>(expr.node);
  }
  return (kind == ir::HvlKind::kQueue || kind == ir::HvlKind::kDynArray) &&
         (std::holds_alternative<lang::AssignPatternExpr>(expr.node) ||
          std::holds_alternative<lang::ConcatExpr>(expr.node));
}

Result<ir::IrExprPtr> Lowerer::LowerCollectionLiteral(const lang::Expr& expr,
                                                      const ir::IrLvalue& lhs,
                                                      std::optional<size_t> sidx,
                                                      LocalFrameBuilder* fb,
                                                      const std::string& pkg_ctx, SourceLoc loc) {
  ir::CollectionLitIrExpr clit;
  clit.kind = lhs.hvl_kind;
  clit.elem_width = 32;
  clit.elem_signed = true;
  const lang::ResolvedType* raw_elem_type = nullptr;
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
    if (sidx.has_value() && *sidx < scopes_.size()) {
      if (const auto it = scopes_[*sidx].signal_types.find(s.name);
          it != scopes_[*sidx].signal_types.end())
        return &it->second;
    }
    if (fb != nullptr) {
      if (const auto it = fb->static_types.find(s.name); it != fb->static_types.end())
        return &it->second;
    }
    return nullptr;
  };
  if (const auto* sl = std::get_if<ir::SignalLval>(&lhs.target); sl != nullptr) {
    const ir::SimSignal& s = design_.signals[sl->signal.Index()];
    clit.elem_width = s.hvl_elem_width;
    clit.elem_signed = s.hvl_elem_signed;
    clit.elem_is_string = s.hvl_elem_is_string;
    clit.key_is_string = s.hvl_key_is_string;
    if (s.hvl_elem_kind == ir::HvlKind::kNone)
      raw_elem_type = lookup_sig_type(s);
  } else if (const auto* ll = std::get_if<ir::LocalLval>(&lhs.target);
             ll != nullptr && fb != nullptr && ll->slot < fb->slots->size()) {
    const ir::LocalSlotMeta& lm = (*fb->slots)[ll->slot];
    clit.elem_width = lm.hvl_elem_width;
    clit.elem_signed = lm.hvl_elem_signed;
    clit.elem_is_string = lm.hvl_elem_is_string;
    clit.key_is_string = lm.hvl_key_is_string;
    if (lm.hvl_elem_kind == ir::HvlKind::kNone) {
      if (const auto it = fb->type_by_name.find(lm.name); it != fb->type_by_name.end())
        raw_elem_type = &it->second;
    }
  } else if (const auto* field = std::get_if<ir::ObjFieldLval>(&lhs.target)) {
    const ClassId owner = resolve_owner(*field->obj_expr);
    const ir::ClassFieldMeta* meta = nullptr;
    if (owner.IsValid() && owner.Index() < design_.classes.size()) {
      const auto& cls = design_.classes[owner.Index()];
      if (const auto it = cls.field_index.find(field->field_name); it != cls.field_index.end())
        meta = &cls.fields[it->second];
    }
    if (meta != nullptr) {
      clit.elem_width = meta->elem_width;
      clit.elem_signed = meta->elem_signed;
      clit.elem_is_string = meta->hvl_elem_is_string;
      clit.key_is_string = meta->hvl_key_is_string;
      if (meta->hvl_elem_kind == ir::HvlKind::kNone && owner.Index() < class_field_types_.size()) {
        if (const auto it = class_field_types_[owner.Index()].find(field->field_name);
            it != class_field_types_[owner.Index()].end())
          raw_elem_type = &it->second;
      }
    } else if (lhs.hvl_kind == ir::HvlKind::kQueue &&
               std::holds_alternative<lang::ConcatExpr>(expr.node)) {
      return LowerExpr(expr, sidx, fb, nullptr, pkg_ctx);
    }
  } else if (const auto* hidx = std::get_if<ir::HvlIndexLval>(&lhs.target); hidx != nullptr) {
    if (hidx->handle_sig.IsValid()) {
      const ir::SimSignal& s = design_.signals[hidx->handle_sig.Index()];
      clit.elem_width = s.hvl_elem_width;
      clit.elem_signed = s.hvl_elem_signed;
      clit.elem_is_string = s.hvl_elem_is_string;
      raw_elem_type = lookup_sig_type(s);
    } else if (hidx->local_slot.has_value() && fb != nullptr &&
               *hidx->local_slot < fb->slots->size()) {
      const ir::LocalSlotMeta& lm = (*fb->slots)[*hidx->local_slot];
      clit.elem_width = lm.hvl_elem_width;
      clit.elem_signed = lm.hvl_elem_signed;
      clit.elem_is_string = lm.hvl_elem_is_string;
      if (const auto it = fb->type_by_name.find(lm.name); it != fb->type_by_name.end())
        raw_elem_type = &it->second;
    } else if (hidx->handle_expr != nullptr) {
      if (const auto* of = std::get_if<ir::ObjFieldReadIrExpr>(&hidx->handle_expr->node)) {
        const ClassId owner = resolve_owner(*of->obj_expr);
        if (owner.IsValid() && owner.Index() < design_.classes.size()) {
          const auto& cls = design_.classes[owner.Index()];
          if (const auto it = cls.field_index.find(of->field_name); it != cls.field_index.end()) {
            const ir::ClassFieldMeta& meta = cls.fields[it->second];
            clit.elem_width = meta.elem_width;
            clit.elem_signed = meta.elem_signed;
            clit.elem_is_string = meta.hvl_elem_is_string;
            if (owner.Index() < class_field_types_.size()) {
              if (const auto ft = class_field_types_[owner.Index()].find(of->field_name);
                  ft != class_field_types_[owner.Index()].end())
                raw_elem_type = &ft->second;
            }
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
  }
  auto append = [&](const lang::Expr& element) -> Status {
    const auto* ep = std::get_if<lang::AssignPatternExpr>(&element.node);
    const lang::ResolvedType* eh = (ep != nullptr && !ep->items.empty()) ? elem_hint : nullptr;
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ev, LowerExpr(element, sidx, fb, eh, pkg_ctx));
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
            clit.assoc_keys.emplace_back();
          } else if (clit.key_is_string) {
            return std::unexpected(
                Error::Make(ErrorCode::kElaboration, "unsupported associative array key", loc));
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
  return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(clit), .loc = loc});
}

void NormalizeMatchesCaseGuardTokens(lang::PreprocessOutput& pp_out) {
  using K = lang::TokenKind;
  auto& toks = pp_out.tokens;
  struct CaseFrame {
    bool is_matches = false;
    bool expecting_arm = false;
    int begin_depth = 0;
  };
  std::vector<CaseFrame> stack;
  for (size_t i = 0; i < toks.size(); ++i) {
    const K k = toks[i].kind;
    if (k == K::kKwCase || k == K::kKwCasex || k == K::kKwCasez) {
      // Scan past `(<selector>)` to check for `matches`.
      size_t j = i + 1u;
      if (j < toks.size() && toks[j].Is(K::kLParen)) {
        int pdepth = 1;
        ++j;
        while (j < toks.size() && pdepth > 0) {
          if (toks[j].Is(K::kLParen)) {
            ++pdepth;
          } else if (toks[j].Is(K::kRParen)) {
            --pdepth;
          }
          ++j;
        }
      }
      const bool is_m = (j < toks.size() && toks[j].Is(K::kKwMatches));
      stack.push_back(CaseFrame{.is_matches = is_m, .expecting_arm = is_m, .begin_depth = 0});
      if (is_m) {
        i = j;
      }
      continue;
    }
    if (stack.empty()) {
      continue;
    }
    if (k == K::kKwEndcase) {
      stack.pop_back();
      if (!stack.empty() && stack.back().is_matches && stack.back().begin_depth == 0) {
        stack.back().expecting_arm = true;
      }
      continue;
    }
    CaseFrame& top = stack.back();
    if (!top.is_matches) {
      continue;
    }
    if (top.expecting_arm) {
      if (k == K::kKwDefault) {
        size_t j = i + 1u;
        if (j < toks.size() && toks[j].Is(K::kColon)) {
          i = j;
        }
        top.expecting_arm = false;
        continue;
      }
      if (k == K::kKwTagged) {
        int pdepth = 0;
        int bdepth = 0;
        int kdepth = 0;
        for (size_t j = i + 1u; j < toks.size(); ++j) {
          const K tk = toks[j].kind;
          if (tk == K::kLParen) {
            ++pdepth;
          } else if (tk == K::kRParen) {
            --pdepth;
          } else if (tk == K::kLBrace || tk == K::kTickLBrace) {
            ++bdepth;
          } else if (tk == K::kRBrace) {
            --bdepth;
          } else if (tk == K::kLBracket) {
            ++kdepth;
          } else if (tk == K::kRBracket) {
            --kdepth;
          } else if (pdepth == 0 && bdepth == 0 && kdepth == 0) {
            if (tk == K::kAmpAmp && toks[j].text == "&&&") {
              toks[j].kind = K::kComma;
              toks[j].text = ",";
            } else if (tk == K::kColon) {
              i = j;
              top.expecting_arm = false;
              break;
            } else if (tk == K::kKwEndcase) {
              break;
            }
          }
        }
        continue;
      }
    } else {
      if (k == K::kKwBegin || k == K::kKwFork) {
        ++top.begin_depth;
      } else if (k == K::kKwEnd || k == K::kKwJoin || k == K::kKwJoinAny || k == K::kKwJoinNone) {
        if (top.begin_depth > 0) {
          --top.begin_depth;
        }
        if (top.begin_depth == 0 && (i + 1u >= toks.size() || !toks[i + 1u].Is(K::kKwElse))) {
          top.expecting_arm = true;
        }
      } else if (top.begin_depth == 0 && k == K::kSemicolon) {
        if (i + 1u >= toks.size() || !toks[i + 1u].Is(K::kKwElse)) {
          top.expecting_arm = true;
        }
      } else if (top.begin_depth == 0 && k == K::kLParen) {
        // Skip balanced parenthesized conditions/headers (`if (...)`, `for (...;...;...)`).
        int pdepth = 1;
        while (i + 1u < toks.size() && pdepth > 0) {
          ++i;
          if (toks[i].Is(K::kLParen)) {
            ++pdepth;
          } else if (toks[i].Is(K::kRParen)) {
            --pdepth;
          }
        }
      }
    }
  }
}

ir::CUnaryOp MapConstraintUnaryOp(lang::UnaryOp op) noexcept {
  using L = lang::UnaryOp;
  using C = ir::CUnaryOp;
  static constexpr std::pair<L, C> kMap[] = {
      {L::kMinus, C::kMinus},   {L::kBitNot, C::kBitNot},   {L::kLogNot, C::kLogNot},
      {L::kRedAnd, C::kRedAnd}, {L::kRedNand, C::kRedNand}, {L::kRedOr, C::kRedOr},
      {L::kRedNor, C::kRedNor}, {L::kRedXor, C::kRedXor},   {L::kRedXnor, C::kRedXnor},
  };
  for (const auto& [l, c] : kMap)
    if (l == op)
      return c;
  return C::kPlus;
}

ir::CBinaryOp MapConstraintBinaryOp(lang::BinaryOp op) noexcept {
  using L = lang::BinaryOp;
  using C = ir::CBinaryOp;
  static constexpr std::pair<L, C> kMap[] = {
      {L::kSub, C::kSub},       {L::kMul, C::kMul},         {L::kDiv, C::kDiv},
      {L::kMod, C::kMod},       {L::kBitAnd, C::kBitAnd},   {L::kBitOr, C::kBitOr},
      {L::kBitXor, C::kBitXor}, {L::kBitXnor, C::kBitXnor}, {L::kLogAnd, C::kLogAnd},
      {L::kLogOr, C::kLogOr},   {L::kImplies, C::kImplies}, {L::kIff, C::kIff},
      {L::kEq, C::kEq},         {L::kCaseEq, C::kEq},       {L::kWildEq, C::kEq},
      {L::kNeq, C::kNeq},       {L::kCaseNeq, C::kNeq},     {L::kWildNeq, C::kNeq},
      {L::kLt, C::kLt},         {L::kLe, C::kLe},           {L::kGt, C::kGt},
      {L::kGe, C::kGe},         {L::kShl, C::kShl},         {L::kShr, C::kShr},
      {L::kAShl, C::kAShl},     {L::kAShr, C::kAShr},
  };
  for (const auto& [l, c] : kMap)
    if (l == op)
      return c;
  return C::kAdd;
}

}  // namespace svpp::frontend::detail
