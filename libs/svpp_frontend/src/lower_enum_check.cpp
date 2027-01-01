/**
 * @file lower_enum_check.cpp
 * @brief IEEE 1800-2023 §6.19 enumeration declaration, base-width, and strong type-assignment
 * validation.
 */
#include <fmt/format.h>

#include <algorithm>
#include <cstddef>
#include <unordered_set>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {
namespace {

// §6.19 needs both the written literal (sizing before conversion) and the
// elaborated constant (parameters, concatenations and replications included).
Status CheckEnumType(const lang::DataType& type, const lang::ResolvedType& resolved) {
  const uint32_t elem_w =
      (resolved.packed_elem_width != 0u) ? resolved.packed_elem_width : resolved.width;
  bool previous_unknown = false;
  size_t index = 0;
  for (const auto& member : type.enum_members) {
    if (member.value) {
      if (const auto* lit = std::get_if<lang::IntLiteralExpr>(&member.value->node)) {
        // IntLiteralExpr preserves the token. Neither 'hA nor '0 has an explicit size.
        const auto tick = lit->raw.find('\'');
        if (tick != std::string::npos && tick != 0) {
          if (const auto value = Logic4::ParseSvLiteral(lit->raw);
              value && value->Width() != elem_w) {
            return std::unexpected(Error::Make(
                ErrorCode::kElaboration,
                fmt::format("enum member '{}' has a {}-bit literal but its base type is {} bits "
                            "(IEEE 1800 §6.19)",
                            member.name, value->Width(), elem_w),
                member.value->loc));
          }
        }
      }
    } else if (previous_unknown) {
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration,
          fmt::format("enum member '{}' requires an explicit value after X/Z (IEEE 1800 §6.19)",
                      member.name),
          member.loc));
    }

    // Expanded ranges occupy multiple entries. Resynchronize at the next
    // named declaration instead of treating all later values as shifted.
    if (!member.range_start) {
      while (index < resolved.enum_members.size() &&
             resolved.enum_members[index].first != member.name)
        ++index;
    }
    if (index == resolved.enum_members.size()) {
      break;
    }
    previous_unknown = !resolved.enum_members[index++].second.IsKnown();
    if (previous_unknown && !resolved.four_state) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration,
                      fmt::format("two-state enum member '{}' cannot contain X/Z (IEEE 1800 §6.19)",
                                  member.name),
                      member.loc));
    }
  }
  return OkStatus();
}

Status CheckTypedefs(std::span<const lang::ModuleItem> items,
                     const std::unordered_map<std::string, lang::ResolvedType>& types) {
  for (const auto& item : items) {
    const auto* td = std::get_if<lang::TypedefDecl>(&item.node);
    if (!td || td->type.kind != lang::BaseTypeKind::kEnum) {
      continue;
    }
    if (const auto it = types.find(td->name); it != types.end()) {
      SVPP_RETURN_IF_ERROR(CheckEnumType(td->type, it->second));
    }
  }
  return OkStatus();
}

}  // namespace

void Lowerer::BindLocalEnumLiterals(const lang::ResolvedType& type, LocalFrameBuilder* fb) {
  if (fb == nullptr || type.kind != lang::BaseTypeKind::kEnum || type.enum_members.empty()) {
    return;
  }
  (void)RegisterEnumType(type);
  for (const auto& [mname, mval] : type.enum_members) {
    fb->EraseAllLocalBindings(mname);
    Logic4 val = mval.Resize(std::max<uint32_t>(1u, type.width), type.is_signed);
    if (!type.four_state) {
      val = val.ToTwoState();
    }
    fb->SetLocalValParam(mname, std::move(val));
  }
}

Status Lowerer::BindBlockLocalTypedefs(std::span<const std::unique_ptr<lang::TypedefDecl>> tds,
                                       std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                       bool check_enum) {
  const size_t eval_sidx = sidx.value_or(scopes_.size());
  for (const auto& td : tds) {
    if (td == nullptr || td->name.empty()) {
      continue;
    }
    auto type = ResolveDataTypeFull(td->type, sidx);
    if (!td->unpacked_dims.empty()) {
      std::vector<lang::ResolvedUnpackedDim> td_udims;
      td_udims.reserve(td->unpacked_dims.size() + type.unpacked_dims.size());
      for (const lang::RangeDim& ud : td->unpacked_dims) {
        if (ud.kind == lang::RangeDim::Kind::kQueue || ud.kind == lang::RangeDim::Kind::kDynamic ||
            ud.kind == lang::RangeDim::Kind::kAssociative) {
          td_udims.push_back(
              lang::ResolvedUnpackedDim{.kind = ud.kind, .assoc_key_type = ud.assoc_key_type});
        } else if (ud.kind == lang::RangeDim::Kind::kSize && ud.msb != nullptr) {
          if (const auto n = EvalStaticI64(*ud.msb, eval_sidx, fb); n.has_value() && *n > 0) {
            const auto cnt = static_cast<uint32_t>(std::min<int64_t>(*n, 67'108'864));
            td_udims.push_back(lang::ResolvedUnpackedDim{
                .kind = ud.kind, .left = 0, .right = static_cast<int32_t>(cnt - 1u), .count = cnt});
          }
        } else if (ud.kind == lang::RangeDim::Kind::kRange && ud.msb != nullptr &&
                   ud.lsb != nullptr) {
          const auto l = EvalStaticI64(*ud.msb, eval_sidx, fb);
          const auto r = EvalStaticI64(*ud.lsb, eval_sidx, fb);
          if (l.has_value() && r.has_value()) {
            const uint64_t diff = (*l >= *r)
                                      ? (static_cast<uint64_t>(*l) - static_cast<uint64_t>(*r))
                                      : (static_cast<uint64_t>(*r) - static_cast<uint64_t>(*l));
            const auto cnt = static_cast<uint32_t>(std::min<uint64_t>(diff, 67'108'863u) + 1u);
            td_udims.push_back(lang::ResolvedUnpackedDim{.kind = ud.kind,
                                                         .left = static_cast<int32_t>(*l),
                                                         .right = static_cast<int32_t>(*r),
                                                         .count = cnt});
          }
        }
      }
      td_udims.insert(td_udims.end(), type.unpacked_dims.begin(), type.unpacked_dims.end());
      type.unpacked_dims = std::move(td_udims);
    }
    if (check_enum) {
      SVPP_RETURN_IF_ERROR(CheckLocalEnum(td->type, type, nullptr, sidx, fb));
    }
    BindLocalEnumLiterals(type, fb);
    block_typedefs_.insert_or_assign(td->name, std::move(type));
    block_typedef_asts_.insert_or_assign(td->name, &td->type);
  }
  return OkStatus();
}

Status Lowerer::CheckEnumDeclarations(std::span<const lang::ModuleItem> unit_items) const {
  std::unordered_set<const lang::UnitScopeTables*> checked_units;
  std::unordered_set<const lang::CanonicalInstanceBody*> checked_fallback_bodies;
  if (elab_.unit_scope != nullptr && checked_units.insert(elab_.unit_scope.get()).second) {
    SVPP_RETURN_IF_ERROR(CheckTypedefs(unit_items, elab_.unit_scope->typedefs));
  }
  for (size_t sidx = 0; sidx < scopes_.size(); ++sidx) {
    const lang::ElaboratedInstance* inst = scopes_[sidx].elab;
    if (inst == nullptr) {
      continue;
    }
    if (const lang::UnitScopeTables* us = inst->UnitScope(); us != nullptr) {
      if (checked_units.insert(us).second) {
        SVPP_RETURN_IF_ERROR(CheckTypedefs(unit_items, us->typedefs));
      }
    } else if (elab_.unit_scope == nullptr &&
               checked_fallback_bodies.insert(&inst->Body()).second) {
      SVPP_RETURN_IF_ERROR(CheckTypedefs(unit_items, inst->Typedefs()));
    }
  }
  for (const auto& [name, pkg] : elab_.packages) {
    if (const auto types = elab_.package_typedefs.find(name);
        pkg && types != elab_.package_typedefs.end()) {
      SVPP_RETURN_IF_ERROR(CheckTypedefs(pkg->items, types->second));
    }
  }
  std::unordered_map<const lang::CanonicalInstanceBody*, bool> body_has_enum_init;
  for (size_t sidx = 0; sidx < scopes_.size(); ++sidx) {
    const auto& scope = *scopes_[sidx].elab;
    if (!scope.decl) {
      continue;
    }
    const lang::CanonicalInstanceBody* body = &scope.Body();
    const auto& scope_signals = scope.Signals();
    auto [bit, first_body] = body_has_enum_init.emplace(body, false);
    if (first_body) {
      SVPP_RETURN_IF_ERROR(CheckTypedefs(scope.decl->items, scope.Typedefs()));
      for (const auto& item : scope.decl->items) {
        const auto* decl = std::get_if<lang::VarDecl>(&item.node);
        if (!decl || decl->type.kind != lang::BaseTypeKind::kEnum) {
          continue;
        }
        if (const auto it =
                std::ranges::find(scope_signals, decl->name, &lang::ElaboratedSignal::name);
            it != scope_signals.end()) {
          SVPP_RETURN_IF_ERROR(CheckEnumType(decl->type, it->type));
        }
      }
      for (const auto& sig : scope_signals) {
        if (sig.init_expr && sig.type.kind == lang::BaseTypeKind::kEnum &&
            !sig.type.enum_members.empty() && sig.type.packed_elem_width == 0u &&
            sig.unpacked_dims.empty()) {
          bit->second = true;
          break;
        }
      }
    }
    if (!bit->second) {
      continue;
    }
    for (const auto& sig : scope_signals) {
      if (!sig.init_expr || sig.type.kind != lang::BaseTypeKind::kEnum ||
          sig.type.enum_members.empty() || sig.type.packed_elem_width != 0u ||
          !sig.unpacked_dims.empty()) {
        continue;
      }
      if (const auto id = LookupScopeSignal(sidx, sig.name)) {
        ir::IrLvalue target{.target = ir::SignalLval{.signal = *id},
                            .enum_id = design_.signals[id->Index()].enum_id};
        SVPP_RETURN_IF_ERROR(CheckEnumAssignment(target, *sig.init_expr, false, sidx, nullptr));
      }
    }
  }
  return OkStatus();
}

Status Lowerer::CheckLocalEnum(const lang::DataType& type, const lang::ResolvedType& resolved,
                               const lang::Expr* init, std::optional<size_t> sidx,
                               const LocalFrameBuilder* fb) {
  if (type.kind == lang::BaseTypeKind::kEnum) {
    SVPP_RETURN_IF_ERROR(CheckEnumType(type, resolved));
  }
  if (resolved.kind != lang::BaseTypeKind::kEnum || resolved.enum_members.empty() ||
      resolved.packed_elem_width != 0u) {
    return OkStatus();
  }
  if (type.kind != lang::BaseTypeKind::kEnum) {
    SVPP_RETURN_IF_ERROR(CheckEnumType(type, resolved));
  }
  if (init) {
    const ir::IrLvalue target{.target = ir::LocalLval{}, .enum_id = RegisterEnumType(resolved)};
    return CheckEnumAssignment(target, *init, false, sidx, fb);
  }
  return OkStatus();
}

Status Lowerer::CheckEnumAssignment(const ir::IrLvalue& lhs, const lang::Expr& rhs, bool compound,
                                    std::optional<size_t> sidx, const LocalFrameBuilder* fb) const {
  if (!lhs.enum_id || lhs.hvl_kind != ir::HvlKind::kNone) {
    return OkStatus();
  }
  // A part-select of an enum is an integral value, not the enum itself.
  const auto* sig = std::get_if<ir::SignalLval>(&lhs.target);
  const auto* local = std::get_if<ir::LocalLval>(&lhs.target);
  if ((sig && sig->slice) || (local && local->slice)) {
    return OkStatus();
  }
  const auto invalid = [&]() -> Status {
    return std::unexpected(Error::Make(
        ErrorCode::kElaboration,
        "assignment to an enum requires a value of the same enum type or an explicit cast "
        "(IEEE 1800 §6.19.3–4)",
        rhs.loc));
  };
  if (compound) {
    return invalid();
  }
  if (const auto* cond = std::get_if<lang::TernaryExpr>(&rhs.node)) {
    SVPP_RETURN_IF_ERROR(CheckEnumAssignment(lhs, *cond->then_expr, false, sidx, fb));
    return CheckEnumAssignment(lhs, *cond->else_expr, false, sidx, fb);
  }
  struct Operand {
    std::optional<uint32_t> enum_id;
    bool scalar;
  };
  const auto operand = [&](const lang::Expr& expr) -> std::optional<Operand> {
    const auto* id = std::get_if<lang::IdentExpr>(&expr.node);
    if (!id || !id->package_scope.empty() || !id->scope_chain.empty()) {
      return std::nullopt;
    }
    std::optional<SignalId> signal;
    if (fb) {
      if (const auto it = fb->slot_by_name.find(id->name);
          fb->slots && it != fb->slot_by_name.end()) {
        const auto& slot = (*fb->slots)[it->second];
        return Operand{.enum_id = slot.enum_id,
                       .scalar = slot.hvl_kind == ir::HvlKind::kNone && !slot.fixed_array_size};
      }
      if (const auto it = fb->static_signals.find(id->name); it != fb->static_signals.end()) {
        signal = it->second;
      }
    }
    if (!signal && sidx) {
      signal = LookupScopeSignal(*sidx, id->name);
    }
    if (signal) {
      const auto& meta = design_.signals[signal->Index()];
      return Operand{.enum_id = meta.enum_id, .scalar = meta.hvl_kind == ir::HvlKind::kNone};
    }
    return std::nullopt;
  };
  if (const auto src = operand(rhs)) {
    return src->enum_id == lhs.enum_id ? OkStatus() : invalid();
  }
  if (const auto* id = std::get_if<lang::IdentExpr>(&rhs.node);
      sidx && id && id->package_scope.empty() && id->scope_chain.empty() &&
      scopes_[*sidx].elab->FindEnumConstant(id->name) != nullptr) {
    const auto& members = design_.enums[*lhs.enum_id].members;
    return std::ranges::any_of(members, [&](const auto& m) { return m.first == id->name; })
               ? OkStatus()
               : invalid();
  }
  if (const auto* index = std::get_if<lang::IndexExpr>(&rhs.node)) {
    // An integral bit-select yields a bit. An indexed array can still yield an enum.
    if (const auto src = operand(*index->base); src && src->scalar && !src->enum_id) {
      return invalid();
    }
  }
  const auto enum_receiver = [&](const auto& self, const lang::Expr& expr,
                                 uint32_t depth = 0u) -> std::optional<uint32_t> {
    if (depth > 32u) {
      return std::nullopt;
    }
    if (const auto src = operand(expr); src && src->scalar && src->enum_id) {
      return src->enum_id;
    }
    const lang::MemberExpr* chain = nullptr;
    bool is_call = false;
    if (const auto* mem = std::get_if<lang::MemberExpr>(&expr.node)) {
      chain = mem;
    } else if (const auto* call = std::get_if<lang::CallExpr>(&expr.node); call && call->callee) {
      chain = std::get_if<lang::MemberExpr>(&call->callee->node);
      is_call = true;
    }
    if (!chain || !chain->base) {
      return std::nullopt;
    }
    if (chain->member == "first" || chain->member == "last" || chain->member == "next" ||
        chain->member == "prev") {
      return self(self, *chain->base, depth + 1u);
    }
    if (!is_call) {
      if (const ir::SimClassDef* cdef = ResolveExprClassDef(*chain->base, sidx, fb)) {
        if (const auto fit = cdef->field_index.find(chain->member);
            fit != cdef->field_index.end()) {
          const ir::ClassFieldMeta& fm = cdef->fields[fit->second];
          if (fm.hvl_kind == ir::HvlKind::kNone && !fm.is_array && fm.enum_id.has_value()) {
            return fm.enum_id;
          }
        }
        if (const auto sfit = cdef->static_fields.find(chain->member);
            sfit != cdef->static_fields.end() && sfit->second.IsValid() &&
            sfit->second.Index() < design_.signals.size()) {
          const ir::SimSignal& ssig = design_.signals[sfit->second.Index()];
          if (ssig.hvl_kind == ir::HvlKind::kNone && ssig.enum_id.has_value()) {
            return ssig.enum_id;
          }
        }
      } else if (const auto if_sidx = FindInterfaceScopeForExpr(*chain->base, sidx, fb)) {
        if (const auto sid = scopes_[*if_sidx].FindDirectSignal(chain->member)) {
          const ir::SimSignal& isig = design_.signals[sid->Index()];
          if (isig.hvl_kind == ir::HvlKind::kNone && isig.enum_id.has_value()) {
            return isig.enum_id;
          }
        }
      }
    }
    return std::nullopt;
  };
  const lang::MemberExpr* method = std::get_if<lang::MemberExpr>(&rhs.node);
  if (!method) {
    if (const auto* call = std::get_if<lang::CallExpr>(&rhs.node); call && call->callee) {
      method = std::get_if<lang::MemberExpr>(&call->callee->node);
    }
  }
  if (method && method->base) {
    if (method->member == "num" || method->member == "name") {
      if (enum_receiver(enum_receiver, *method->base).has_value()) {
        return invalid();
      }
    } else if (method->member == "first" || method->member == "last" || method->member == "next" ||
               method->member == "prev") {
      if (const auto src_eid = enum_receiver(enum_receiver, *method->base);
          src_eid.has_value() && *src_eid != *lhs.enum_id) {
        return invalid();
      }
    }
  }
  if (const auto* cast = std::get_if<lang::CastExpr>(&rhs.node)) {
    // A size or integral cast does not convert to the destination enum.
    if (cast->width_expr || (cast->target_data_type && !cast->target_data_type->is_type_op &&
                             cast->target_data_type->kind != lang::BaseTypeKind::kNamed)) {
      return invalid();
    }
    if (sidx && cast->package_scope.empty() && cast->scope_chain.empty() &&
        !block_typedefs_.contains(cast->target_type)) {
      if (const auto* td = scopes_[*sidx].elab->FindTypedef(cast->target_type); td != nullptr) {
        const auto& expected = design_.enums[*lhs.enum_id];
        if (!std::ranges::equal(td->enum_members, expected.members,
                                [](const auto& a, const auto& b) { return a.first == b.first; })) {
          return invalid();
        }
      }
    }
  }
  // Reject expressions with a known non-enum result.
  if (std::holds_alternative<lang::IntLiteralExpr>(rhs.node) ||
      std::holds_alternative<lang::RealLiteralExpr>(rhs.node) ||
      std::holds_alternative<lang::StringLiteralExpr>(rhs.node) ||
      std::holds_alternative<lang::TimeLiteralExpr>(rhs.node) ||
      std::holds_alternative<lang::UnaryExpr>(rhs.node) ||
      std::holds_alternative<lang::BinaryExpr>(rhs.node) ||
      std::holds_alternative<lang::InsideExpr>(rhs.node) ||
      std::holds_alternative<lang::ConcatExpr>(rhs.node) ||
      std::holds_alternative<lang::ReplicateExpr>(rhs.node) ||
      std::holds_alternative<lang::SliceExpr>(rhs.node)) {
    return invalid();
  }
  return OkStatus();
}

void Lowerer::PropagateInterfaceVirtualFlags(size_t ci, std::vector<size_t>& chain) {
  ir::SimClassDef& cdef = design_.classes[ci];
  std::vector<size_t> iface_stack;
  for (size_t anc : chain)
    for (const ClassId iid : design_.classes[anc].implemented_interfaces)
      if (iid.IsValid() && iid.Index() < design_.classes.size())
        iface_stack.push_back(iid.Index());
  std::unordered_set<size_t> visited;
  while (!iface_stack.empty()) {
    const size_t ii = iface_stack.back();
    iface_stack.pop_back();
    if (!visited.insert(ii).second || ii >= class_ast_by_id_.size())
      continue;
    if (const lang::ClassDecl* idecl = class_ast_by_id_[ii]; idecl != nullptr)
      for (const lang::SubprogramDecl& m : idecl->methods)
        if (m.name != "new")
          if (const auto ait = cdef.method_access.find(m.name); ait != cdef.method_access.end())
            ait->second.is_virtual = true;
    if (design_.classes[ii].base_class.IsValid())
      iface_stack.push_back(design_.classes[ii].base_class.Index());
    for (const ClassId sub_iid : design_.classes[ii].implemented_interfaces)
      if (sub_iid.IsValid() && sub_iid.Index() < design_.classes.size())
        iface_stack.push_back(sub_iid.Index());
  }
}

Status Lowerer::CheckFieldAccess(const ir::SimClassDef& cdef, std::string_view field_name,
                                 SourceLoc loc) const {
  if (const auto fit = cdef.field_index.find(std::string(field_name));
      fit != cdef.field_index.end()) {
    const ir::ClassFieldMeta& fm = cdef.fields[fit->second];
    return CheckMemberVisibility(
        field_name,
        {.is_local = fm.is_local, .is_protected = fm.is_protected, .owner_class = fm.owner_class},
        loc);
  }
  if (const auto sit = cdef.static_field_access.find(std::string(field_name));
      sit != cdef.static_field_access.end())
    return CheckMemberVisibility(field_name, sit->second, loc);
  return OkStatus();
}

Status Lowerer::CheckMethodAccess(const ir::SimClassDef& cdef, std::string_view method_name,
                                  SourceLoc loc) const {
  if (const auto mit = cdef.method_access.find(std::string(method_name));
      mit != cdef.method_access.end())
    return CheckMemberVisibility(method_name, mit->second, loc);
  if (const auto smit = cdef.static_method_access.find(std::string(method_name));
      smit != cdef.static_method_access.end())
    return CheckMemberVisibility(method_name, smit->second, loc);
  return OkStatus();
}

std::optional<ir::IrLvalue> Lowerer::TryLowerScopedStaticLval(const lang::IdentExpr& id,
                                                              std::optional<size_t> sidx,
                                                              SourceLoc loc) const {
  const auto cid = ResolveScopedClassTarget(id, sidx, loc);
  if (!cid.has_value()) {
    return std::nullopt;
  }
  ClassId cur = *cid;
  for (uint32_t guard = 0; guard < 32u && cur.IsValid(); ++guard) {
    const ir::SimClassDef& cdef = design_.classes[cur.Index()];
    if (const auto fit = cdef.static_fields.find(id.name); fit != cdef.static_fields.end()) {
      MarkNonLocalRef();
      const ir::SimSignal& s = design_.signals[fit->second.Index()];
      return ir::IrLvalue{
          .target = ir::SignalLval{.signal = fit->second, .slice = std::nullopt},
          .width = s.width,
          .is_signed = s.is_signed,
          .four_state = s.four_state,
          .hvl_kind = s.hvl_kind,
          .class_id = s.class_id,
          .enum_id = s.enum_id,
      };
    }
    cur = cdef.base_class;
  }
  return std::nullopt;
}

std::optional<uint32_t> Lowerer::TryResolveScopedClassMethod(const lang::IdentExpr& id,
                                                             std::optional<size_t> sidx,
                                                             SourceLoc loc) const {
  const auto cid = ResolveScopedClassTarget(id, sidx, loc);
  if (!cid.has_value()) {
    return std::nullopt;
  }
  ClassId cur = *cid;
  for (uint32_t guard = 0; guard < 32u && cur.IsValid(); ++guard) {
    const ir::SimClassDef& cdef = design_.classes[cur.Index()];
    if (const auto sit = cdef.static_methods.find(id.name); sit != cdef.static_methods.end()) {
      return sit->second;
    }
    if (const auto vit = cdef.vtable.find(id.name); vit != cdef.vtable.end()) {
      return vit->second;
    }
    cur = cdef.base_class;
  }
  return std::nullopt;
}

const ir::SimClassDef* Lowerer::ResolveMethodReceiverClassDef(const lang::Expr& e,
                                                              std::optional<size_t> sidx,
                                                              const LocalFrameBuilder* fb) const {
  auto sig_is_coll = [&](SignalId sid) noexcept {
    if (!sid.IsValid() || sid.Index() >= design_.signals.size()) return false;
    const ir::SimSignal& s = design_.signals[sid.Index()];
    return IsContainerHvlKind(s.hvl_kind) || s.fixed_array_size > 0u;
  };
  auto sub_returns_container = [&](uint32_t sub_id) -> bool {
    if (sub_id < design_.subprograms.size()) {
      const ir::SimSubprogram& sub = design_.subprograms[sub_id];
      if (!sub.returns_void && sub.return_slot < sub.locals.size()) {
        const ir::LocalSlotMeta& rm = sub.locals[sub.return_slot];
        if (IsContainerHvlKind(rm.hvl_kind) || rm.fixed_array_size > 0u || !rm.unpacked_dims.empty())
          return true;
      }
    }
    if (const PendingSubprogram* ps = FindSubprogramMeta(sub_id);
        ps != nullptr && ps->decl != nullptr && !ps->decl->is_task) {
      const lang::CompactVector<lang::RangeDim> no_dims;
      if (const auto* udims = EffectiveUnpackedDims(ps->decl->return_type, &no_dims, ps->scope_idx);
          udims != nullptr && !udims->empty()) {
        return true;
      }
      if (!ResolveAstTypeQuick(ps->decl->return_type, ps->scope_idx).unpacked_dims.empty()) {
        return true;
      }
    }
    return false;
  };
  auto is_container_expr = [&](auto&& self, const lang::Expr& ex) -> bool {
    if (const auto* tern = std::get_if<lang::TernaryExpr>(&ex.node); tern != nullptr) {
      return (tern->then_expr != nullptr && self(self, *tern->then_expr)) ||
             (tern->else_expr != nullptr && self(self, *tern->else_expr));
    }
    if (const auto* id = std::get_if<lang::IdentExpr>(&ex.node); id != nullptr) {
      const bool unqual = id->scope_chain.empty() && id->package_scope.empty();
      if (unqual && fb != nullptr) {
        if (const auto lit = fb->slot_by_name.find(id->name); lit != fb->slot_by_name.end()) {
          const ir::LocalSlotMeta& lm = (*fb->slots)[lit->second];
          if (IsContainerHvlKind(lm.hvl_kind) || lm.fixed_array_size > 0u) return true;
        } else if (fb->static_arrays.contains(id->name)) {
          return true;
        } else if (const auto sit = fb->static_signals.find(id->name);
                   sit != fb->static_signals.end() && sig_is_coll(sit->second)) {
          return true;
        }
      }
      if (unqual && current_class_.IsValid() && current_class_.Index() < design_.classes.size()) {
        const ir::SimClassDef& cur = design_.classes[current_class_.Index()];
        if (const auto fit = cur.field_index.find(id->name); fit != cur.field_index.end()) {
          const ir::ClassFieldMeta& fm = cur.fields[fit->second];
          if (fm.is_array || IsContainerHvlKind(fm.hvl_kind)) return true;
        } else if (const auto sfit = cur.static_fields.find(id->name);
                   sfit != cur.static_fields.end() && sig_is_coll(sfit->second)) {
          return true;
        }
      }
      if (!unqual) {
        if (const auto ssid = LookupScopedStaticHvlSignal(*id, sidx);
            ssid.has_value() && sig_is_coll(*ssid)) {
          return true;
        }
      }
      if (unqual && sidx.has_value()) {
        const ScopeBinding b = LookupScopeBinding(*sidx, id->name);
        if (b.array.has_value() || (b.signal.has_value() && sig_is_coll(*b.signal))) return true;
      }
      if (!HasInnerNonPackageBinding(*id, sidx, fb)) {
        if (LookupPackageArray(*id, sidx, fb).has_value()) return true;
        if (const auto psid = LookupPackageGlobalSignal(*id, sidx, fb, ex.loc);
            psid.has_value() && sig_is_coll(*psid)) {
          return true;
        }
      }
      return false;
    }
    if (const auto* mem = std::get_if<lang::MemberExpr>(&ex.node);
        mem != nullptr && mem->base != nullptr) {
      if (const ir::SimClassDef* cdef = InferClassDefOfExpr(*mem->base, sidx, fb); cdef != nullptr) {
        if (const auto fit = cdef->field_index.find(mem->member); fit != cdef->field_index.end()) {
          const ir::ClassFieldMeta& fm = cdef->fields[fit->second];
          if (fm.is_array || IsContainerHvlKind(fm.hvl_kind)) return true;
        } else if (const auto sfit = cdef->static_fields.find(mem->member);
                   sfit != cdef->static_fields.end() && sig_is_coll(sfit->second)) {
          return true;
        }
      }
      if (const auto chain = TryResolveStructMemberChain(ex, sidx, fb);
          chain.has_value() && chain->leaf_field != nullptr &&
          !chain->leaf_field->unpacked_dims.empty()) {
        return true;
      }
      return false;
    }
    if (const auto* ix = std::get_if<lang::IndexExpr>(&ex.node); ix != nullptr) {
      return ComputeExprUnpackedRank(ex, sidx, fb) > 0u;
    }
    if (const auto* call = std::get_if<lang::CallExpr>(&ex.node);
        call != nullptr && call->callee != nullptr) {
      if (const auto* cm = std::get_if<lang::MemberExpr>(&call->callee->node);
          cm != nullptr && cm->base != nullptr) {
        const std::string_view m = cm->member;
        if (m == "find" || m == "find_first" || m == "find_last" || m == "find_index" ||
            m == "find_first_index" || m == "find_last_index" || m == "min" || m == "max" ||
            m == "unique" || m == "unique_index") {
          return true;
        }
        if ((m == "pop_front" || m == "pop_back") &&
            ComputeExprUnpackedRank(*cm->base, sidx, fb) >= 2u) {
          return true;
        }
        if (const auto hier_sub = TryResolveHierarchicalSubprogram(*cm, sidx, fb);
            hier_sub.has_value() && sub_returns_container(*hier_sub)) {
          return true;
        }
        if (!self(self, *cm->base)) {
          if (const ir::SimClassDef* bcls = InferClassDefOfExpr(*cm->base, sidx, fb);
              bcls != nullptr) {
            if (const auto mit = bcls->vtable.find(cm->member);
                mit != bcls->vtable.end() && sub_returns_container(mit->second))
              return true;
            if (const auto smit = bcls->static_methods.find(cm->member);
                smit != bcls->static_methods.end() && sub_returns_container(smit->second))
              return true;
          }
        }
      } else if (const auto* cid = std::get_if<lang::IdentExpr>(&call->callee->node);
                 cid != nullptr) {
        if (cid->package_scope.empty() && cid->scope_chain.empty()) {
          if (const auto lsub = TryResolveLocalImportSubprogram(cid->name, fb);
              lsub.has_value() && sub_returns_container(*lsub))
            return true;
          if (current_class_.IsValid() && current_class_.Index() < design_.classes.size()) {
            const ir::SimClassDef& cur = design_.classes[current_class_.Index()];
            if (const auto smit = cur.static_methods.find(cid->name);
                smit != cur.static_methods.end() && sub_returns_container(smit->second))
              return true;
            if (const auto mit = cur.vtable.find(cid->name);
                mit != cur.vtable.end() && sub_returns_container(mit->second))
              return true;
          }
        } else if (const auto scsub = TryResolveScopedClassMethod(*cid, sidx);
                   scsub.has_value() && sub_returns_container(*scsub)) {
          return true;
        }
        if (const auto sub = ResolveSubprogram(cid->package_scope, cid->name, sidx, current_pkg_ctx_);
            sub.has_value() && sub_returns_container(*sub)) {
          return true;
        }
      }
    }
    return false;
  };
  if (is_container_expr(is_container_expr, e)) {
    return nullptr;
  }
  if (const ir::SimClassDef* r = ResolveExprClassDef(e, sidx, fb); r != nullptr) {
    return r;
  }
  return InferClassDefOfExpr(e, sidx, fb);
}

Result<std::optional<uint32_t>> Lowerer::TryResolveStaticMethodOnHandle(const lang::MemberExpr& mem,
                                                                        std::optional<size_t> sidx,
                                                                        const LocalFrameBuilder* fb,
                                                                        SourceLoc loc) const {
  const ir::SimClassDef* cdef = ResolveMethodReceiverClassDef(*mem.base, sidx, fb);
  if (cdef == nullptr)
    return std::optional<uint32_t>{std::nullopt};
  SVPP_RETURN_IF_ERROR(CheckMethodAccess(*cdef, mem.member, loc));
  // IEEE 1800-2023 §8.9: Static methods invoked via a class handle dispatch statically.
  if (const auto smit = cdef->static_methods.find(mem.member); smit != cdef->static_methods.end())
    if (const auto vit = cdef->vtable.find(mem.member);
        vit == cdef->vtable.end() || vit->second == smit->second)
      return std::optional<uint32_t>{smit->second};
  return std::optional<uint32_t>{std::nullopt};
}

Result<std::optional<ir::IrStmtPtr>> Lowerer::TryLowerStaticHandleMethodStmt(
    const lang::CallExpr& call, const lang::MemberExpr& mem, std::optional<size_t> sidx,
    LocalFrameBuilder* fb, const std::string& pkg_ctx, SourceLoc loc) {
  SVPP_ASSIGN_OR_RETURN(const std::optional<uint32_t> static_id,
                        TryResolveStaticMethodOnHandle(mem, sidx, fb, loc));
  if (!static_id.has_value())
    return std::optional<ir::IrStmtPtr>{std::nullopt};
  ir::TaskCallIrStmt tc{.subprogram_id = *static_id};
  SVPP_RETURN_IF_ERROR(LowerOrderedCallArgs(*static_id, call.args, call.arg_names, sidx, fb,
                                            pkg_ctx, loc, tc.args, tc.arg_lvals));
  return std::optional<ir::IrStmtPtr>{
      std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(tc), .loc = loc})};
}

void AlignStructHandleKinds(const std::vector<lang::ResolvedStructField>& fields,
                            std::vector<uint32_t>& offs, std::vector<ir::HvlKind>& kinds) {
  if (fields.empty())
    return;
  std::vector<uint32_t> raw_offs;
  std::vector<ir::HvlKind> raw_kinds;
  CollectEmbeddedStructHandles(fields, 0u, raw_offs, raw_kinds);
  const size_t base_n = offs.size(), raw_n = std::min(raw_offs.size(), raw_kinds.size());
  for (size_t i = 0u; i < raw_n; ++i)
    if ((raw_kinds[i] == ir::HvlKind::kQueue || raw_kinds[i] == ir::HvlKind::kDynArray ||
         raw_kinds[i] == ir::HvlKind::kAssocArray) &&
        !std::binary_search(offs.begin(), offs.begin() + static_cast<std::ptrdiff_t>(base_n),
                            raw_offs[i]))
      offs.push_back(raw_offs[i]);
  if (offs.size() > base_n)
    std::sort(offs.begin(), offs.end()),
        offs.erase(std::unique(offs.begin(), offs.end()), offs.end());
  kinds.assign(offs.size(), ir::HvlKind::kNone);
  for (size_t i = 0u; i < raw_n; ++i)
    if (raw_kinds[i] != ir::HvlKind::kNone)
      if (const auto it = std::lower_bound(offs.begin(), offs.end(), raw_offs[i]);
          it != offs.end() && *it == raw_offs[i])
        kinds[static_cast<size_t>(it - offs.begin())] = raw_kinds[i];
}

}  // namespace svpp::frontend::detail
