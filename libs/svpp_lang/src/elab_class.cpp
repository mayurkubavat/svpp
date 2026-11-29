#include "elab_class.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <deque>
#include <unordered_set>

namespace svpp::lang {

std::string FormatClassSpecMangledName(std::string_view base_name,
                                       const std::vector<ClassSpecArg>& args) {
  std::string mangled(base_name);
  mangled += "#(";
  for (size_t i = 0; i < args.size(); ++i) {
    const ClassSpecArg& a = args[i];
    if (i > 0u) {
      mangled += ',';
    }
    if (!a.param_name.empty()) {
      mangled += "." + a.param_name + "=";
    }
    if (a.is_type) {
      mangled += fmt::format("T{}_{}_{}_{}", static_cast<int>(a.type_val.kind), a.type_val.width,
                             a.type_val.is_signed ? "s" : "u", a.type_val.type_name);
    } else if (a.is_string) {
      mangled += fmt::format("S\"{}\"", a.string_val);
    } else {
      const auto v = static_cast<int64_t>(a.value_val.Resize(64, true).ToU64().value_or(0));
      mangled += std::to_string(v);
    }
  }
  mangled += ')';
  return mangled;
}

namespace detail {

namespace {

struct SubstEnv {
  std::unordered_map<std::string, ResolvedType> type_params;
  std::unordered_map<std::string, Logic4> val_params;
  std::unordered_map<std::string, std::string> str_params;
};

class SpecDiscoverer {
 public:
  SpecDiscoverer(const CompilationUnit& unit,
                 const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
                 const ElabScopeEnv& unit_scope,
                 std::unordered_map<std::string, ClassSpecialization>& specs)
      : unit_(unit), pkg_envs_(pkg_envs), unit_scope_(unit_scope), specs_(specs) {}

  void Run() {
    // 1. Index every ClassDecl in packages, $unit, and modules.
    for (const PackageDecl& pkg : unit_.packages) {
      for (const ModuleItem& item : pkg.items) {
        if (const auto* cls = std::get_if<ClassDecl>(&item.node); cls != nullptr) {
          classes_.emplace(cls->name, cls);
        }
      }
    }
    for (const ModuleItem& item : unit_.unit_items) {
      if (const auto* cls = std::get_if<ClassDecl>(&item.node); cls != nullptr) {
        classes_.emplace(cls->name, cls);
      }
    }
    for (const ModuleDecl& mod : unit_.modules) {
      for (const ModuleItem& item : mod.items) {
        if (const auto* cls = std::get_if<ClassDecl>(&item.node); cls != nullptr) {
          classes_.emplace(cls->name, cls);
        }
      }
    }

    // Seed worklist with any specializations already recorded during module elaboration.
    for (const auto& [mangled, _] : specs_) {
      Enqueue(mangled);
    }

    // 2. Scan all non-parameterized classes and all module/package/unit items.
    const SubstEnv empty_env;
    for (const auto& [cname, cls] : classes_) {
      (void)cname;
      if (cls->params.empty()) {
        ScanClassBody(*cls, empty_env);
      }
    }
    for (const PackageDecl& pkg : unit_.packages) {
      ScanModuleItems(pkg.items, empty_env);
    }
    ScanModuleItems(unit_.unit_items, empty_env);
    for (const ModuleDecl& mod : unit_.modules) {
      ScanModuleItems(mod.items, empty_env);
    }

    // 3. Fixed-point expansion of discovered specializations (cap at 512 to guard recursion).
    size_t expanded = 0;
    while (!worklist_.empty() && expanded < 512u) {
      const std::string mangled = std::move(worklist_.front());
      worklist_.pop_front();
      const auto sit = specs_.find(mangled);
      if (sit == specs_.end()) {
        continue;
      }
      const auto cit = classes_.find(sit->second.base_class_name);
      if (cit == classes_.end()) {
        continue;
      }
      ++expanded;
      const ClassDecl& cls = *cit->second;
      const SubstEnv senv = BuildSubstEnv(cls, sit->second);
      ScanClassBody(cls, senv);
    }
  }

 private:
  void Enqueue(const std::string& mangled) {
    if (queued_.insert(mangled).second) {
      worklist_.push_back(mangled);
    }
  }

  [[nodiscard]] bool IsClassOrTypeParam(std::string_view name, const SubstEnv& senv) const {
    if (senv.type_params.contains(std::string(name))) {
      return true;
    }
    if (classes_.contains(std::string(name))) {
      return true;
    }
    if (unit_scope_.typedefs.contains(std::string(name))) {
      return true;
    }
    for (const auto& [pname, penv] : pkg_envs_) {
      (void)pname;
      if (penv.typedefs.contains(std::string(name))) {
        return true;
      }
    }
    return false;
  }

  ResolvedType ResolveSimpleType(const DataType& dt, const SubstEnv& senv) {
    if (dt.kind == BaseTypeKind::kNamed && dt.class_param_args.empty()) {
      if (const auto tit = senv.type_params.find(dt.type_name); tit != senv.type_params.end()) {
        return tit->second;
      }
      if (const auto uit = unit_scope_.typedefs.find(dt.type_name);
          uit != unit_scope_.typedefs.end()) {
        return uit->second;
      }
      for (const auto& [pname, penv] : pkg_envs_) {
        (void)pname;
        if (const auto pit = penv.typedefs.find(dt.type_name); pit != penv.typedefs.end()) {
          return pit->second;
        }
      }
    }

    ResolvedType rt;
    rt.kind = dt.kind;
    rt.is_signed = dt.is_signed;
    rt.type_name = dt.type_name;
    rt.modport_name = dt.modport_name;

    switch (dt.kind) {
      case BaseTypeKind::kInt:
        rt.width = 32;
        rt.is_signed = !dt.explicit_unsigned;
        rt.four_state = false;
        break;
      case BaseTypeKind::kInteger:
        rt.width = 32;
        rt.is_signed = !dt.explicit_unsigned;
        rt.four_state = true;
        break;
      case BaseTypeKind::kShortint:
        rt.width = 16;
        rt.is_signed = !dt.explicit_unsigned;
        rt.four_state = false;
        break;
      case BaseTypeKind::kLongint:
        rt.width = 64;
        rt.is_signed = !dt.explicit_unsigned;
        rt.four_state = false;
        break;
      case BaseTypeKind::kByte:
        rt.width = 8;
        rt.is_signed = !dt.explicit_unsigned;
        rt.four_state = false;
        break;
      case BaseTypeKind::kTime:
        rt.width = 64;
        rt.four_state = true;
        break;
      case BaseTypeKind::kBit:
        rt.width = 1;
        rt.four_state = false;
        break;
      case BaseTypeKind::kString:
      case BaseTypeKind::kEvent:
      case BaseTypeKind::kChandle:
      case BaseTypeKind::kVirtualInterface:
      case BaseTypeKind::kNamed:
        rt.width = 64;
        rt.four_state = false;
        break;
      default:
        rt.width = 1;
        rt.four_state = true;
        break;
    }

    if (!dt.packed_dims.empty() && dt.packed_dims[0].msb != nullptr &&
        dt.packed_dims[0].lsb != nullptr) {
      const auto hi = EvalElabConstI64(*dt.packed_dims[0].msb, unit_scope_, pkg_envs_);
      const auto lo = EvalElabConstI64(*dt.packed_dims[0].lsb, unit_scope_, pkg_envs_);
      if (hi.has_value() && lo.has_value()) {
        rt.width = static_cast<uint32_t>(std::abs(*hi - *lo) + 1);
        rt.msb = static_cast<int32_t>(*hi);
        rt.lsb = static_cast<int32_t>(*lo);
      }
    }

    if (dt.kind == BaseTypeKind::kNamed && !dt.class_param_args.empty()) {
      rt.type_name = RegisterSpec(dt.type_name, dt.class_param_args, senv);
    }
    return rt;
  }

  std::string RegisterSpec(const std::string& base_name, const std::vector<ClassParamArg>& ast_args,
                           const SubstEnv& senv) {
    if (!classes_.contains(base_name)) {
      return base_name;
    }
    const ClassDecl& cls = *classes_[base_name];
    std::vector<ClassSpecArg> resolved_args;
    resolved_args.reserve(ast_args.size());

    for (size_t i = 0; i < ast_args.size(); ++i) {
      const ClassParamArg& arg = ast_args[i];
      ClassSpecArg sa;
      sa.param_name = arg.param_name;

      // Look up target param declaration to know if it's a type or string param.
      const ParamDecl* pdecl = nullptr;
      if (!arg.param_name.empty()) {
        for (const ParamDecl& p : cls.params) {
          if (p.name == arg.param_name) {
            pdecl = &p;
            break;
          }
        }
      } else if (i < cls.params.size()) {
        pdecl = &cls.params[i];
      }

      if (arg.is_type && arg.type_val != nullptr) {
        sa.is_type = true;
        sa.type_val = ResolveSimpleType(*arg.type_val, senv);
      } else if (arg.expr_val != nullptr) {
        if (const auto* sl = std::get_if<StringLiteralExpr>(&arg.expr_val->node); sl != nullptr) {
          sa.is_string = true;
          sa.string_val = sl->value;
        } else if (const auto* id = std::get_if<IdentExpr>(&arg.expr_val->node); id != nullptr) {
          if (const auto sit = senv.str_params.find(id->name); sit != senv.str_params.end()) {
            sa.is_string = true;
            sa.string_val = sit->second;
          } else if (const auto vit = senv.val_params.find(id->name);
                     vit != senv.val_params.end()) {
            sa.value_val = vit->second;
          } else if ((pdecl != nullptr && pdecl->is_type_param) ||
                     IsClassOrTypeParam(id->name, senv)) {
            DataType ndt;
            ndt.kind = BaseTypeKind::kNamed;
            ndt.type_name = id->name;
            ndt.package_name = id->package_scope;
            sa.is_type = true;
            sa.type_val = ResolveSimpleType(ndt, senv);
          } else if (auto iv = EvalElabConstI64(*arg.expr_val, unit_scope_, pkg_envs_);
                     iv.has_value()) {
            sa.value_val = Logic4::FromI64(32, *iv, true);
          } else {
            DataType ndt;
            ndt.kind = BaseTypeKind::kNamed;
            ndt.type_name = id->name;
            sa.is_type = true;
            sa.type_val = ResolveSimpleType(ndt, senv);
          }
        } else if (auto iv = EvalElabConstI64(*arg.expr_val, unit_scope_, pkg_envs_);
                   iv.has_value()) {
          sa.value_val = Logic4::FromI64(32, *iv, true);
        }
      }
      resolved_args.push_back(std::move(sa));
    }

    const std::string mangled = FormatClassSpecMangledName(base_name, resolved_args);
    if (!specs_.contains(mangled)) {
      specs_.emplace(mangled, ClassSpecialization{
                                  .mangled_name = mangled,
                                  .base_class_name = base_name,
                                  .args = std::move(resolved_args),
                              });
      Enqueue(mangled);
    }
    return mangled;
  }

  SubstEnv BuildSubstEnv(const ClassDecl& cls, const ClassSpecialization& spec) {
    SubstEnv senv;
    // Defaults first (evaluated in order so `type RSP = REQ` works!).
    for (const ParamDecl& p : cls.params) {
      if (p.is_type_param) {
        senv.type_params.insert_or_assign(p.name, ResolveSimpleType(p.type, senv));
      } else if (p.default_value != nullptr) {
        if (const auto* sl = std::get_if<StringLiteralExpr>(&p.default_value->node);
            sl != nullptr) {
          senv.str_params.insert_or_assign(p.name, sl->value);
        } else if (auto iv = EvalElabConstI64(*p.default_value, unit_scope_, pkg_envs_);
                   iv.has_value()) {
          senv.val_params.insert_or_assign(p.name, Logic4::FromI64(32, *iv, true));
        }
      }
    }
    // Apply specialization overrides.
    for (size_t i = 0; i < spec.args.size(); ++i) {
      const ClassSpecArg& a = spec.args[i];
      const ParamDecl* target = nullptr;
      if (!a.param_name.empty()) {
        for (const ParamDecl& p : cls.params) {
          if (p.name == a.param_name) {
            target = &p;
            break;
          }
        }
      } else if (i < cls.params.size()) {
        target = &cls.params[i];
      }
      if (target == nullptr) {
        continue;
      }
      if (target->is_type_param || a.is_type) {
        senv.type_params.insert_or_assign(target->name, a.type_val);
      } else if (a.is_string) {
        senv.str_params.insert_or_assign(target->name, a.string_val);
      } else {
        senv.val_params.insert_or_assign(target->name, a.value_val);
      }
    }
    // Re-resolve any defaulted type param that referenced an earlier param (e.g. `type RSP = REQ`).
    for (size_t i = spec.args.size(); i < cls.params.size(); ++i) {
      const ParamDecl& p = cls.params[i];
      if (p.is_type_param && p.type.kind == BaseTypeKind::kNamed) {
        if (const auto tit = senv.type_params.find(p.type.type_name);
            tit != senv.type_params.end()) {
          senv.type_params.insert_or_assign(p.name, tit->second);
        }
      }
    }
    return senv;
  }

  void ScanDataType(const DataType& dt, const SubstEnv& senv) {
    if (dt.kind == BaseTypeKind::kNamed && !dt.class_param_args.empty()) {
      (void)RegisterSpec(dt.type_name, dt.class_param_args, senv);
    }
  }

  void ScanExpr(const Expr* e, const SubstEnv& senv) {
    if (e == nullptr) {
      return;
    }
    std::visit(
        [&](const auto& node) {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, IdentExpr>) {
            for (const ScopeSegment& seg : node.scope_chain) {
              if (!seg.param_args.empty()) {
                (void)RegisterSpec(seg.name, seg.param_args, senv);
              }
            }
          } else if constexpr (std::is_same_v<T, MemberExpr>) {
            ScanExpr(node.base.get(), senv);
          } else if constexpr (std::is_same_v<T, IndexExpr>) {
            ScanExpr(node.base.get(), senv);
            ScanExpr(node.index.get(), senv);
          } else if constexpr (std::is_same_v<T, SliceExpr>) {
            ScanExpr(node.base.get(), senv);
            ScanExpr(node.lhs.get(), senv);
            ScanExpr(node.rhs.get(), senv);
          } else if constexpr (std::is_same_v<T, UnaryExpr>) {
            ScanExpr(node.operand.get(), senv);
          } else if constexpr (std::is_same_v<T, BinaryExpr>) {
            ScanExpr(node.lhs.get(), senv);
            ScanExpr(node.rhs.get(), senv);
          } else if constexpr (std::is_same_v<T, TernaryExpr>) {
            ScanExpr(node.cond.get(), senv);
            ScanExpr(node.then_expr.get(), senv);
            ScanExpr(node.else_expr.get(), senv);
          } else if constexpr (std::is_same_v<T, CallExpr>) {
            ScanExpr(node.callee.get(), senv);
            for (const ExprPtr& a : node.args) {
              ScanExpr(a.get(), senv);
            }
          } else if constexpr (std::is_same_v<T, CastExpr>) {
            ScanExpr(node.operand.get(), senv);
          } else if constexpr (std::is_same_v<T, NewExpr>) {
            ScanExpr(node.array_size.get(), senv);
            for (const ExprPtr& a : node.args) {
              ScanExpr(a.get(), senv);
            }
          } else if constexpr (std::is_same_v<T, ConcatExpr> || std::is_same_v<T, ReplicateExpr>) {
            for (const ExprPtr& el : node.elements) {
              ScanExpr(el.get(), senv);
            }
          }
        },
        e->node);
  }

  void ScanStmt(const Stmt* s, const SubstEnv& senv) {
    if (s == nullptr) {
      return;
    }
    std::visit(
        [&](const auto& node) {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, BlockStmt>) {
            for (const VarDecl& lv : node.local_vars) {
              ScanDataType(lv.type, senv);
              ScanExpr(lv.init.get(), senv);
            }
            for (const StmtPtr& st : node.stmts) {
              ScanStmt(st.get(), senv);
            }
          } else if constexpr (std::is_same_v<T, ForkStmt>) {
            for (const StmtPtr& br : node.branches) {
              ScanStmt(br.get(), senv);
            }
          } else if constexpr (std::is_same_v<T, AssignStmt>) {
            ScanExpr(node.lhs.get(), senv);
            ScanExpr(node.rhs.get(), senv);
          } else if constexpr (std::is_same_v<T, ExprStmt>) {
            ScanExpr(node.expr.get(), senv);
          } else if constexpr (std::is_same_v<T, IfStmt>) {
            ScanExpr(node.cond.get(), senv);
            ScanStmt(node.then_branch.get(), senv);
            ScanStmt(node.else_branch.get(), senv);
          } else if constexpr (std::is_same_v<T, CaseStmt>) {
            ScanExpr(node.selector.get(), senv);
            for (const CaseItem& ci : node.items) {
              ScanStmt(ci.body.get(), senv);
            }
          } else if constexpr (std::is_same_v<T, ForStmt>) {
            for (const VarDecl& iv : node.init_vars) {
              ScanDataType(iv.type, senv);
              ScanExpr(iv.init.get(), senv);
            }
            for (const StmtPtr& st : node.init_stmts) {
              ScanStmt(st.get(), senv);
            }
            ScanExpr(node.cond.get(), senv);
            for (const StmtPtr& st : node.step_stmts) {
              ScanStmt(st.get(), senv);
            }
            ScanStmt(node.body.get(), senv);
          } else if constexpr (std::is_same_v<T, ForeachStmt>) {
            ScanExpr(node.array_expr.get(), senv);
            ScanStmt(node.body.get(), senv);
          } else if constexpr (std::is_same_v<T, WhileStmt> || std::is_same_v<T, RepeatStmt> ||
                               std::is_same_v<T, ForeverStmt> || std::is_same_v<T, DelayStmt> ||
                               std::is_same_v<T, EventCtrlStmt> ||
                               std::is_same_v<T, CycleDelayStmt>) {
            ScanStmt(node.body.get(), senv);
          } else if constexpr (std::is_same_v<T, WaitStmt>) {
            ScanExpr(node.cond.get(), senv);
            ScanStmt(node.body.get(), senv);
          } else if constexpr (std::is_same_v<T, ReturnStmt>) {
            ScanExpr(node.value.get(), senv);
          } else if constexpr (std::is_same_v<T, ImmediateAssertStmt>) {
            ScanExpr(node.cond.get(), senv);
            ScanStmt(node.pass_stmt.get(), senv);
            ScanStmt(node.fail_stmt.get(), senv);
          }
        },
        s->node);
  }

  void ScanSubprogram(const SubprogramDecl& sub, const SubstEnv& senv) {
    ScanDataType(sub.return_type, senv);
    for (const SubprogramArg& a : sub.args) {
      ScanDataType(a.type, senv);
      ScanExpr(a.default_value.get(), senv);
    }
    for (const VarDecl& lv : sub.local_vars) {
      ScanDataType(lv.type, senv);
      ScanExpr(lv.init.get(), senv);
    }
    for (const StmtPtr& st : sub.body) {
      ScanStmt(st.get(), senv);
    }
  }

  void ScanClassBody(const ClassDecl& cls, const SubstEnv& senv) {
    SubstEnv local_env = senv;
    if (!cls.base_name.empty() && !cls.base_param_args.empty()) {
      (void)RegisterSpec(cls.base_name, cls.base_param_args, local_env);
    }
    for (const TypedefDecl& td : cls.typedefs) {
      ResolvedType trt = ResolveSimpleType(td.type, local_env);
      local_env.type_params.insert_or_assign(td.name, std::move(trt));
    }
    for (const VarDecl& f : cls.fields) {
      ScanDataType(f.type, local_env);
      ScanExpr(f.init.get(), local_env);
    }
    for (const SubprogramDecl& m : cls.methods) {
      ScanSubprogram(m, local_env);
    }
  }

  void ScanModuleItems(const std::vector<ModuleItem>& items, const SubstEnv& senv) {
    for (const ModuleItem& item : items) {
      if (const auto* vd = std::get_if<VarDecl>(&item.node); vd != nullptr) {
        ScanDataType(vd->type, senv);
        ScanExpr(vd->init.get(), senv);
      } else if (const auto* td = std::get_if<TypedefDecl>(&item.node); td != nullptr) {
        ScanDataType(td->type, senv);
      } else if (const auto* proc = std::get_if<ProcessDecl>(&item.node); proc != nullptr) {
        ScanStmt(proc->body.get(), senv);
      } else if (const auto* sub = std::get_if<SubprogramDecl>(&item.node); sub != nullptr) {
        ScanSubprogram(*sub, senv);
      }
    }
  }

  const CompilationUnit& unit_;
  const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs_;
  const ElabScopeEnv& unit_scope_;
  std::unordered_map<std::string, ClassSpecialization>& specs_;
  std::unordered_map<std::string, const ClassDecl*> classes_;
  std::deque<std::string> worklist_;
  std::unordered_set<std::string> queued_;
};

}  // namespace

void DiscoverAllClassSpecializations(const CompilationUnit& unit,
                                     const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
                                     const ElabScopeEnv& unit_scope,
                                     std::unordered_map<std::string, ClassSpecialization>& specs) {
  SpecDiscoverer disc(unit, pkg_envs, unit_scope, specs);
  disc.Run();
}

}  // namespace detail

}  // namespace svpp::lang
