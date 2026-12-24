/**
 * @file lower_class_iface.cpp
 * @brief IEEE 1800-2023 §8.26 interface-class contract validation and class hierarchy legality
 * checks.
 */
#include <fmt/format.h>

#include <algorithm>
#include <unordered_set>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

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

Status Lowerer::ValidateInterfaceContracts(ClassId cid) {
  const auto& root = *class_ast_by_id_[cid.Index()];
  if (root.implements_list.empty() && (!root.is_interface_class || root.base_name.empty())) {
    return OkStatus();
  }
  const ScopedPkgCtx root_pkg_guard(current_pkg_ctx_, (cid.Index() < class_pkg_by_id_.size())
                                                          ? class_pkg_by_id_[cid.Index()]
                                                          : std::string{});
  const auto* owner = class_owner_inst_by_id_[cid.Index()];
  std::optional<size_t> scope;
  if (owner != nullptr) {
    if (const auto it = scope_by_elab_.find(owner); it != scope_by_elab_.end()) {
      scope = it->second;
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
        } else if (auto value = EvalStaticLogic(*expr, scope.value_or(scopes_.size()));
                   value.has_value()) {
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
    const ScopedPkgCtx cur_pkg_guard(current_pkg_ctx_, (current.Index() < class_pkg_by_id_.size())
                                                           ? class_pkg_by_id_[current.Index()]
                                                           : std::string{});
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
      const ResolvedBaseTypedef resolved = ResolveTypedefChainForBase(current, name, scope);
      const auto parent = LookupClassByName(resolved.base_name, scope);
      if (!parent || !design_.classes[parent->Index()].is_interface_class) {
        return OkStatus();
      }
      const bool use_td_args = args.empty() && resolved.param_args != nullptr;
      const auto& eff_args = use_td_args ? *resolved.param_args : args;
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
      std::string identity;
      {
        const ScopedPkgCtx td_pkg_guard(current_pkg_ctx_, (use_td_args || !resolved.def_pkg.empty())
                                                              ? resolved.def_pkg
                                                              : current_pkg_ctx_);
        identity = specialize(*parent, eff_args, env, current, next);
      }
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
        (owner && owner->FindTypedef(name) != nullptr)) {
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

}  // namespace svpp::frontend::detail
