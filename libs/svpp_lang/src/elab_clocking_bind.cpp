// =============================================================================
// elab_clocking_bind.cpp — Elaboration for §14 Clocking, §23.11 Bind, §25 Interface/Modport
// =============================================================================

#include "elab_clocking_bind.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cstdlib>
#include <deque>
#include <unordered_set>
#include <utility>

namespace svpp::lang::detail {

namespace {

constexpr int64_t kMaxInstanceArrayElems = 4096;

struct PendingBind {
  std::string enclosing_path;
  std::unordered_map<std::string, ConstValue> enclosing_params;
  const BindDecl* decl = nullptr;
};

void CollectInstanceBinds(const ElaboratedInstance& inst, std::vector<PendingBind>& out) {
  for (const BindDecl* bd : inst.binds) {
    out.push_back(
        PendingBind{.enclosing_path = inst.full_path, .enclosing_params = inst.params, .decl = bd});
  }
  for (const ElaboratedInstance& child : inst.children) {
    CollectInstanceBinds(child, out);
  }
}

void CollectMatchingTargetPaths(const ElaboratedInstance& inst, const BindDecl& bd,
                                const std::string& enclosing_path, bool is_module_target,
                                std::vector<std::string>& out_paths) {
  bool matched = false;
  if (is_module_target) {
    if (inst.module_name == bd.target_scope) {
      if (bd.target_instances.empty()) {
        matched = true;
      } else {
        for (const std::string& filter : bd.target_instances) {
          if (inst.inst_name == filter || inst.full_path == filter ||
              (inst.full_path.size() > filter.size() && inst.full_path.ends_with("." + filter))) {
            matched = true;
            break;
          }
        }
      }
    }
  } else {
    if (inst.full_path == bd.target_scope) {
      matched = true;
    } else if (!enclosing_path.empty() &&
               inst.full_path == enclosing_path + "." + bd.target_scope) {
      matched = true;
    }
  }
  if (matched) {
    out_paths.push_back(inst.full_path);
  }
  for (const ElaboratedInstance& child : inst.children) {
    CollectMatchingTargetPaths(child, bd, enclosing_path, is_module_target, out_paths);
  }
}

ElaboratedInstance* FindInstanceByPath(ElaboratedInstance& inst, std::string_view path) {
  if (inst.full_path == path) {
    return &inst;
  }
  for (ElaboratedInstance& child : inst.children) {
    if (ElaboratedInstance* found = FindInstanceByPath(child, path); found != nullptr) {
      return found;
    }
  }
  return nullptr;
}

ElaboratedInstance* FindInstanceInRoots(std::vector<ElaboratedInstance>& roots,
                                        std::string_view path) {
  for (ElaboratedInstance& root : roots) {
    if (ElaboratedInstance* found = FindInstanceByPath(root, path); found != nullptr) {
      return found;
    }
  }
  return nullptr;
}

bool HasModportOnInterface(const ModuleDecl& iface, std::string_view mp_name) {
  for (const ModuleItem& item : iface.items) {
    if (const auto* mp = std::get_if<ModportDecl>(&item.node); mp != nullptr) {
      if (mp->name == mp_name) {
        return true;
      }
    }
  }
  return false;
}

std::vector<std::string_view> CollectModportNames(const ModuleDecl& iface) {
  std::vector<std::string_view> names;
  for (const ModuleItem& item : iface.items) {
    if (const auto* mp = std::get_if<ModportDecl>(&item.node); mp != nullptr) {
      names.push_back(mp->name);
    }
  }
  return names;
}

Status ValidateInstanceModportsAndClocking(
    const ElaboratedInstance& inst,
    const std::unordered_map<std::string, const ModuleDecl*>& modules) {
  auto check_sig = [&](const ElaboratedSignal& sig) -> Status {
    if (sig.type.modport_name.empty()) {
      return OkStatus();
    }
    const std::string base_iface = StripInterfaceParamSuffix(sig.type.type_name);
    const auto mit = modules.find(base_iface);
    if (mit != modules.end() && mit->second->is_interface) {
      if (!HasModportOnInterface(*mit->second, sig.type.modport_name)) {
        return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                           fmt::format("unknown modport '{}' on interface '{}'",
                                                       sig.type.modport_name, base_iface),
                                           sig.loc)
                                   .WithSuggestions(DidYouMean(sig.type.modport_name,
                                                               CollectModportNames(*mit->second))));
      }
    }
    return OkStatus();
  };

  for (const ElaboratedSignal& p : inst.ports) {
    SVPP_RETURN_IF_ERROR(check_sig(p));
  }
  for (const ElaboratedSignal& s : inst.signals) {
    SVPP_RETURN_IF_ERROR(check_sig(s));
  }

  for (const ClockingDecl* cb : inst.clockings) {
    if (!cb->is_default_ref) {
      continue;
    }
    bool found = false;
    if (cb->default_ref_scope.empty()) {
      for (const ClockingDecl* cand : inst.clockings) {
        if (!cand->is_default_ref && cand->name == cb->name) {
          found = true;
          break;
        }
      }
    } else {
      for (const ElaboratedInstance& ch : inst.children) {
        if (ch.inst_name == cb->default_ref_scope) {
          for (const ClockingDecl* cand : ch.clockings) {
            if (!cand->is_default_ref && cand->name == cb->name) {
              found = true;
              break;
            }
          }
          break;
        }
      }
    }
    if (!found) {
      const std::string qname =
          cb->default_ref_scope.empty() ? cb->name : (cb->default_ref_scope + "." + cb->name);
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration,
                      fmt::format("default clocking target '{}' not found in scope '{}'", qname,
                                  inst.full_path),
                      cb->loc));
    }
  }

  for (const ElaboratedInstance& child : inst.children) {
    SVPP_RETURN_IF_ERROR(ValidateInstanceModportsAndClocking(child, modules));
  }
  return OkStatus();
}

std::string FormatConstValCompact(const ConstValue& cv) {
  if (const auto* sv = std::get_if<std::string>(&cv); sv != nullptr) {
    return fmt::format("S\"{}\"", *sv);
  }
  const auto& lv = std::get<Logic4>(cv);
  const auto v = static_cast<int64_t>(lv.Resize(64, true).ToU64().value_or(0));
  return std::to_string(v);
}

class VifSpecScanner {
 public:
  VifSpecScanner(const CompilationUnit& unit,
                 const std::unordered_map<std::string, const ModuleDecl*>& modules,
                 const ElabScopeEnv& unit_scope,
                 const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
                 std::unordered_map<std::string, ClassSpecialization>& specs)
      : unit_(unit),
        modules_(modules),
        unit_scope_(unit_scope),
        pkg_envs_(pkg_envs),
        specs_(specs) {}

  void Run() {
    for (const PackageDecl& pkg : unit_.packages) {
      IndexClasses(pkg.items);
    }
    IndexClasses(unit_.unit_items);
    for (const ModuleDecl& mod : unit_.modules) {
      IndexClasses(mod.items);
    }

    // Scan top-level scopes with empty parameter substitution.
    for (const PackageDecl& pkg : unit_.packages) {
      ScanItems(pkg.items, unit_scope_);
    }
    ScanItems(unit_.unit_items, unit_scope_);
    for (const ModuleDecl& mod : unit_.modules) {
      ElabScopeEnv mod_env = unit_scope_;
      for (const ParamDecl& p : mod.params) {
        if (!p.is_type_param && p.default_value != nullptr) {
          if (auto cv = EvalElabConst(*p.default_value, mod_env, pkg_envs_); cv.has_value()) {
            mod_env.params.insert_or_assign(p.name, std::move(*cv));
          }
        }
      }
      for (const ModuleItem& item : mod.items) {
        if (const auto* p = std::get_if<ParamDecl>(&item.node);
            p != nullptr && !p->is_type_param && p->default_value != nullptr) {
          if (auto cv = EvalElabConst(*p->default_value, mod_env, pkg_envs_); cv.has_value()) {
            mod_env.params.insert_or_assign(p->name, std::move(*cv));
          }
        }
      }
      ScanItems(mod.items, mod_env);
    }

    // Scan existing parameterized class specializations (e.g. `Driver#(32)` using
    // `uvm_config_db#(virtual my_if#(W))`)!
    std::vector<ClassSpecialization> existing;
    existing.reserve(specs_.size());
    for (const auto& [_, spec] : specs_) {
      existing.push_back(spec);
    }
    for (const ClassSpecialization& spec : existing) {
      const auto cit = classes_.find(spec.base_class_name);
      if (cit == classes_.end()) {
        continue;
      }
      const ClassDecl& cls = *cit->second;
      ElabScopeEnv cls_env = unit_scope_;
      for (const ParamDecl& p : cls.params) {
        if (!p.is_type_param && p.default_value != nullptr) {
          if (auto cv = EvalElabConst(*p.default_value, cls_env, pkg_envs_); cv.has_value()) {
            cls_env.params.insert_or_assign(p.name, std::move(*cv));
          }
        }
      }
      for (size_t i = 0; i < spec.args.size(); ++i) {
        const ClassSpecArg& a = spec.args[i];
        const ParamDecl* pd = nullptr;
        if (!a.param_name.empty()) {
          for (const ParamDecl& p : cls.params) {
            if (p.name == a.param_name) {
              pd = &p;
              break;
            }
          }
        } else if (i < cls.params.size()) {
          pd = &cls.params[i];
        }
        if (pd != nullptr && !pd->is_type_param) {
          if (a.is_string) {
            cls_env.params.insert_or_assign(pd->name, a.string_val);
          } else {
            cls_env.params.insert_or_assign(pd->name, a.value_val);
          }
        }
      }
      ScanClass(cls, cls_env);
    }
  }

 private:
  void IndexClasses(const std::vector<ModuleItem>& items) {
    for (const ModuleItem& item : items) {
      if (const auto* cls = std::get_if<ClassDecl>(&item.node); cls != nullptr) {
        classes_.emplace(cls->name, cls);
      }
    }
  }

  void TryRecordVifSpec(std::string_view base_cls, const std::vector<ClassParamArg>& ast_args,
                        const ElabScopeEnv& env) {
    if (ast_args.empty()) {
      return;
    }
    bool has_param_vif = false;
    for (const ClassParamArg& a : ast_args) {
      if (a.is_type && a.type_val != nullptr &&
          a.type_val->kind == BaseTypeKind::kVirtualInterface &&
          !a.type_val->class_param_args.empty()) {
        has_param_vif = true;
        break;
      }
    }
    if (!has_param_vif) {
      return;
    }

    std::vector<ClassSpecArg> resolved;
    resolved.reserve(ast_args.size());
    for (const ClassParamArg& a : ast_args) {
      ClassSpecArg sa;
      sa.param_name = a.param_name;
      if (a.is_type && a.type_val != nullptr) {
        sa.is_type = true;
        sa.type_val.kind = a.type_val->kind;
        sa.type_val.width = 64;
        sa.type_val.four_state = false;
        sa.type_val.modport_name = a.type_val->modport_name;
        if (a.type_val->kind == BaseTypeKind::kVirtualInterface &&
            !a.type_val->class_param_args.empty()) {
          sa.type_val.type_name = FormatVirtualInterfaceTypeName(
              a.type_val->type_name, a.type_val->class_param_args, modules_, env, pkg_envs_);
        } else {
          sa.type_val.type_name = a.type_val->type_name;
        }
      } else if (a.expr_val != nullptr) {
        if (const auto* sl = std::get_if<StringLiteralExpr>(&a.expr_val->node); sl != nullptr) {
          sa.is_string = true;
          sa.string_val = sl->value;
        } else if (auto iv = EvalElabConstI64(*a.expr_val, env, pkg_envs_); iv.has_value()) {
          sa.value_val = Logic4::FromI64(32, *iv, true);
        }
      }
      resolved.push_back(std::move(sa));
    }

    const std::string mangled = FormatClassSpecMangledName(base_cls, resolved);
    if (!specs_.contains(mangled)) {
      specs_.emplace(mangled, ClassSpecialization{.mangled_name = mangled,
                                                  .base_class_name = std::string(base_cls),
                                                  .args = std::move(resolved)});
    }
  }

  void ScanDataType(const DataType& dt, const ElabScopeEnv& env) {
    if (dt.kind == BaseTypeKind::kNamed && !dt.class_param_args.empty()) {
      TryRecordVifSpec(dt.type_name, dt.class_param_args, env);
    }
    for (const ClassParamArg& a : dt.class_param_args) {
      if (a.type_val != nullptr) {
        ScanDataType(*a.type_val, env);
      }
    }
  }

  void ScanExpr(const Expr* e, const ElabScopeEnv& env) {
    if (e == nullptr) {
      return;
    }
    std::visit(
        [&](const auto& node) {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, IdentExpr>) {
            for (const ScopeSegment& seg : node.scope_chain) {
              if (!seg.param_args.empty()) {
                TryRecordVifSpec(seg.name, seg.param_args, env);
              }
            }
          } else if constexpr (std::is_same_v<T, CallExpr>) {
            ScanExpr(node.callee.get(), env);
            for (const ExprPtr& arg : node.args) {
              ScanExpr(arg.get(), env);
            }
          } else if constexpr (std::is_same_v<T, MemberExpr>) {
            ScanExpr(node.base.get(), env);
          } else if constexpr (std::is_same_v<T, UnaryExpr>) {
            ScanExpr(node.operand.get(), env);
          } else if constexpr (std::is_same_v<T, BinaryExpr>) {
            ScanExpr(node.lhs.get(), env);
            ScanExpr(node.rhs.get(), env);
          } else if constexpr (std::is_same_v<T, TernaryExpr>) {
            ScanExpr(node.cond.get(), env);
            ScanExpr(node.then_expr.get(), env);
            ScanExpr(node.else_expr.get(), env);
          } else if constexpr (std::is_same_v<T, IndexExpr>) {
            ScanExpr(node.base.get(), env);
            ScanExpr(node.index.get(), env);
          }
        },
        e->node);
  }

  void ScanStmt(const Stmt* s, const ElabScopeEnv& env) {
    if (s == nullptr) {
      return;
    }
    std::visit(
        [&](const auto& node) {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, BlockStmt>) {
            for (const VarDecl& lv : node.local_vars) {
              ScanDataType(lv.type, env);
              ScanExpr(lv.init.get(), env);
            }
            for (const StmtPtr& sub : node.stmts) {
              ScanStmt(sub.get(), env);
            }
          } else if constexpr (std::is_same_v<T, AssignStmt>) {
            ScanExpr(node.lhs.get(), env);
            ScanExpr(node.rhs.get(), env);
          } else if constexpr (std::is_same_v<T, ExprStmt>) {
            ScanExpr(node.expr.get(), env);
          } else if constexpr (std::is_same_v<T, IfStmt>) {
            ScanExpr(node.cond.get(), env);
            ScanStmt(node.then_branch.get(), env);
            ScanStmt(node.else_branch.get(), env);
          } else if constexpr (std::is_same_v<T, ForkStmt>) {
            for (const StmtPtr& br : node.branches) {
              ScanStmt(br.get(), env);
            }
          } else if constexpr (std::is_same_v<T, ForStmt>) {
            for (const VarDecl& v : node.init_vars) {
              ScanDataType(v.type, env);
            }
            for (const StmtPtr& st : node.init_stmts) {
              ScanStmt(st.get(), env);
            }
            ScanExpr(node.cond.get(), env);
            for (const StmtPtr& st : node.step_stmts) {
              ScanStmt(st.get(), env);
            }
            ScanStmt(node.body.get(), env);
          } else if constexpr (std::is_same_v<T, WhileStmt> || std::is_same_v<T, RepeatStmt> ||
                               std::is_same_v<T, ForeverStmt> || std::is_same_v<T, DelayStmt> ||
                               std::is_same_v<T, EventCtrlStmt> ||
                               std::is_same_v<T, CycleDelayStmt> || std::is_same_v<T, WaitStmt>) {
            ScanStmt(node.body.get(), env);
          } else if constexpr (std::is_same_v<T, ReturnStmt>) {
            ScanExpr(node.value.get(), env);
          }
        },
        s->node);
  }

  void ScanClass(const ClassDecl& cls, const ElabScopeEnv& env) {
    for (const VarDecl& f : cls.fields) {
      ScanDataType(f.type, env);
      ScanExpr(f.init.get(), env);
    }
    for (const SubprogramDecl& m : cls.methods) {
      for (const SubprogramArg& a : m.args) {
        ScanDataType(a.type, env);
      }
      for (const VarDecl& lv : m.local_vars) {
        ScanDataType(lv.type, env);
      }
      for (const StmtPtr& s : m.body) {
        ScanStmt(s.get(), env);
      }
    }
  }

  void ScanItems(const std::vector<ModuleItem>& items, const ElabScopeEnv& env) {
    for (const ModuleItem& item : items) {
      std::visit(
          [&](const auto& node) {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, VarDecl>) {
              ScanDataType(node.type, env);
              ScanExpr(node.init.get(), env);
            } else if constexpr (std::is_same_v<T, ProcessDecl>) {
              ScanStmt(node.body.get(), env);
            } else if constexpr (std::is_same_v<T, SubprogramDecl>) {
              for (const SubprogramArg& a : node.args) {
                ScanDataType(a.type, env);
              }
              for (const StmtPtr& s : node.body) {
                ScanStmt(s.get(), env);
              }
            } else if constexpr (std::is_same_v<T, ClassDecl>) {
              if (node.params.empty()) {
                ScanClass(node, env);
              }
            } else if constexpr (std::is_same_v<T, GenerateIfDecl>) {
              ScanItems(node.then_items, env);
              ScanItems(node.else_items, env);
            } else if constexpr (std::is_same_v<T, GenerateForDecl>) {
              ScanItems(node.body_items, env);
            }
          },
          item.node);
    }
  }

  const CompilationUnit& unit_;
  const std::unordered_map<std::string, const ModuleDecl*>& modules_;
  const ElabScopeEnv& unit_scope_;
  const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs_;
  std::unordered_map<std::string, ClassSpecialization>& specs_;
  std::unordered_map<std::string, const ClassDecl*> classes_;
};

}  // namespace

std::string StripInterfaceParamSuffix(std::string_view type_name) {
  const size_t pos = type_name.find("#(");
  if (pos == std::string_view::npos) {
    return std::string(type_name);
  }
  return std::string(type_name.substr(0, pos));
}

std::string FormatVirtualInterfaceTypeName(
    std::string_view base_name, const std::vector<ClassParamArg>& ast_args,
    const std::unordered_map<std::string, const ModuleDecl*>& modules, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs) {
  if (ast_args.empty()) {
    return std::string(base_name);
  }
  const ModuleDecl* iface_decl = nullptr;
  if (const auto mit = modules.find(std::string(base_name)); mit != modules.end()) {
    iface_decl = mit->second;
  }

  // Evaluate explicitly supplied parameter overrides.
  std::unordered_map<std::string, ConstValue> overrides;
  std::vector<std::pair<std::string, ConstValue>> ordered_fallback;
  for (size_t i = 0; i < ast_args.size(); ++i) {
    const ClassParamArg& arg = ast_args[i];
    std::string pname = arg.param_name;
    if (pname.empty() && iface_decl != nullptr && i < iface_decl->params.size()) {
      pname = iface_decl->params[i].name;
    }
    ConstValue val = Logic4::Zero(32, true);
    if (arg.expr_val != nullptr) {
      if (auto cv = EvalElabConst(*arg.expr_val, env, pkg_envs); cv.has_value()) {
        val = std::move(*cv);
      }
    }
    if (!pname.empty()) {
      overrides.insert_or_assign(pname, val);
    }
    ordered_fallback.emplace_back(pname.empty() ? fmt::format("p{}", i) : pname, std::move(val));
  }

  std::string out(base_name);
  out += "#(";
  if (iface_decl != nullptr && !iface_decl->params.empty()) {
    ElabScopeEnv iface_env = env;
    bool first = true;
    for (const ParamDecl& p : iface_decl->params) {
      if (p.is_type_param || p.is_localparam) {
        continue;
      }
      ConstValue val = Logic4::Zero(32, true);
      if (const auto oit = overrides.find(p.name); oit != overrides.end()) {
        val = oit->second;
      } else if (p.default_value != nullptr) {
        if (auto cv = EvalElabConst(*p.default_value, iface_env, pkg_envs); cv.has_value()) {
          val = std::move(*cv);
        }
      }
      iface_env.params.insert_or_assign(p.name, val);
      if (!first) {
        out += ',';
      }
      first = false;
      out += fmt::format(".{}={}", p.name, FormatConstValCompact(val));
    }
  } else {
    for (size_t i = 0; i < ordered_fallback.size(); ++i) {
      if (i > 0u) {
        out += ',';
      }
      out += fmt::format(".{}={}", ordered_fallback[i].first,
                         FormatConstValCompact(ordered_fallback[i].second));
    }
  }
  out += ')';
  return out;
}

Result<ResolvedArrayIndices> ResolveInstanceArrayIndices(
    const RangeDim& range, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs, SourceLoc loc) {
  ResolvedArrayIndices res;
  if (range.kind == RangeDim::Kind::kSize && range.msb != nullptr) {
    SVPP_ASSIGN_OR_RETURN(const int64_t count, EvalElabConstI64(*range.msb, env, pkg_envs));
    if (count <= 0 || count > kMaxInstanceArrayElems) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration,
                      fmt::format("invalid instance array size {} (expected 1..{})", count,
                                  kMaxInstanceArrayElems),
                      loc));
    }
    res.left = 0;
    res.right = static_cast<int32_t>(count - 1);
    res.indices.reserve(static_cast<size_t>(count));
    for (int64_t i = 0; i < count; ++i) {
      res.indices.push_back(static_cast<int32_t>(i));
    }
    return res;
  }
  if (range.kind == RangeDim::Kind::kRange && range.msb != nullptr && range.lsb != nullptr) {
    SVPP_ASSIGN_OR_RETURN(const int64_t l, EvalElabConstI64(*range.msb, env, pkg_envs));
    SVPP_ASSIGN_OR_RETURN(const int64_t r, EvalElabConstI64(*range.lsb, env, pkg_envs));
    const int64_t count = std::abs(l - r) + 1;
    if (count <= 0 || count > kMaxInstanceArrayElems) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration,
                      fmt::format("invalid instance array range [{}:{}] (expected 1..{} elements)",
                                  l, r, kMaxInstanceArrayElems),
                      loc));
    }
    res.left = static_cast<int32_t>(l);
    res.right = static_cast<int32_t>(r);
    res.indices.reserve(static_cast<size_t>(count));
    const int64_t step = (l <= r) ? 1 : -1;
    for (int64_t cur = l;; cur += step) {
      res.indices.push_back(static_cast<int32_t>(cur));
      if (cur == r) {
        break;
      }
    }
    return res;
  }
  return std::unexpected(
      Error::Make(ErrorCode::kElaboration, "unsupported instance array dimension syntax", loc));
}

Status ElaborateInstanceArray(const ModuleInstDecl& node, const ModuleDecl& child_mod,
                              const std::string& base_cname,
                              const std::unordered_map<std::string, ConstValue>& child_overrides,
                              const ElabScopeEnv& env,
                              const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
                              const std::shared_ptr<GenerateContext>& gen_ctx, uint32_t depth,
                              ElaboratedInstance& out, const ElaborateBoundModuleFn& elab_fn) {
  if (!node.array_range.has_value()) {
    return OkStatus();
  }
  SVPP_ASSIGN_OR_RETURN(const auto arr_idx,
                        ResolveInstanceArrayIndices(*node.array_range, env, pkg_envs, node.loc));
  InstanceArrayInfo arr_info{.base_name = base_cname,
                             .left = arr_idx.left,
                             .right = arr_idx.right,
                             .is_interface = child_mod.is_interface,
                             .elem_inst_names = {}};
  arr_info.elem_inst_names.reserve(arr_idx.indices.size());
  const auto total = static_cast<uint32_t>(arr_idx.indices.size());
  for (const int32_t idx : arr_idx.indices) {
    const std::string ename = fmt::format("{}[{}]", base_cname, idx);
    const std::string epath = out.full_path + "." + ename;
    SVPP_ASSIGN_OR_RETURN(ElaboratedInstance elem,
                          elab_fn(child_mod, ename, epath, child_overrides, &node, depth + 1));
    elem.gen_ctx = gen_ctx;
    elem.array_elem_index = idx;
    elem.array_total_elems = total;
    arr_info.elem_inst_names.push_back(ename);
    out.children.push_back(std::move(elem));
  }
  out.instance_arrays.push_back(std::move(arr_info));
  return OkStatus();
}

Status ApplyBindDirectives(ElaboratedDesign& design,
                           const std::unordered_map<std::string, const ModuleDecl*>& modules,
                           const ElabScopeEnv& unit_scope,
                           const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
                           const ElaborateBoundModuleFn& elab_fn) {
  std::vector<PendingBind> all_binds;
  all_binds.reserve(design.unit_binds.size());
  for (const BindDecl* bd : design.unit_binds) {
    all_binds.push_back(PendingBind{.enclosing_path = {}, .enclosing_params = {}, .decl = bd});
  }
  for (const ElaboratedInstance& root : design.roots) {
    CollectInstanceBinds(root, all_binds);
  }
  if (all_binds.empty()) {
    return OkStatus();
  }

  for (const PendingBind& pb : all_binds) {
    const BindDecl& bd = *pb.decl;
    const auto mit = modules.find(bd.inst.module_type);
    if (mit == modules.end()) {
      std::vector<std::string_view> names;
      names.reserve(modules.size());
      for (const auto& [mname, _] : modules) {
        names.push_back(mname);
      }
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration,
                      fmt::format("unknown bound module or interface '{}'", bd.inst.module_type),
                      bd.inst.loc)
              .WithSuggestions(DidYouMean(bd.inst.module_type, names)));
    }
    const ModuleDecl& bound_mod = *mit->second;
    const bool is_module_target = bd.target_scope.find('.') == std::string::npos &&
                                  bd.target_scope.find('[') == std::string::npos &&
                                  modules.contains(bd.target_scope);

    // Collect full paths of all matching targets before mutating `children`.
    std::vector<std::string> target_paths;
    for (const ElaboratedInstance& root : design.roots) {
      CollectMatchingTargetPaths(root, bd, pb.enclosing_path, is_module_target, target_paths);
    }
    if (target_paths.empty()) {
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration,
          fmt::format("bind target '{}' did not match any elaborated instance", bd.target_scope),
          bd.loc));
    }

    for (const std::string& tpath : target_paths) {
      ElaboratedInstance* target = FindInstanceInRoots(design.roots, tpath);
      if (target == nullptr) {
        continue;
      }
      ElabScopeEnv param_env = unit_scope;
      for (const auto& [k, v] : pb.enclosing_params) {
        param_env.params.insert_or_assign(k, v);
      }
      for (const auto& [k, v] : target->params) {
        param_env.params.insert_or_assign(k, v);
      }
      for (const auto& [k, v] : target->typedefs) {
        param_env.typedefs.insert_or_assign(k, v);
      }
      for (const auto& [k, v] : target->enum_constants) {
        param_env.enums.insert_or_assign(k, v);
      }

      std::unordered_map<std::string, ConstValue> child_overrides;
      for (size_t i = 0; i < bd.inst.param_overrides.size(); ++i) {
        const NamedConn& ov = bd.inst.param_overrides[i];
        if (ov.expr == nullptr) {
          continue;
        }
        SVPP_ASSIGN_OR_RETURN(ConstValue val, EvalElabConst(*ov.expr, param_env, pkg_envs));
        if (!ov.port_name.empty()) {
          child_overrides.insert_or_assign(ov.port_name, std::move(val));
        } else if (i < bound_mod.params.size()) {
          child_overrides.insert_or_assign(bound_mod.params[i].name, std::move(val));
        }
      }

      const std::string cpath = target->full_path + "." + bd.inst.inst_name;
      SVPP_ASSIGN_OR_RETURN(
          ElaboratedInstance bound_inst,
          elab_fn(bound_mod, bd.inst.inst_name, cpath, child_overrides, &bd.inst, 1u));
      target->children.push_back(std::move(bound_inst));
    }
  }
  return OkStatus();
}

Status ValidateModportAndClockingRefs(
    const ElaboratedDesign& design,
    const std::unordered_map<std::string, const ModuleDecl*>& modules) {
  for (const ElaboratedInstance& root : design.roots) {
    SVPP_RETURN_IF_ERROR(ValidateInstanceModportsAndClocking(root, modules));
  }
  return OkStatus();
}

void DiscoverParameterizedVifClassSpecs(
    const CompilationUnit& unit, const std::unordered_map<std::string, const ModuleDecl*>& modules,
    const ElabScopeEnv& unit_scope, const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
    std::unordered_map<std::string, ClassSpecialization>& specs) {
  VifSpecScanner scanner(unit, modules, unit_scope, pkg_envs, specs);
  scanner.Run();
}

}  // namespace svpp::lang::detail
