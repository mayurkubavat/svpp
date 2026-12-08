// =============================================================================
// libs/svpp_frontend/src/lower_class_check.cpp — OOP Semantic Checks (§8.18/8.21)
// =============================================================================

#include <fmt/format.h>

#include <algorithm>
#include <unordered_set>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

bool Lowerer::IsSubclassOrSame(ClassId derived, ClassId base) const noexcept {
  if (!derived.IsValid() || !base.IsValid()) {
    return false;
  }
  std::vector<size_t> stack;
  std::unordered_set<size_t> visited;
  stack.push_back(derived.Index());
  while (!stack.empty() && visited.size() < 256u) {
    const size_t idx = stack.back();
    stack.pop_back();
    if (idx >= design_.classes.size() || !visited.insert(idx).second) {
      continue;
    }
    const ir::SimClassDef& cdef = design_.classes[idx];
    if (cdef.id == base) {
      return true;
    }
    if (cdef.base_class.IsValid()) {
      stack.push_back(cdef.base_class.Index());
    }
    for (const ClassId iid : cdef.implemented_interfaces) {
      if (iid.IsValid()) {
        stack.push_back(iid.Index());
      }
    }
  }
  return false;
}

ClassId Lowerer::ResolveClassBaseRef(const lang::ClassBaseRef& ref,
                                     std::optional<size_t> sidx) const {
  if (ref.name.empty()) {
    return ClassId::Invalid();
  }
  std::string lookup_name = ref.name;
  if (const size_t sep = lookup_name.rfind("::"); sep != std::string::npos) {
    lookup_name = lookup_name.substr(sep + 2u);
  }
  if (!ref.param_args.empty()) {
    const std::string mangled = ResolveClassSpecMangledName(lookup_name, ref.param_args, sidx);
    if (const auto bit = design_.class_by_name.find(mangled); bit != design_.class_by_name.end()) {
      return bit->second;
    }
  }
  if (const auto bit = LookupClassByName(lookup_name, sidx); bit.has_value()) {
    return *bit;
  }
  return ClassId::Invalid();
}

const ir::SimClassDef* Lowerer::ResolveExprClassDef(const lang::Expr& e, std::optional<size_t> sidx,
                                                    const LocalFrameBuilder* fb) const {
  if (std::holds_alternative<lang::ThisExpr>(e.node) && current_class_.IsValid()) {
    return &design_.classes[current_class_.Index()];
  }
  if (std::holds_alternative<lang::SuperExpr>(e.node) && current_class_.IsValid()) {
    const ClassId base = design_.classes[current_class_.Index()].base_class;
    if (base.IsValid() && base.Index() < design_.classes.size()) {
      return &design_.classes[base.Index()];
    }
    return nullptr;
  }
  if (const auto* mem = std::get_if<lang::MemberExpr>(&e.node); mem != nullptr) {
    const ir::SimClassDef* base_cls = ResolveExprClassDef(*mem->base, sidx, fb);
    if (base_cls != nullptr) {
      if (const auto fit = base_cls->field_index.find(mem->member);
          fit != base_cls->field_index.end()) {
        const ir::ClassFieldMeta& fm = base_cls->fields[fit->second];
        if (fm.hvl_kind == ir::HvlKind::kClassObject && fm.class_id.IsValid() &&
            fm.class_id.Index() < design_.classes.size()) {
          return &design_.classes[fm.class_id.Index()];
        }
      }
    }
    return nullptr;
  }
  if (const auto* id = std::get_if<lang::IdentExpr>(&e.node); id != nullptr) {
    if (!id->scope_chain.empty() || !id->package_scope.empty()) {
      if (const auto cid = ResolveScopedClassTarget(*id, sidx); cid.has_value()) {
        ClassId cur = *cid;
        for (uint32_t guard = 0; guard < 32u && cur.IsValid(); ++guard) {
          const ir::SimClassDef& cdef = design_.classes[cur.Index()];
          if (const auto sfit = cdef.static_fields.find(id->name);
              sfit != cdef.static_fields.end()) {
            const ir::SimSignal& s = design_.signals[sfit->second.Index()];
            if (s.hvl_kind == ir::HvlKind::kClassObject && s.class_id.IsValid() &&
                s.class_id.Index() < design_.classes.size()) {
              return &design_.classes[s.class_id.Index()];
            }
            return nullptr;
          }
          cur = cdef.base_class;
        }
      }
    }
    if (fb != nullptr) {
      if (const auto it = fb->slot_by_name.find(id->name); it != fb->slot_by_name.end()) {
        const ir::LocalSlotMeta& lm = (*fb->slots)[it->second];
        if (lm.hvl_kind == ir::HvlKind::kClassObject && lm.class_id.IsValid() &&
            lm.class_id.Index() < design_.classes.size()) {
          return &design_.classes[lm.class_id.Index()];
        }
      }
    }
    if (sidx.has_value()) {
      if (const auto it = scopes_[*sidx].signals.find(id->name);
          it != scopes_[*sidx].signals.end()) {
        const ir::SimSignal& s = design_.signals[it->second.Index()];
        if (s.hvl_kind == ir::HvlKind::kClassObject && s.class_id.IsValid() &&
            s.class_id.Index() < design_.classes.size()) {
          return &design_.classes[s.class_id.Index()];
        }
      }
    }
    if (current_class_.IsValid()) {
      const ir::SimClassDef& cur = design_.classes[current_class_.Index()];
      if (const auto sfit = cur.static_fields.find(id->name); sfit != cur.static_fields.end()) {
        const ir::SimSignal& s = design_.signals[sfit->second.Index()];
        if (s.hvl_kind == ir::HvlKind::kClassObject && s.class_id.IsValid() &&
            s.class_id.Index() < design_.classes.size()) {
          return &design_.classes[s.class_id.Index()];
        }
      }
      if (const auto fit = cur.field_index.find(id->name); fit != cur.field_index.end()) {
        const ir::ClassFieldMeta& fm = cur.fields[fit->second];
        if (fm.hvl_kind == ir::HvlKind::kClassObject && fm.class_id.IsValid() &&
            fm.class_id.Index() < design_.classes.size()) {
          return &design_.classes[fm.class_id.Index()];
        }
      }
    }
  }
  return nullptr;
}

Status Lowerer::CheckMemberVisibility(std::string_view member_name,
                                      const ir::ClassMemberAccess& access, SourceLoc loc) const {
  if (!access.is_local && !access.is_protected) {
    return OkStatus();
  }
  if (!access.owner_class.IsValid() || access.owner_class.Index() >= design_.classes.size()) {
    return OkStatus();
  }
  const std::string& owner_name = design_.classes[access.owner_class.Index()].name;
  const std::string caller_desc =
      current_class_.IsValid()
          ? fmt::format("class '{}'", design_.classes[current_class_.Index()].name)
          : "outside class";

  if (access.is_local) {
    if (current_class_.IsValid() && (current_class_ == access.owner_class ||
                                     (current_class_.Index() < class_ast_by_id_.size() &&
                                      access.owner_class.Index() < class_ast_by_id_.size() &&
                                      class_ast_by_id_[current_class_.Index()] ==
                                          class_ast_by_id_[access.owner_class.Index()]))) {
      return OkStatus();
    }
    return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                       fmt::format("cannot access local member '{}::{}' from {}",
                                                   owner_name, member_name, caller_desc),
                                       loc));
  }
  if (access.is_protected) {
    if (current_class_.IsValid() && IsSubclassOrSame(current_class_, access.owner_class)) {
      return OkStatus();
    }
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration,
                    fmt::format("cannot access protected member '{}::{}' from {}", owner_name,
                                member_name, caller_desc),
                    loc));
  }
  return OkStatus();
}

Status Lowerer::CheckFieldAccess(const ir::SimClassDef& cdef, std::string_view field_name,
                                 SourceLoc loc) const {
  if (const auto fit = cdef.field_index.find(std::string(field_name));
      fit != cdef.field_index.end()) {
    const ir::ClassFieldMeta& fm = cdef.fields[fit->second];
    return CheckMemberVisibility(field_name,
                                 ir::ClassMemberAccess{.is_local = fm.is_local,
                                                       .is_protected = fm.is_protected,
                                                       .owner_class = fm.owner_class},
                                 loc);
  }
  if (const auto sit = cdef.static_field_access.find(std::string(field_name));
      sit != cdef.static_field_access.end()) {
    return CheckMemberVisibility(field_name, sit->second, loc);
  }
  return OkStatus();
}

Status Lowerer::CheckMethodAccess(const ir::SimClassDef& cdef, std::string_view method_name,
                                  SourceLoc loc) const {
  if (const auto mit = cdef.method_access.find(std::string(method_name));
      mit != cdef.method_access.end()) {
    return CheckMemberVisibility(method_name, mit->second, loc);
  }
  if (const auto smit = cdef.static_method_access.find(std::string(method_name));
      smit != cdef.static_method_access.end()) {
    return CheckMemberVisibility(method_name, smit->second, loc);
  }
  return OkStatus();
}

Status Lowerer::ValidateClassHierarchy() {
  for (size_t ci = 0; ci < design_.classes.size(); ++ci) {
    const lang::ClassDecl* cast = class_ast_by_id_[ci];
    ir::SimClassDef& cdef = design_.classes[ci];

    // 1. IEEE 1800-2023 §8.21 / §8.26: pure virtual methods are only legal inside a `virtual class`
    //    or an `interface class`.
    if (!cast->is_virtual && !cast->is_interface_class) {
      for (const lang::SubprogramDecl& m : cast->methods) {
        if (m.is_pure) {
          const Error err = Error::Make(
              ErrorCode::kElaboration,
              fmt::format("pure virtual method '{}::{}' may only be declared in a virtual class",
                          cdef.name, m.name),
              m.loc);
          if (!Recovering()) {
            return std::unexpected(err);
          }
          RecordLowerError(err);
        }
      }
    }

    // Skip unspecialized parameterized class templates for subclass completeness checks.
    if (!cast->params.empty() && cdef.name == cast->name) {
      continue;
    }

    // 2. Walk inheritance chain root -> derived plus implemented interface classes to track
    //    unimplemented `pure virtual` methods.
    std::vector<size_t> chain;
    size_t cur = ci;
    for (size_t guard = 0; guard < 32u; ++guard) {
      chain.push_back(cur);
      if (!design_.classes[cur].base_class.IsValid()) {
        break;
      }
      cur = design_.classes[cur].base_class.Index();
    }
    std::ranges::reverse(chain);

    std::vector<std::string> pending_order;
    std::unordered_set<std::string> pending_set;
    std::unordered_set<size_t> visited_ifaces;
    std::vector<size_t> iface_stack;
    for (size_t anc : chain) {
      for (const ClassId iid : design_.classes[anc].implemented_interfaces) {
        if (iid.IsValid() && iid.Index() < design_.classes.size()) {
          iface_stack.push_back(iid.Index());
        }
      }
    }
    while (!iface_stack.empty()) {
      const size_t ii = iface_stack.back();
      iface_stack.pop_back();
      if (!visited_ifaces.insert(ii).second || ii >= class_ast_by_id_.size()) {
        continue;
      }
      const lang::ClassDecl* idecl = class_ast_by_id_[ii];
      if (idecl != nullptr) {
        for (const lang::SubprogramDecl& m : idecl->methods) {
          if ((m.is_pure || (idecl->is_interface_class && m.body.empty())) && m.name != "new") {
            if (pending_set.insert(m.name).second) {
              pending_order.push_back(m.name);
            }
          }
        }
      }
      if (design_.classes[ii].base_class.IsValid()) {
        iface_stack.push_back(design_.classes[ii].base_class.Index());
      }
      for (const ClassId sub_iid : design_.classes[ii].implemented_interfaces) {
        if (sub_iid.IsValid() && sub_iid.Index() < design_.classes.size()) {
          iface_stack.push_back(sub_iid.Index());
        }
      }
    }

    for (size_t anc : chain) {
      const lang::ClassDecl* adecl = class_ast_by_id_[anc];
      for (const lang::SubprogramDecl& m : adecl->methods) {
        if (m.is_pure || (adecl->is_interface_class && m.body.empty())) {
          if (m.name != "new" && pending_set.insert(m.name).second) {
            pending_order.push_back(m.name);
          }
        } else if (m.name != "new") {
          pending_set.erase(m.name);
        }
      }
    }

    cdef.unimplemented_pure_virtuals.clear();
    for (const std::string& pname : pending_order) {
      if (pending_set.contains(pname)) {
        cdef.unimplemented_pure_virtuals.push_back(pname);
      }
    }

    if (!cdef.is_virtual && !cdef.is_interface_class && !cdef.unimplemented_pure_virtuals.empty()) {
      for (const std::string& missing : cdef.unimplemented_pure_virtuals) {
        const Error err = Error::Make(
            ErrorCode::kElaboration,
            fmt::format("concrete class '{}' does not implement pure virtual method '{}'",
                        cdef.name, missing),
            cast->loc);
        if (!Recovering()) {
          return std::unexpected(err);
        }
        RecordLowerError(err);
      }
    }
  }
  return OkStatus();
}

}  // namespace svpp::frontend::detail
