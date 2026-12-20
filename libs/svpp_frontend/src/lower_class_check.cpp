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
  if (const auto* idx = std::get_if<lang::IndexExpr>(&e.node);
      idx != nullptr && idx->base != nullptr) {
    auto is_container = [](ir::HvlKind hk) {
      return hk == ir::HvlKind::kQueue || hk == ir::HvlKind::kDynArray ||
             hk == ir::HvlKind::kAssocArray;
    };
    auto resolve_elem = [&](ir::HvlKind hk, ClassId cid) -> const ir::SimClassDef* {
      if (is_container(hk) && cid.IsValid() && cid.Index() < design_.classes.size()) {
        return &design_.classes[cid.Index()];
      }
      return nullptr;
    };
    if (const auto* id = std::get_if<lang::IdentExpr>(&idx->base->node); id != nullptr) {
      if (fb != nullptr) {
        if (const auto it = fb->slot_by_name.find(id->name); it != fb->slot_by_name.end()) {
          const ir::LocalSlotMeta& lm = (*fb->slots)[it->second];
          if (const auto* c = resolve_elem(lm.hvl_kind, lm.class_id); c != nullptr) {
            return c;
          }
        }
      }
      if (current_class_.IsValid()) {
        const ir::SimClassDef& cur = design_.classes[current_class_.Index()];
        if (const auto fit = cur.field_index.find(id->name); fit != cur.field_index.end()) {
          const ir::ClassFieldMeta& fm = cur.fields[fit->second];
          if (const auto* c = resolve_elem(fm.hvl_kind, fm.class_id); c != nullptr) {
            return c;
          }
        }
        if (const auto sfit = cur.static_fields.find(id->name); sfit != cur.static_fields.end()) {
          const ir::SimSignal& s = design_.signals[sfit->second.Index()];
          if (const auto* c = resolve_elem(s.hvl_kind, s.class_id); c != nullptr) {
            return c;
          }
        }
      }
      if (sidx.has_value()) {
        if (const auto it = scopes_[*sidx].signals.find(id->name);
            it != scopes_[*sidx].signals.end()) {
          const ir::SimSignal& s = design_.signals[it->second.Index()];
          if (const auto* c = resolve_elem(s.hvl_kind, s.class_id); c != nullptr) {
            return c;
          }
        }
      }
    } else if (const auto* mem = std::get_if<lang::MemberExpr>(&idx->base->node); mem != nullptr) {
      if (const ir::SimClassDef* base_cls = ResolveExprClassDef(*mem->base, sidx, fb);
          base_cls != nullptr) {
        if (const auto fit = base_cls->field_index.find(mem->member);
            fit != base_cls->field_index.end()) {
          const ir::ClassFieldMeta& fm = base_cls->fields[fit->second];
          if (const auto* c = resolve_elem(fm.hvl_kind, fm.class_id); c != nullptr) {
            return c;
          }
        }
      }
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

// §8.25. A value parameter denotes the same constant whether referenced by
// a method or through a handle of that specialization, including null handles.
ir::IrExprPtr Lowerer::ClassParameter(ClassId cid, const std::string& name, SourceLoc loc) const {
  for (size_t depth = 0; cid.IsValid() && depth < class_param_envs_.size(); ++depth) {
    const auto& env = class_param_envs_[cid.Index()];
    if (const auto it = env.val_params.find(name); it != env.val_params.end()) {
      return std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::ConstExpr{.value = it->second}, .loc = loc});
    }
    if (const auto it = env.str_params.find(name); it != env.str_params.end()) {
      return std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::StringConstExpr{.value = it->second}, .loc = loc});
    }
    const auto& cls = design_.classes[cid.Index()];
    if (cls.field_index.contains(name) || cls.static_fields.contains(name)) {
      break;
    }
    cid = cls.base_class;
  }
  return nullptr;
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

void Lowerer::IndexClassSyntax(std::span<const lang::Token> tokens,
                               std::span<const lang::ModuleItem> unit_items) {
  for (const auto& item : unit_items) {
    if (const auto* td = std::get_if<lang::TypedefDecl>(&item.node)) {
      unit_type_names_.insert(td->name);
    }
  }
  // The SDK stores empty parameter lists and omitted parameter lists identically.
  // Record bare prefixes in the preprocessed token stream. Resolve the meaning
  // of each prefix later, in its actual lexical context.
  using K = lang::TokenKind;
  for (size_t i = 0; i < tokens.size(); ++i) {
    const auto& token = tokens[i];
    if (token.Is(K::kKwClass) || token.Is(K::kKwInterface) || token.Is(K::kKwVirtual)) {
      class_decl_order_.push_back(token.loc);
    }
    if (token.Is(K::kIdent) && i + 1u < tokens.size() && tokens[i + 1u].Is(K::kDoubleColon)) {
      if (elab_.packages.contains(token.text) &&
          (i + 3u >= tokens.size() || !tokens[i + 3u].Is(K::kDoubleColon))) {
        continue;
      }
      bare_class_scopes_.insert({token.loc.file, token.loc.line, token.loc.column});
    }
  }
}

Status Lowerer::CheckClassScope(const lang::IdentExpr& id, std::optional<size_t> sidx,
                                SourceLoc loc) const {
  if (!bare_class_scopes_.contains({loc.file, loc.line, loc.column}) || id.scope_chain.empty()) {
    return OkStatus();
  }
  const size_t index = elab_.packages.contains(id.scope_chain[0].name) ? 1u : 0u;
  if (index >= id.scope_chain.size() || !id.scope_chain[index].param_args.empty()) {
    return OkStatus();
  }
  const auto& name = id.scope_chain[index].name;
  const auto target = LookupClassByName(name, sidx);
  if (!target || class_ast_by_id_[target->Index()]->params.empty()) {
    return OkStatus();
  }
  if (current_class_.IsValid() &&
      class_ast_by_id_[current_class_.Index()] == class_ast_by_id_[target->Index()]) {
    return OkStatus();
  }
  return std::unexpected(
      Error::Make(ErrorCode::kElaboration,
                  fmt::format("parameterized class '{}' requires explicit specialization before "
                              "'::' outside its scope (IEEE 1800 §8.25.1)",
                              name),
                  loc));
}

namespace {
using Bindings = std::unordered_map<std::string, lang::ClassSpecArg>;

struct InterfaceMethod {
  const lang::SubprogramDecl* decl;
  lang::ResolvedType result;
  std::vector<lang::ResolvedType> args;
};

// §6.22.1(e). A predefined integer matches a simple vector of the same
// width, sign and state space only with canonical [width-1:0] bounds.
void NormalizeInterfaceType(lang::ResolvedType& t) {
  using K = lang::BaseTypeKind;
  if (t.kind == K::kByte || t.kind == K::kShortint || t.kind == K::kInt || t.kind == K::kLongint ||
      t.kind == K::kInteger || t.kind == K::kTime) {
    t.kind = t.four_state ? K::kLogic : K::kBit;
    t.msb = static_cast<int32_t>(t.width) - 1;
    t.lsb = 0;
  }
}

bool SameInterfaceType(const lang::ResolvedType& a, const lang::ResolvedType& b) {
  if (a.kind != b.kind || a.width != b.width || a.is_signed != b.is_signed ||
      a.four_state != b.four_state || a.is_shortreal != b.is_shortreal) {
    return false;
  }
  if (a.kind == lang::BaseTypeKind::kBit || a.kind == lang::BaseTypeKind::kLogic) {
    return a.msb == b.msb && a.lsb == b.lsb;
  }
  return a.type_name == b.type_name;
}

// §8.20. Default argument expressions may differ but their presence must agree.
bool SameInterfaceFormals(const InterfaceMethod& a, const InterfaceMethod& b) {
  if (a.decl->is_task != b.decl->is_task || a.args.size() != b.args.size()) {
    return false;
  }
  for (size_t i = 0; i < a.args.size(); ++i) {
    const auto& lhs = a.decl->args[i];
    const auto& rhs = b.decl->args[i];
    if (lhs.name != rhs.name || lhs.dir != rhs.dir || lhs.is_const != rhs.is_const ||
        (lhs.default_value == nullptr) != (rhs.default_value == nullptr) ||
        lhs.unpacked_dims.size() != rhs.unpacked_dims.size() ||
        !SameInterfaceType(a.args[i], b.args[i])) {
      return false;
    }
  }
  return true;
}
}  // namespace

Status Lowerer::ValidateInterfaceContracts(ClassId cid) const {
  const auto& root = *class_ast_by_id_[cid.Index()];
  if (root.implements_list.empty() && (!root.is_interface_class || root.base_name.empty())) {
    return OkStatus();
  }
  const auto* owner = class_owner_inst_by_id_[cid.Index()];
  std::optional<size_t> scope;
  if (owner) {
    for (size_t i = 0; i < scopes_.size(); ++i) {
      if (scopes_[i].elab == owner) {
        scope = i;
        break;
      }
    }
  }
  auto resolve_type = [&](const lang::DataType& type, const Bindings& env, ClassId context) {
    if (type.kind == lang::BaseTypeKind::kNamed && type.package_name.empty()) {
      const auto it = env.find(type.type_name);
      if (it != env.end() && it->second.is_type) {
        return it->second.type_val;
      }
      for (size_t depth = 0; context.IsValid() && depth < design_.classes.size(); ++depth) {
        const auto& aliases = class_param_envs_[context.Index()].typedefs;
        if (const auto td = aliases.find(type.type_name); td != aliases.end()) {
          return td->second;
        }
        context = design_.classes[context.Index()].base_class;
      }
    }
    return ResolveAstTypeQuick(type, scope);
  };

  // Normalize named, positional and omitted arguments in declaration order.
  // Forwarding a parameter through an intermediate interface must preserve
  // the actual type of the original specialization on that inheritance path.
  auto specialize = [&](ClassId parent, const auto& args, const Bindings& env, ClassId context,
                        Bindings& bindings) {
    const auto& params = class_ast_by_id_[parent.Index()]->params;
    std::vector<lang::ClassSpecArg> actuals;
    std::string bounds;
    for (size_t n = 0; n < params.size(); ++n) {
      const auto& formal = params[n];
      const lang::ClassParamArg* actual = nullptr;
      for (size_t j = 0; j < args.size(); ++j) {
        if (args[j].param_name.empty() ? j == n : args[j].param_name == formal.name) {
          actual = &args[j];
          break;
        }
      }
      const lang::Expr* expr = actual ? actual->expr_val.get() : formal.default_value.get();
      const auto& from = actual ? env : bindings;
      lang::ClassSpecArg arg;
      arg.is_type = formal.is_type_param;
      if (expr) {
        const auto* id = std::get_if<lang::IdentExpr>(&expr->node);
        if (id && from.contains(id->name)) {
          arg = from.at(id->name);
        } else if (id && formal.is_type_param) {
          lang::DataType t;
          t.kind = lang::BaseTypeKind::kNamed;
          t.type_name = id->name;
          t.package_name = id->package_scope;
          arg.type_val = resolve_type(t, from, context);
        } else if (const auto* str = std::get_if<lang::StringLiteralExpr>(&expr->node)) {
          arg.is_string = true;
          arg.string_val = str->value;
        } else if (auto value = EvalStaticLogic(*expr, scope.value_or(0)); value.has_value()) {
          arg.value_val = *value;
        }
      } else if (formal.is_type_param) {
        arg.type_val = actual && actual->type_val ? resolve_type(*actual->type_val, from, context)
                                                  : resolve_type(formal.type, from, parent);
      }
      bindings.emplace(formal.name, arg);
      if (arg.is_type) {
        NormalizeInterfaceType(arg.type_val);
        // The SDK name records width but omits index direction and bounds.
        if (arg.type_val.kind == lang::BaseTypeKind::kBit ||
            arg.type_val.kind == lang::BaseTypeKind::kLogic) {
          bounds += fmt::format("[{}:{}]", arg.type_val.msb, arg.type_val.lsb);
        }
      }
      actuals.push_back(std::move(arg));
    }
    return lang::FormatClassSpecMangledName(design_.classes[parent.Index()].name, actuals) + bounds;
  };
  auto signature = [&](const lang::SubprogramDecl& m, const Bindings& env, ClassId context) {
    InterfaceMethod sig{
        .decl = &m, .result = resolve_type(m.return_type, env, context), .args = {}};
    NormalizeInterfaceType(sig.result);
    for (const auto& a : m.args) {
      sig.args.push_back(resolve_type(a.type, env, context));
      NormalizeInterfaceType(sig.args.back());
    }
    return sig;
  };
  auto compatible = [&](const InterfaceMethod& impl, const InterfaceMethod& base) {
    if (!SameInterfaceFormals(impl, base)) {
      return false;
    }
    if (impl.decl->is_task || SameInterfaceType(impl.result, base.result)) {
      return true;
    }
    const auto derived = LookupClassByName(impl.result.type_name, scope);
    const auto ancestor = LookupClassByName(base.result.type_name, scope);
    return derived && ancestor && IsSubclassOrSame(*derived, *ancestor);
  };
  using Names = std::unordered_map<std::string, std::string>;
  std::unordered_map<std::string, InterfaceMethod> methods;
  std::unordered_set<size_t> active;
  std::unordered_map<std::string, Names> cache;
  auto collect = [&](auto&& self, ClassId current, const Bindings& env,
                     const std::string& key) -> Result<Names> {
    if (const auto hit = cache.find(key); hit != cache.end()) {
      return hit->second;
    }
    const auto& cls = *class_ast_by_id_[current.Index()];
    if (!active.insert(current.Index()).second) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration, "circular interface class inheritance", cls.loc));
    }
    Names names;
    for (const auto& param : cls.params)
      names.emplace(param.name, key);
    for (const auto& param : cls.local_params)
      names.emplace(param.name, key);
    for (const auto& td : cls.typedefs)
      names.emplace(td.name, key);
    auto inherit = [&](const std::string& name, const auto& args, SourceLoc where) -> Status {
      if (std::ranges::any_of(cls.params,
                              [&](const auto& p) { return p.is_type_param && p.name == name; })) {
        return std::unexpected(Error::Make(
            ErrorCode::kElaboration,
            fmt::format(
                "type parameter '{}' cannot serve as an interface class base (IEEE 1800 §8.26.4)",
                name),
            where));
      }
      const size_t sep = name.rfind("::");
      const auto parent =
          LookupClassByName(sep == std::string::npos ? name : name.substr(sep + 2u), scope);
      if (!parent || !design_.classes[parent->Index()].is_interface_class) {
        return OkStatus();
      }
      const auto base_loc = class_ast_by_id_[parent->Index()]->loc;
      const auto before = std::ranges::find(class_decl_order_, cls.loc);
      const auto after = std::ranges::find(class_decl_order_, base_loc);
      if (after != class_decl_order_.end() && after > before) {
        return std::unexpected(Error::Make(
            ErrorCode::kElaboration,
            fmt::format(
                "interface class '{}' must be declared before use as a base (IEEE 1800 §8.26.4)",
                name),
            where));
      }
      Bindings next;
      const auto identity = specialize(*parent, args, env, current, next);
      SVPP_ASSIGN_OR_RETURN(Names inherited, self(self, *parent, next, identity));
      for (const auto& [symbol, origin] : inherited) {
        const auto [it, inserted] = names.emplace(symbol, origin);
        // §8.26.6.2–3. A locally redeclared member resolves a collision.
        // A common ancestor contributes its declaration just once.
        if (!inserted && cls.is_interface_class && it->second != origin && it->second != key) {
          return std::unexpected(
              Error::Make(ErrorCode::kElaboration,
                          fmt::format("inherited interface class declaration '{}' conflicts in "
                                      "'{}' (IEEE 1800 §8.26.6.2)",
                                      symbol, cls.name),
                          where));
        }
      }
      return OkStatus();
    };
    if (cls.is_interface_class && !cls.base_name.empty()) {
      SVPP_RETURN_IF_ERROR(inherit(cls.base_name, cls.base_param_args, cls.loc));
      for (const auto& ref : cls.extra_bases) {
        SVPP_RETURN_IF_ERROR(inherit(ref.name, ref.param_args, ref.loc));
      }
    }
    for (const auto& ref : cls.implements_list) {
      SVPP_RETURN_IF_ERROR(inherit(ref.name, ref.param_args, ref.loc));
    }
    if (cls.is_interface_class) {
      for (const auto& m : cls.methods) {
        auto sig = signature(m, env, current);
        auto [it, inserted] = methods.try_emplace(m.name, sig);
        if (!inserted && !compatible(sig, it->second)) {
          if (!compatible(it->second, sig)) {
            return std::unexpected(Error::Make(
                ErrorCode::kElaboration,
                fmt::format(
                    "conflicting interface class prototypes for '{}' in '{}' (IEEE 1800 §8.26.6.1)",
                    m.name, root.name),
                root.loc));
          }
        } else if (!inserted) {
          it->second = std::move(sig);
        }
      }
    }
    active.erase(current.Index());
    cache.emplace(key, names);
    return names;
  };
  Bindings root_args;
  for (const auto& [name, type] : class_param_envs_[cid.Index()].type_params) {
    root_args[name].is_type = true;
    root_args[name].type_val = type;
  }
  SVPP_ASSIGN_OR_RETURN(Names members,
                        collect(collect, cid, root_args, design_.classes[cid.Index()].name));
  if (root.is_interface_class) {
    return OkStatus();
  }

  // Implementing an interface class does not bring its typedefs into scope.
  // Accept lexical declarations, imported types and ordinary class inheritance.
  auto check_type = [&](const lang::DataType& type) -> Status {
    const std::string name = type.type_name;
    if (type.kind != lang::BaseTypeKind::kNamed || !type.package_name.empty() ||
        !members.contains(name) || unit_type_names_.contains(name) ||
        (owner && owner->typedefs.contains(name))) {
      return OkStatus();
    }
    auto visible = [&](const std::string& pkg) {
      auto it = elab_.package_typedefs.find(pkg);
      return it != elab_.package_typedefs.end() && it->second.contains(name);
    };
    auto imports = [&](const auto& list) {
      return std::ranges::any_of(list, [&](const auto& imp) {
        return (imp.symbol_name == "*" || imp.symbol_name == name) && visible(imp.package_name);
      });
    };
    if (visible(class_pkg_by_id_[cid.Index()]) || imports(elab_.unit_imports) ||
        imports(root.imports) || LookupClassByName(name, scope)) {
      return OkStatus();
    }
    ClassId base = cid;
    for (size_t guard = 0; guard < design_.classes.size() && base.IsValid(); ++guard) {
      const auto& context = class_param_envs_[base.Index()];
      if (context.typedefs.contains(name) || context.type_params.contains(name)) {
        return OkStatus();
      }
      base = design_.classes[base.Index()].base_class;
    }
    return std::unexpected(Error::Make(
        ErrorCode::kElaboration,
        fmt::format("type '{}' is not inherited through implements in '{}' (IEEE 1800 §8.26.3)",
                    name, root.name),
        type.loc));
  };
  for (const auto& f : root.fields) {
    SVPP_RETURN_IF_ERROR(check_type(f.type));
  }
  for (const auto& m : root.methods) {
    SVPP_RETURN_IF_ERROR(check_type(m.return_type));
    for (const auto& a : m.args) {
      SVPP_RETURN_IF_ERROR(check_type(a.type));
    }
    if (auto it = methods.find(m.name);
        it != methods.end() && !compatible(signature(m, root_args, cid), it->second)) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration,
                      fmt::format("implementation of '{}' does not match interface class prototype "
                                  "(IEEE 1800 §8.26.6.1)",
                                  m.name),
                      m.loc));
    }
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

    if (auto status = ValidateInterfaceContracts(cdef.id); !status.has_value()) {
      if (!Recovering()) {
        return status;
      }
      RecordLowerError(status.error(), DiagnosticCode::kElabInterfaceClassConformance);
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

std::string Lowerer::FormatCanonicalClassSpecName(std::string_view base_name,
                                                  const lang::ClassDecl& cls,
                                                  const ClassParamEnv& penv) const {
  if (cls.params.empty()) {
    return std::string(base_name);
  }
  std::vector<lang::ClassSpecArg> canonical;
  canonical.reserve(cls.params.size());
  for (const lang::ParamDecl& p : cls.params) {
    lang::ClassSpecArg sa;
    if (p.is_type_param) {
      sa.is_type = true;
      if (const auto tit = penv.type_params.find(p.name); tit != penv.type_params.end()) {
        sa.type_val = tit->second;
        if (!sa.type_val.type_name.empty()) {
          if (const auto cit = design_.class_by_name.find(sa.type_val.type_name);
              cit != design_.class_by_name.end() && cit->second.Index() < design_.classes.size()) {
            sa.type_val.type_name = design_.classes[cit->second.Index()].name;
          }
        }
      }
    } else if (const auto sit = penv.str_params.find(p.name); sit != penv.str_params.end()) {
      sa.is_string = true;
      sa.string_val = sit->second;
    } else if (const auto vit = penv.val_params.find(p.name); vit != penv.val_params.end()) {
      sa.value_val = vit->second;
    }
    canonical.push_back(std::move(sa));
  }
  return lang::FormatClassSpecMangledName(base_name, canonical);
}

void Lowerer::InstantiateClassSpecialization(const std::string& mangled,
                                             const lang::ClassSpecialization& spec) {
  if (design_.class_by_name.contains(mangled)) {
    return;
  }
  const auto base_it = design_.class_by_name.find(spec.base_class_name);
  if (base_it == design_.class_by_name.end()) {
    return;
  }
  const lang::ClassDecl* cls = class_ast_by_id_[base_it->second.Index()];
  const ClassId cid(static_cast<uint32_t>(design_.classes.size()));
  design_.classes.push_back(ir::SimClassDef{
      .id = cid,
      .name = mangled,
      .is_virtual = cls->is_virtual,
      .is_interface_class = cls->is_interface_class,
      .base_class = ClassId::Invalid(),
      .fields = {},
      .field_index = {},
      .vtable = {},
      .constructor_id = std::nullopt,
  });
  class_ast_by_id_.push_back(cls);
  const auto pkg_it = class_decl_pkg_.find(cls);
  class_pkg_by_id_.push_back(pkg_it != class_decl_pkg_.end() ? pkg_it->second : std::string{});
  const lang::ElaboratedInstance* base_owner =
      (base_it->second.Index() < class_owner_inst_by_id_.size())
          ? class_owner_inst_by_id_[base_it->second.Index()]
          : nullptr;
  class_owner_inst_by_id_.push_back(base_owner);
  class_param_envs_.emplace_back();
  BindDefaultClassParams(cid, *cls);
  ApplyClassSpecOverrides(cid, *cls, spec);

  const std::string canonical =
      FormatCanonicalClassSpecName(spec.base_class_name, *cls, class_param_envs_[cid.Index()]);
  if (const auto existing = design_.class_by_name.find(canonical);
      existing != design_.class_by_name.end()) {
    design_.classes.pop_back();
    class_ast_by_id_.pop_back();
    class_pkg_by_id_.pop_back();
    class_owner_inst_by_id_.pop_back();
    class_param_envs_.pop_back();
    design_.class_by_name.emplace(mangled, existing->second);
    return;
  }

  design_.classes[cid.Index()].name = canonical;
  design_.class_by_name.emplace(mangled, cid);
  if (canonical != mangled) {
    design_.class_by_name.emplace(canonical, cid);
  }
}

Result<std::optional<uint32_t>> Lowerer::TryResolveStaticMethodOnHandle(const lang::MemberExpr& mem,
                                                                        std::optional<size_t> sidx,
                                                                        const LocalFrameBuilder* fb,
                                                                        SourceLoc loc) const {
  const ir::SimClassDef* cdef = ResolveExprClassDef(*mem.base, sidx, fb);
  if (cdef == nullptr) {
    return std::optional<uint32_t>{std::nullopt};
  }
  SVPP_RETURN_IF_ERROR(CheckMethodAccess(*cdef, mem.member, loc));
  // IEEE 1800-2023 §8.9: Static methods invoked via a class handle dispatch statically
  // on the handle's declared class type and are valid even when the handle is null.
  if (const auto smit = cdef->static_methods.find(mem.member); smit != cdef->static_methods.end()) {
    const auto vit = cdef->vtable.find(mem.member);
    if (vit == cdef->vtable.end() || vit->second == smit->second) {
      return std::optional<uint32_t>{smit->second};
    }
  }
  return std::optional<uint32_t>{std::nullopt};
}

Result<std::optional<ir::IrStmtPtr>> Lowerer::TryLowerStaticHandleMethodStmt(
    const lang::CallExpr& call, const lang::MemberExpr& mem, std::optional<size_t> sidx,
    LocalFrameBuilder* fb, const std::string& pkg_ctx, SourceLoc loc) {
  SVPP_ASSIGN_OR_RETURN(const std::optional<uint32_t> static_id,
                        TryResolveStaticMethodOnHandle(mem, sidx, fb, loc));
  if (!static_id.has_value()) {
    return std::optional<ir::IrStmtPtr>{std::nullopt};
  }
  ir::TaskCallIrStmt tc;
  tc.subprogram_id = *static_id;
  SVPP_RETURN_IF_ERROR(LowerOrderedCallArgs(*static_id, call.args, call.arg_names, sidx, fb,
                                            pkg_ctx, loc, tc.args, tc.arg_lvals));
  return std::optional<ir::IrStmtPtr>{
      std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(tc), .loc = loc})};
}

SignalId Lowerer::RegisterStaticLocalSignal(const lang::VarDecl& lv, const lang::ResolvedType& lrt,
                                            std::string name, std::string full_path,
                                            std::optional<size_t> sidx) {
  const SignalId ssid(static_cast<uint32_t>(design_.signals.size()));
  ir::HvlKind hk = ClassifyHvlKind(lrt, {}, sidx);
  bool key_is_str = false;
  const bool elem_is_str = (lrt.kind == lang::BaseTypeKind::kString);
  ClassId key_cid = ClassId::Invalid();
  std::optional<uint32_t> key_eid;
  if (!lv.unpacked_dims.empty()) {
    const lang::RangeDim& ud = lv.unpacked_dims[0];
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
  }
  ClassId scid = ClassId::Invalid();
  if (hk == ir::HvlKind::kClassObject ||
      ((hk == ir::HvlKind::kQueue || hk == ir::HvlKind::kDynArray ||
        hk == ir::HvlKind::kAssocArray) &&
       lrt.kind == lang::BaseTypeKind::kNamed)) {
    if (const auto cit = LookupClassByName(lrt.type_name, sidx); cit.has_value()) {
      scid = *cit;
    }
  }
  Logic4 init_val = (hk != ir::HvlKind::kNone)
                        ? Logic4::Zero(64, false)
                        : ComputeStructDefaultInit(&lv.type, lrt, sidx, lv.name);
  if (lv.init != nullptr && hk == ir::HvlKind::kNone) {
    if (lrt.kind == lang::BaseTypeKind::kReal) {
      if (const auto* rl = std::get_if<lang::RealLiteralExpr>(&lv.init->node); rl != nullptr) {
        init_val = Logic4::FromU64(64, std::bit_cast<uint64_t>(rl->value), false);
      }
    } else if (auto cv = EvalStaticLogic(*lv.init, sidx.value_or(0)); cv.has_value()) {
      init_val = cv->Resize(lrt.width, lrt.is_signed);
    }
  }
  const ScopeId owner_scope = sidx.has_value() ? scopes_[*sidx].scope_id : ScopeId(0);
  design_.signals.push_back(ir::SimSignal{
      .id = ssid,
      .scope = owner_scope,
      .name = std::move(name),
      .full_path = std::move(full_path),
      .width = (hk != ir::HvlKind::kNone) ? 64u : lrt.width,
      .msb = (hk != ir::HvlKind::kNone) ? 63 : lrt.msb,
      .lsb = (hk != ir::HvlKind::kNone) ? 0 : lrt.lsb,
      .is_signed = (hk != ir::HvlKind::kNone) ? false : lrt.is_signed,
      .four_state = (hk != ir::HvlKind::kNone) ? false : lrt.four_state,
      .net_kind = NetKind::kVar,
      .hvl_kind = hk,
      .class_id = scid,
      .enum_id = (hk == ir::HvlKind::kNone) ? RegisterEnumType(lrt) : std::nullopt,
      .hvl_key_is_string = key_is_str,
      .hvl_key_class_id = key_cid,
      .hvl_key_enum_id = key_eid,
      .hvl_elem_is_string = elem_is_str,
      .hvl_elem_kind =
          lv.unpacked_dims.size() == 1u && ClassifyHvlKind(lrt, {}, sidx) == ir::HvlKind::kProcess
              ? ir::HvlKind::kProcess
              : LookupInnerElemHvlKind(lv.type, lv.unpacked_dims, sidx),
      .hvl_elem_width = lrt.width,
      .hvl_elem_signed = lrt.is_signed,
      .queue_capacity = QueueCapacity(lv.unpacked_dims, sidx.value_or(0)),
      .elem_queue_capacity = InnerQueueCapacity(lv.type, lv.unpacked_dims, sidx),
      .is_port = false,
      .is_inout = false,
      .init_val = std::move(init_val),
      .backing_net = NetId::Invalid(),
      .loc = lv.loc,
      .is_real = (lrt.kind == lang::BaseTypeKind::kReal) && hk == ir::HvlKind::kNone,
  });
  if (lv.unpacked_dims.size() == 1u) {
    BindStaticProcessArray(design_.signals.back(), lv.unpacked_dims[0], sidx.value_or(0));
  }
  return ssid;
}

}  // namespace svpp::frontend::detail
