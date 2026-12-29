/**
 * @file lower_enum_check.cpp
 * @brief IEEE 1800-2023 §6.19 enumeration declaration, base-width, and strong type-assignment
 * validation.
 */
#include <fmt/format.h>

#include <algorithm>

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
    fb->EraseLocalParam(mname);
    fb->slot_by_name.erase(mname);
    fb->type_by_name.erase(mname);
    fb->static_signals.erase(mname);
    fb->static_types.erase(mname);
    fb->static_arrays.erase(mname);
    Logic4 val = mval.Resize(std::max<uint32_t>(1u, type.width), type.is_signed);
    if (!type.four_state) {
      val = val.ToTwoState();
    }
    fb->local_val_params.insert_or_assign(mname, std::move(val));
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
            const auto cnt = static_cast<uint32_t>(std::min<int64_t>(*n, 1'048'576));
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
            const auto cnt = static_cast<uint32_t>(std::min<uint64_t>(diff, 1'048'575u) + 1u);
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

}  // namespace svpp::frontend::detail
