#include "svpp/lang/elab.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <unordered_set>
#include <utility>

#include "elab_class.hpp"
#include "elab_clocking_bind.hpp"
#include "elab_eval.hpp"
#include "elab_program_checker.hpp"

namespace svpp::lang {

namespace {

using ScopeEnv = detail::ElabScopeEnv;

class Elaborator {
 public:
  Elaborator(const CompilationUnit& unit, const ElaborateOptions& opts)
      : unit_(unit), opts_(opts) {}

  Result<ElaboratedDesign> Run() {
    ElaboratedDesign design;
    design.timescale = unit_.timescale;
    const size_t errs_before =
        (opts_.diagnostics != nullptr) ? opts_.diagnostics->ErrorCount() : 0u;

    // 1. Index packages, modules, interfaces, and $unit declarations.
    for (const PackageDecl& pkg : unit_.packages) {
      packages_.emplace(pkg.name, &pkg);
      design.packages.emplace(pkg.name, &pkg);
      if (auto st = CollectPackageSymbols(pkg); !st.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(st).error());
        }
        RecordElabError(DiagnosticCode::kElabGeneral, st.error());
      } else if (const auto pit = pkg_envs_.find(pkg.name); pit != pkg_envs_.end()) {
        design.package_params.insert_or_assign(pkg.name, pit->second.params);
        design.package_enums.insert_or_assign(pkg.name, pit->second.enums);
      }
    }

    for (const ModuleItem& item : unit_.unit_items) {
      if (const auto* td = std::get_if<TypedefDecl>(&item.node); td != nullptr) {
        auto rt = ResolveType(td->type, unit_scope_);
        if (!rt.has_value()) {
          if (!Recovering()) {
            return std::unexpected(std::move(rt).error());
          }
          RecordElabError(DiagnosticCode::kElabGeneral, rt.error());
        } else {
          for (const auto& [ename, eval] : rt->enum_members) {
            unit_scope_.enums.insert_or_assign(ename, eval);
            design.unit_enums.insert_or_assign(ename, eval);
          }
          unit_scope_.typedefs.insert_or_assign(td->name, std::move(*rt));
        }
      } else if (const auto* p = std::get_if<ParamDecl>(&item.node); p != nullptr) {
        if (p->default_value != nullptr) {
          auto cv = EvalConst(*p->default_value, unit_scope_);
          if (!cv.has_value()) {
            if (!Recovering()) {
              return std::unexpected(std::move(cv).error());
            }
            RecordElabError(DiagnosticCode::kElabConstExpr, cv.error());
          } else {
            unit_scope_.params.insert_or_assign(p->name, std::move(*cv));
          }
        }
      } else if (const auto* imp = std::get_if<ImportDecl>(&item.node); imp != nullptr) {
        design.unit_imports.push_back(*imp);
        if (auto st = ApplyImport(*imp, unit_scope_); !st.has_value()) {
          if (!Recovering()) {
            return std::unexpected(std::move(st).error());
          }
          RecordElabError(DiagnosticCode::kElabUnknownPackage, st.error(),
                          static_cast<uint32_t>(imp->package_name.size()));
        }
      } else if (const auto* cls = std::get_if<ClassDecl>(&item.node); cls != nullptr) {
        design.unit_classes.emplace(cls->name, cls);
      } else if (const auto* cdecl = std::get_if<ConstraintDecl>(&item.node); cdecl != nullptr) {
        design.unit_constraints.push_back(cdecl);
      } else if (const auto* cg = std::get_if<CovergroupDecl>(&item.node); cg != nullptr) {
        design.unit_covergroups.emplace(cg->name, cg);
      } else if (const auto* sub = std::get_if<SubprogramDecl>(&item.node); sub != nullptr) {
        design.unit_subprograms.emplace(sub->name, sub);
      } else if (const auto* dpi = std::get_if<DpiImportDecl>(&item.node); dpi != nullptr) {
        design.unit_dpi_decls.emplace(dpi->sv_name, dpi);
      } else if (const auto* bd = std::get_if<BindDecl>(&item.node); bd != nullptr) {
        design.unit_binds.push_back(bd);
      }
    }

    for (const ModuleDecl& mod : unit_.modules) {
      modules_.emplace(mod.name, &mod);
    }
    design.module_decls = modules_;

    if (unit_.modules.empty()) {
      if (opts_.allow_no_modules && !opts_.top_module.has_value()) {
        return design;
      }
      const Error err =
          Error::Make(ErrorCode::kElaboration, "no module declarations found in compilation unit");
      RecordElabError(DiagnosticCode::kElabNoModules, err);
      return std::unexpected(err);
    }

    // 2. Determine top module(s).
    std::vector<const ModuleDecl*> tops;
    if (opts_.top_module.has_value()) {
      const auto it = modules_.find(*opts_.top_module);
      if (it == modules_.end()) {
        std::vector<std::string_view> names;
        names.reserve(unit_.modules.size());
        for (const ModuleDecl& m : unit_.modules) {
          names.push_back(m.name);
        }
        const Error err = Error::Make(ErrorCode::kElaboration,
                                      fmt::format("top module '{}' not found", *opts_.top_module))
                              .WithSuggestions(DidYouMean(*opts_.top_module, names));
        RecordElabError(DiagnosticCode::kElabUnknownTop, err);
        return std::unexpected(err);
      }
      tops.push_back(it->second);
    } else {
      // Auto-infer: modules that are never instantiated by any other module (excluding interfaces).
      std::unordered_set<std::string_view> instantiated;
      CollectInstantiatedNames(unit_.unit_items, instantiated);
      for (const ModuleDecl& mod : unit_.modules) {
        CollectInstantiatedNames(mod.items, instantiated);
      }
      for (const ModuleDecl& mod : unit_.modules) {
        if (!mod.is_interface && !mod.is_checker && !instantiated.contains(mod.name)) {
          tops.push_back(&mod);
        }
      }
      if (tops.empty()) {
        tops.push_back(&unit_.modules.back());
      }
    }

    // 3. Elaborate each top module with CLI `-G` overrides.
    std::unordered_map<std::string, ConstValue> top_overrides;
    for (const auto& [k, v] : opts_.param_overrides) {
      if (auto parsed = Logic4::ParseSvLiteral(v); parsed.has_value()) {
        top_overrides.emplace(k, std::move(*parsed));
      } else {
        top_overrides.emplace(k, v);
      }
    }

    for (const ModuleDecl* top : tops) {
      auto inst = ElaborateModule(*top, top->name, top->name, top_overrides, nullptr, 0);
      if (!inst.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(inst).error());
        }
        RecordElabError(DiagnosticCode::kElabGeneral, inst.error());
        continue;
      }
      design.roots.push_back(std::move(*inst));
    }
    auto bind_st = detail::ApplyBindDirectives(
        design, modules_, unit_scope_, pkg_envs_,
        [this](const ModuleDecl& mod, std::string iname, std::string fpath,
               const std::unordered_map<std::string, ConstValue>& ov, const ModuleInstDecl* ast,
               uint32_t d) {
          return ElaborateModule(mod, std::move(iname), std::move(fpath), ov, ast, d);
        });
    if (!bind_st.has_value()) {
      if (!Recovering()) {
        return std::unexpected(std::move(bind_st).error());
      }
      RecordElabError(DiagnosticCode::kElabGeneral, bind_st.error());
    }
    if (auto vst = detail::ValidateModportAndClockingRefs(design, modules_); !vst.has_value()) {
      if (!Recovering()) {
        return std::unexpected(std::move(vst).error());
      }
      RecordElabError(DiagnosticCode::kElabGeneral, vst.error());
    }
    detail::DiscoverParameterizedVifClassSpecs(unit_, modules_, unit_scope_, pkg_envs_,
                                               class_specializations_);
    detail::DiscoverAllClassSpecializations(unit_, pkg_envs_, unit_scope_, class_specializations_);
    design.class_specializations = std::move(class_specializations_);

    if (opts_.diagnostics != nullptr && opts_.diagnostics->ErrorCount() > errs_before) {
      return std::unexpected(opts_.diagnostics->FirstError());
    }
    return design;
  }

 private:
  [[nodiscard]] bool Recovering() const noexcept { return opts_.diagnostics != nullptr; }

  void RecordElabError(DiagnosticCode code, const Error& err, uint32_t span_len = 1) const {
    if (opts_.diagnostics == nullptr) {
      return;
    }
    const uint32_t len = span_len > 0 ? span_len : 1u;
    Diagnostic d = Diagnostic::MakeError(code, err.message,
                                         opts_.sources != nullptr
                                             ? opts_.sources->MakeSpan(err.loc, len)
                                             : DiagnosticSpan::FromSourceLoc(err.loc, len));
    d.suggestions = err.suggestions;
    if (opts_.sources != nullptr) {
      opts_.sources->EnrichDiagnostic(d, err.loc, 0);
    }
    opts_.diagnostics->Emit(std::move(d));
  }

  void RecordElabWarning(DiagnosticCode code, std::string msg, SourceLoc loc,
                         uint32_t span_len = 1) const {
    if (opts_.diagnostics == nullptr) {
      return;
    }
    const uint32_t len = span_len > 0 ? span_len : 1u;
    Diagnostic d =
        Diagnostic::MakeWarning(code, std::move(msg),
                                opts_.sources != nullptr ? opts_.sources->MakeSpan(loc, len)
                                                         : DiagnosticSpan::FromSourceLoc(loc, len));
    if (opts_.sources != nullptr) {
      opts_.sources->EnrichDiagnostic(d, loc, 0);
    }
    opts_.diagnostics->Emit(std::move(d));
  }

  void CollectInstantiatedNames(const std::vector<ModuleItem>& items,
                                std::unordered_set<std::string_view>& out) const {
    for (const ModuleItem& item : items) {
      if (const auto* inst = std::get_if<ModuleInstDecl>(&item.node); inst != nullptr) {
        out.insert(inst->module_type);
      } else if (const auto* bd = std::get_if<BindDecl>(&item.node); bd != nullptr) {
        out.insert(bd->inst.module_type);
      } else if (const auto* gif = std::get_if<GenerateIfDecl>(&item.node); gif != nullptr) {
        CollectInstantiatedNames(gif->then_items, out);
        CollectInstantiatedNames(gif->else_items, out);
      } else if (const auto* gfor = std::get_if<GenerateForDecl>(&item.node); gfor != nullptr) {
        CollectInstantiatedNames(gfor->body_items, out);
      }
    }
  }

  Status CollectPackageSymbols(const PackageDecl& pkg) {
    ScopeEnv env;
    for (const ModuleItem& item : pkg.items) {
      if (const auto* sub = std::get_if<SubprogramDecl>(&item.node);
          sub != nullptr && !sub->is_task) {
        env.functions.insert_or_assign(sub->name, sub);
      }
    }
    for (const ModuleItem& item : pkg.items) {
      if (const auto* imp = std::get_if<ImportDecl>(&item.node); imp != nullptr) {
        SVPP_RETURN_IF_ERROR(ApplyImport(*imp, env));
      } else if (const auto* p = std::get_if<ParamDecl>(&item.node); p != nullptr) {
        SVPP_RETURN_IF_ERROR(detail::BindParamDeclElab(
            *p, env, nullptr, pkg_envs_,
            [this, &env](const DataType& dt) { return ResolveType(dt, env); }));
      } else if (const auto* td = std::get_if<TypedefDecl>(&item.node); td != nullptr) {
        SVPP_ASSIGN_OR_RETURN(ResolvedType rt, ResolveType(td->type, env));
        if (td->type.kind == BaseTypeKind::kEnum) {
          SVPP_RETURN_IF_ERROR(RegisterEnumConstants(td->type, rt.width, env));
        }
        env.typedefs.insert_or_assign(td->name, std::move(rt));
      }
    }
    pkg_envs_.insert_or_assign(pkg.name, std::move(env));
    return OkStatus();
  }

  Status ApplyImport(const ImportDecl& imp, ScopeEnv& env) {
    const auto it = pkg_envs_.find(imp.package_name);
    if (it == pkg_envs_.end()) {
      std::vector<std::string_view> pkg_names;
      pkg_names.reserve(pkg_envs_.size());
      for (const auto& [pname, _] : pkg_envs_) {
        pkg_names.push_back(pname);
      }
      return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                         fmt::format("unknown package '{}'", imp.package_name),
                                         imp.loc)
                                 .WithSuggestions(DidYouMean(imp.package_name, pkg_names)));
    }
    const ScopeEnv& src = it->second;
    if (imp.symbol_name == "*") {
      for (const auto& [k, v] : src.params)
        env.params.insert_or_assign(k, v);
      for (const auto& [k, v] : src.array_params)
        env.array_params.insert_or_assign(k, v);
      for (const auto& [k, v] : src.param_types)
        env.param_types.insert_or_assign(k, v);
      for (const auto& [k, v] : src.typedefs)
        env.typedefs.insert_or_assign(k, v);
      for (const auto& [k, v] : src.enums)
        env.enums.insert_or_assign(k, v);
      for (const auto& [k, v] : src.functions)
        env.functions.insert_or_assign(k, v);
    } else {
      if (const auto pit = src.params.find(imp.symbol_name); pit != src.params.end())
        env.params.insert_or_assign(pit->first, pit->second);
      if (const auto ait = src.array_params.find(imp.symbol_name); ait != src.array_params.end())
        env.array_params.insert_or_assign(ait->first, ait->second);
      if (const auto ptit = src.param_types.find(imp.symbol_name); ptit != src.param_types.end())
        env.param_types.insert_or_assign(ptit->first, ptit->second);
      if (const auto tit = src.typedefs.find(imp.symbol_name); tit != src.typedefs.end())
        env.typedefs.insert_or_assign(tit->first, tit->second);
      if (const auto eit = src.enums.find(imp.symbol_name); eit != src.enums.end())
        env.enums.insert_or_assign(eit->first, eit->second);
      if (const auto fit = src.functions.find(imp.symbol_name); fit != src.functions.end())
        env.functions.insert_or_assign(fit->first, fit->second);
    }
    return OkStatus();
  }

  Status RegisterEnumConstants(const DataType& dt, uint32_t width, ScopeEnv& env) {
    int64_t next_val = 0;
    for (const EnumMemberDecl& em : dt.enum_members) {
      if (em.value != nullptr) {
        SVPP_ASSIGN_OR_RETURN(const int64_t explicit_v, EvalConstI64(*em.value, env));
        next_val = explicit_v;
      }
      env.enums.insert_or_assign(em.name, Logic4::FromI64(width, next_val, dt.is_signed));
      ++next_val;
    }
    return OkStatus();
  }

  Result<ElaboratedInstance> ElaborateModule(
      const ModuleDecl& mod, std::string inst_name, std::string full_path,
      const std::unordered_map<std::string, ConstValue>& overrides, const ModuleInstDecl* inst_ast,
      uint32_t depth,
      const std::unordered_map<std::string, std::vector<ConstValue>>* array_overrides = nullptr) {
    if (depth > opts_.max_hierarchy_depth) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration,
                      fmt::format("module hierarchy depth limit ({}) exceeded at '{}'",
                                  opts_.max_hierarchy_depth, full_path),
                      mod.loc));
    }

    ScopeEnv env = unit_scope_;
    ElaboratedInstance out;
    out.inst_name = std::move(inst_name);
    out.full_path = std::move(full_path);
    out.module_name = mod.name;
    out.is_interface = mod.is_interface;
    out.decl = &mod;
    out.inst_ast = inst_ast;
    out.loc = mod.loc;

    // 1. Apply any header imports & register module-level constant functions first.
    for (const ModuleItem& item : mod.items) {
      if (const auto* imp = std::get_if<ImportDecl>(&item.node); imp != nullptr) {
        if (auto st = ApplyImport(*imp, env); !st.has_value()) {
          if (!Recovering()) {
            return std::unexpected(std::move(st).error());
          }
          RecordElabError(DiagnosticCode::kElabUnknownPackage, st.error(),
                          static_cast<uint32_t>(imp->package_name.size()));
        }
      } else if (const auto* sub = std::get_if<SubprogramDecl>(&item.node);
                 sub != nullptr && !sub->is_task) {
        env.functions.insert_or_assign(sub->name, sub);
      }
    }

    // 2. Bind header parameter ports (override takes precedence over default).
    for (const ParamDecl& p : mod.params) {
      if (p.is_type_param) {
        SVPP_ASSIGN_OR_RETURN(ResolvedType rt, ResolveType(p.type, env));
        env.typedefs.insert_or_assign(p.name, std::move(rt));
        continue;
      }
      if (array_overrides != nullptr) {
        if (const auto aoit = array_overrides->find(p.name); aoit != array_overrides->end()) {
          if (auto ert = ResolveType(p.type, env); ert.has_value()) {
            env.param_types.insert_or_assign(p.name, std::move(*ert));
          }
          env.array_params.insert_or_assign(p.name, aoit->second);
          continue;
        }
      }
      if (const auto oit = overrides.find(p.name); oit != overrides.end()) {
        env.params.insert_or_assign(p.name, oit->second);
      } else if (p.default_value != nullptr) {
        if (!p.unpacked_dims.empty() ||
            std::holds_alternative<AssignPatternExpr>(p.default_value->node)) {
          auto st = detail::BindParamDeclElab(
              p, env, nullptr, pkg_envs_,
              [this, &env](const DataType& dt) { return ResolveType(dt, env); });
          if (!st.has_value()) {
            if (!Recovering()) {
              return std::unexpected(std::move(st).error());
            }
            RecordElabError(DiagnosticCode::kElabConstExpr, st.error());
            env.params.insert_or_assign(p.name, Logic4::Zero(32, true));
          }
          continue;
        }
        auto cv = EvalConst(*p.default_value, env);
        if (!cv.has_value()) {
          if (!Recovering()) {
            return std::unexpected(std::move(cv).error());
          }
          RecordElabError(DiagnosticCode::kElabConstExpr, cv.error());
          env.params.insert_or_assign(p.name, Logic4::Zero(32, true));
        } else {
          env.params.insert_or_assign(p.name, std::move(*cv));
        }
      } else {
        env.params.insert_or_assign(p.name, Logic4::Zero(32, true));
      }
    }

    // 3. Resolve ports.
    for (const PortDecl& port : mod.ports) {
      auto rt = ResolveType(port.type, env);
      if (!rt.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(rt).error());
        }
        RecordElabError(DiagnosticCode::kElabGeneral, rt.error());
        continue;
      }
      std::vector<ResolvedUnpackedDim> udims;
      if (auto ust = ResolveUnpackedDims(port.unpacked_dims, env, udims); !ust.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(ust).error());
        }
        RecordElabError(DiagnosticCode::kElabConstExpr, ust.error());
      }
      out.ports.push_back(ElaboratedSignal{
          .name = port.name,
          .port_dir = port.dir,
          .type = std::move(*rt),
          .unpacked_dims = std::move(udims),
          .init_expr = port.default_value.get(),
          .is_static = true,
          .is_untyped = port.is_untyped,
          .loc = port.loc,
      });
    }

    // 4. Process module body items (including generate expansion).
    SVPP_RETURN_IF_ERROR(
        ElaborateItems(mod.items, env, out, "", nullptr, depth, /*skip_imports=*/true));
    SVPP_RETURN_IF_ERROR(detail::NormalizeProgramAndCheckerInstance(mod, out));

    out.params = std::move(env.params);
    out.array_params = std::move(env.array_params);
    out.param_types = std::move(env.param_types);
    out.typedefs = std::move(env.typedefs);
    out.enum_constants = std::move(env.enums);
    return out;
  }

  Status ElaborateItems(const std::vector<ModuleItem>& items, ScopeEnv& env,
                        ElaboratedInstance& out, const std::string& gen_prefix,
                        const std::shared_ptr<GenerateContext>& gen_ctx, uint32_t depth,
                        bool skip_imports = false) {
    for (const ModuleItem& item : items) {
      auto item_st = std::visit(
          [&](const auto& node) -> Status {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, ImportDecl>) {
              if (skip_imports) {
                return OkStatus();
              }
              return ApplyImport(node, env);
            } else if constexpr (std::is_same_v<T, ParamDecl>) {
              return detail::BindParamDeclElab(
                  node, env, gen_ctx.get(), pkg_envs_,
                  [this, &env](const DataType& dt) { return ResolveType(dt, env); });
            } else if constexpr (std::is_same_v<T, TypedefDecl>) {
              SVPP_ASSIGN_OR_RETURN(ResolvedType rt, ResolveType(node.type, env));
              if (node.type.kind == BaseTypeKind::kEnum) {
                SVPP_RETURN_IF_ERROR(RegisterEnumConstants(node.type, rt.width, env));
              }
              env.typedefs.insert_or_assign(node.name, std::move(rt));
              return OkStatus();
            } else if constexpr (std::is_same_v<T, VarDecl>) {
              SVPP_ASSIGN_OR_RETURN(ResolvedType rt, ResolveType(node.type, env));
              if (node.type.kind == BaseTypeKind::kEnum) {
                SVPP_RETURN_IF_ERROR(RegisterEnumConstants(node.type, rt.width, env));
              }
              std::vector<ResolvedUnpackedDim> udims;
              SVPP_RETURN_IF_ERROR(ResolveUnpackedDims(node.unpacked_dims, env, udims));
              const std::string sname =
                  gen_prefix.empty() ? node.name : (gen_prefix + "." + node.name);
              out.signals.push_back(ElaboratedSignal{
                  .name = sname,
                  .port_dir = PortDir::kNone,
                  .type = std::move(rt),
                  .unpacked_dims = std::move(udims),
                  .init_expr = node.init.get(),
                  .is_static = !node.is_automatic,
                  .gen_ctx = gen_ctx,
                  .loc = node.loc,
              });
              return OkStatus();
            } else if constexpr (std::is_same_v<T, ContinuousAssignDecl>) {
              out.assigns.push_back(&node);
              out.assign_gen_ctxs.push_back(gen_ctx);
              return OkStatus();
            } else if constexpr (std::is_same_v<T, ProcessDecl>) {
              if (node.body != nullptr) {
                ScanStmtClassSpecs(*node.body, env);
              }
              out.processes.push_back(&node);
              out.process_gen_ctxs.push_back(gen_ctx);
              return OkStatus();
            } else if constexpr (std::is_same_v<T, GateInstDecl>) {
              out.gates.push_back(&node);
              out.gate_gen_ctxs.push_back(gen_ctx);
              return OkStatus();
            } else if constexpr (std::is_same_v<T, SubprogramDecl>) {
              out.subprograms.push_back(&node);
              return OkStatus();
            } else if constexpr (std::is_same_v<T, DpiImportDecl>) {
              out.dpi_decls.push_back(&node);
              return OkStatus();
            } else if constexpr (std::is_same_v<T, ModportDecl>) {
              out.modports.push_back(&node);
              return OkStatus();
            } else if constexpr (std::is_same_v<T, ClockingDecl>) {
              out.clockings.push_back(&node);
              return OkStatus();
            } else if constexpr (std::is_same_v<T, BindDecl>) {
              out.binds.push_back(&node);
              return OkStatus();
            } else if constexpr (std::is_same_v<T, ClassDecl>) {
              out.classes.push_back(&node);
              return OkStatus();
            } else if constexpr (std::is_same_v<T, ConstraintDecl>) {
              out.out_of_block_constraints.push_back(&node);
              return OkStatus();
            } else if constexpr (std::is_same_v<T, CovergroupDecl>) {
              out.covergroups.push_back(&node);
              return OkStatus();
            } else if constexpr (std::is_same_v<T, SvaNamedDecl>) {
              out.sva_decls.push_back(&node);
              return OkStatus();
            } else if constexpr (std::is_same_v<T, ConcurrentAssertDecl>) {
              out.concurrent_asserts.push_back(&node);
              out.concurrent_assert_gen_ctxs.push_back(gen_ctx);
              return OkStatus();
            } else if constexpr (std::is_same_v<T, GenvarDecl>) {
              return OkStatus();
            } else if constexpr (std::is_same_v<T, GenerateIfDecl>) {
              SVPP_ASSIGN_OR_RETURN(const int64_t cond, EvalConstI64(*node.cond, env));
              if (cond != 0) {
                const std::string sub =
                    node.then_label.empty()
                        ? gen_prefix
                        : (gen_prefix.empty() ? node.then_label
                                              : gen_prefix + "." + node.then_label);
                auto sub_ctx = std::make_shared<GenerateContext>();
                sub_ctx->prefix = sub;
                if (gen_ctx != nullptr) {
                  sub_ctx->params = gen_ctx->params;
                }
                return ElaborateItems(node.then_items, env, out, sub, sub_ctx, depth);
              }
              if (!node.else_items.empty()) {
                const std::string sub =
                    node.else_label.empty()
                        ? gen_prefix
                        : (gen_prefix.empty() ? node.else_label
                                              : gen_prefix + "." + node.else_label);
                auto sub_ctx = std::make_shared<GenerateContext>();
                sub_ctx->prefix = sub;
                if (gen_ctx != nullptr) {
                  sub_ctx->params = gen_ctx->params;
                }
                return ElaborateItems(node.else_items, env, out, sub, sub_ctx, depth);
              }
              return OkStatus();
            } else if constexpr (std::is_same_v<T, GenerateForDecl>) {
              SVPP_ASSIGN_OR_RETURN(int64_t cur, EvalConstI64(*node.init_expr, env));
              uint32_t iters = 0;
              while (true) {
                if (iters++ >= opts_.max_generate_iters) {
                  return std::unexpected(
                      Error::Make(ErrorCode::kElaboration,
                                  "generate-for loop exceeded maximum iteration limit", node.loc));
                }
                ScopeEnv iter_env = env;
                const Logic4 genvar_val = Logic4::FromI64(32, cur, true);
                iter_env.params.insert_or_assign(node.var_name, genvar_val);
                SVPP_ASSIGN_OR_RETURN(const int64_t cond, EvalConstI64(*node.cond_expr, iter_env));
                if (cond == 0) {
                  break;
                }
                const std::string lbl = node.block_label.empty()
                                            ? fmt::format("genblk[{}]", cur)
                                            : fmt::format("{}[{}]", node.block_label, cur);
                const std::string sub =
                    gen_prefix.empty() ? lbl : fmt::format("{}.{}", gen_prefix, lbl);
                auto iter_gen_ctx = std::make_shared<GenerateContext>();
                iter_gen_ctx->prefix = sub;
                if (gen_ctx != nullptr) {
                  iter_gen_ctx->params = gen_ctx->params;
                }
                iter_gen_ctx->params.insert_or_assign(node.var_name, genvar_val);
                SVPP_RETURN_IF_ERROR(
                    ElaborateItems(node.body_items, iter_env, out, sub, iter_gen_ctx, depth));

                // Step expression: supports `i = i + 1` (stored as RHS `i + 1`) or `i++`.
                if (const auto* u = std::get_if<UnaryExpr>(&node.step_expr->node);
                    u != nullptr && (u->op == UnaryOp::kPostInc || u->op == UnaryOp::kPreInc)) {
                  ++cur;
                } else if (const auto* u2 = std::get_if<UnaryExpr>(&node.step_expr->node);
                           u2 != nullptr &&
                           (u2->op == UnaryOp::kPostDec || u2->op == UnaryOp::kPreDec)) {
                  --cur;
                } else {
                  SVPP_ASSIGN_OR_RETURN(cur, EvalConstI64(*node.step_expr, iter_env));
                }
              }
              return OkStatus();
            } else if constexpr (std::is_same_v<T, ModuleInstDecl>) {
              // Warn if the same named port is connected more than once on this instance.
              if (Recovering()) {
                std::unordered_set<std::string_view> seen_ports;
                for (const NamedConn& nc : node.port_conns) {
                  if (!nc.port_name.empty() && !seen_ports.insert(nc.port_name).second) {
                    RecordElabWarning(
                        DiagnosticCode::kWarnDuplicatePortConn,
                        fmt::format("duplicate port connection '.{}' on instance '{}'",
                                    nc.port_name, node.inst_name),
                        node.loc, static_cast<uint32_t>(node.inst_name.size()));
                  }
                }
              }
              const auto mit = modules_.find(node.module_type);
              if (mit == modules_.end()) {
                std::vector<std::string_view> names;
                names.reserve(unit_.modules.size());
                for (const ModuleDecl& m : unit_.modules) {
                  names.push_back(m.name);
                }
                const Error err =
                    Error::Make(ErrorCode::kElaboration,
                                fmt::format("unknown module or interface '{}'", node.module_type),
                                node.loc)
                        .WithSuggestions(DidYouMean(node.module_type, names));
                if (Recovering()) {
                  RecordElabError(DiagnosticCode::kElabUnknownModule, err,
                                  static_cast<uint32_t>(node.module_type.size()));
                  return OkStatus();
                }
                return std::unexpected(err);
              }
              const ModuleDecl& child_mod = *mit->second;
              // IEEE 1800-2023 §23.3.2.2: Validate named port connections and positional overflow.
              {
                std::unordered_set<std::string_view> valid_ports;
                std::vector<std::string_view> port_names;
                valid_ports.reserve(child_mod.ports.size());
                port_names.reserve(child_mod.ports.size());
                for (const PortDecl& p : child_mod.ports) {
                  valid_ports.insert(p.name);
                  port_names.push_back(p.name);
                }
                size_t positional_count = 0;
                for (const NamedConn& nc : node.port_conns) {
                  if (nc.is_wildcard) {
                    continue;
                  }
                  if (!nc.port_name.empty()) {
                    if (!valid_ports.contains(nc.port_name)) {
                      const Error err =
                          Error::Make(
                              ErrorCode::kElaboration,
                              fmt::format("unknown port '.{}' on module '{}' (instance '{}')",
                                          nc.port_name, child_mod.name, node.inst_name),
                              node.loc)
                              .WithSuggestions(DidYouMean(nc.port_name, port_names));
                      if (Recovering()) {
                        RecordElabError(DiagnosticCode::kElabUnknownPort, err,
                                        static_cast<uint32_t>(nc.port_name.size()));
                      } else {
                        return std::unexpected(err);
                      }
                    }
                  } else {
                    ++positional_count;
                    if (positional_count > child_mod.ports.size()) {
                      const Error err = Error::Make(
                          ErrorCode::kElaboration,
                          fmt::format("too many positional port connections on instance '{}' of "
                                      "module '{}' (got {}, expected at most {})",
                                      node.inst_name, child_mod.name, positional_count,
                                      child_mod.ports.size()),
                          node.loc);
                      if (Recovering()) {
                        RecordElabError(DiagnosticCode::kElabUnknownPort, err,
                                        static_cast<uint32_t>(node.inst_name.size()));
                        break;
                      }
                      return std::unexpected(err);
                    }
                  }
                }
              }
              // IEEE 1800-2023 §23.10.2: Validate named parameter overrides against header and
              // body `parameter` declarations on `child_mod`.
              std::unordered_set<std::string_view> valid_params;
              std::vector<std::string_view> param_names;
              for (const ParamDecl& p : child_mod.params) {
                if (!p.is_localparam) {
                  valid_params.insert(p.name);
                  param_names.push_back(p.name);
                }
              }
              for (const ModuleItem& ci : child_mod.items) {
                if (const auto* bp = std::get_if<ParamDecl>(&ci.node);
                    bp != nullptr && !bp->is_localparam) {
                  if (valid_params.insert(bp->name).second) {
                    param_names.push_back(bp->name);
                  }
                }
              }
              std::unordered_map<std::string, ConstValue> child_overrides;
              std::unordered_map<std::string, std::vector<ConstValue>> child_array_overrides;
              for (size_t i = 0; i < node.param_overrides.size(); ++i) {
                const NamedConn& ov = node.param_overrides[i];
                if (!ov.port_name.empty() && !valid_params.contains(ov.port_name)) {
                  const Error err =
                      Error::Make(
                          ErrorCode::kElaboration,
                          fmt::format("unknown parameter '{}' on module '{}' (instance '{}')",
                                      ov.port_name, child_mod.name, node.inst_name),
                          node.loc)
                          .WithSuggestions(DidYouMean(ov.port_name, param_names));
                  if (Recovering()) {
                    RecordElabError(DiagnosticCode::kElabUnknownParam, err,
                                    static_cast<uint32_t>(ov.port_name.size()));
                    continue;
                  }
                  return std::unexpected(err);
                }
                if (ov.expr == nullptr) {
                  continue;
                }
                const std::string target_name =
                    !ov.port_name.empty()
                        ? ov.port_name
                        : (i < child_mod.params.size() ? child_mod.params[i].name : std::string{});
                if (const auto* ov_id = std::get_if<IdentExpr>(&ov.expr->node); ov_id != nullptr) {
                  const ScopeEnv* lookup = &env;
                  if (!ov_id->package_scope.empty()) {
                    if (const auto pit = pkg_envs_.find(ov_id->package_scope);
                        pit != pkg_envs_.end()) {
                      lookup = &pit->second;
                    }
                  }
                  if (const auto ait = lookup->array_params.find(ov_id->name);
                      ait != lookup->array_params.end()) {
                    if (!target_name.empty()) {
                      child_array_overrides.insert_or_assign(target_name, ait->second);
                    }
                    continue;
                  }
                }
                SVPP_ASSIGN_OR_RETURN(ConstValue val, EvalConst(*ov.expr, env));
                if (!target_name.empty()) {
                  child_overrides.insert_or_assign(target_name, std::move(val));
                }
              }
              const std::string cname =
                  gen_prefix.empty() ? node.inst_name : (gen_prefix + "." + node.inst_name);
              if (node.array_range.has_value()) {
                return detail::ElaborateInstanceArray(
                    node, child_mod, cname, child_overrides, env, pkg_envs_, gen_ctx, depth, out,
                    [this, &child_array_overrides](
                        const ModuleDecl& m, std::string n, std::string p,
                        const std::unordered_map<std::string, ConstValue>& ov,
                        const ModuleInstDecl* a, uint32_t d) {
                      return ElaborateModule(m, std::move(n), std::move(p), ov, a, d,
                                             &child_array_overrides);
                    });
              }
              const std::string cpath = out.full_path + "." + cname;
              SVPP_ASSIGN_OR_RETURN(ElaboratedInstance child,
                                    ElaborateModule(child_mod, cname, cpath, child_overrides, &node,
                                                    depth + 1, &child_array_overrides));
              child.gen_ctx = gen_ctx;
              out.children.push_back(std::move(child));
              return OkStatus();
            }
            return OkStatus();
          },
          item.node);
      if (!item_st.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(item_st).error());
        }
        RecordElabError(DiagnosticCode::kElabGeneral, item_st.error());
      }
    }
    return OkStatus();
  }

  // ===========================================================================
  // Type Resolution & Packed Struct Layout (IEEE 1800-2023 §7.2.1)
  // ===========================================================================

  Result<ResolvedType> ResolveType(const DataType& dt, const ScopeEnv& env) {
    ResolvedType rt;
    rt.kind = dt.kind;
    rt.net_kind = dt.net_kind;
    rt.is_signed = dt.is_signed;
    rt.type_name = dt.type_name;
    rt.modport_name = dt.modport_name;

    switch (dt.kind) {
      case BaseTypeKind::kLogic:
        rt.width = 1;
        rt.four_state = true;
        break;
      case BaseTypeKind::kBit:
        rt.width = 1;
        rt.four_state = false;
        break;
      case BaseTypeKind::kInt:
        rt.width = 32;
        rt.msb = 31;
        rt.is_signed = !dt.explicit_unsigned;
        rt.four_state = false;
        break;
      case BaseTypeKind::kInteger:
        rt.width = 32;
        rt.msb = 31;
        rt.is_signed = !dt.explicit_unsigned;
        rt.four_state = true;
        break;
      case BaseTypeKind::kShortint:
        rt.width = 16;
        rt.msb = 15;
        rt.is_signed = !dt.explicit_unsigned;
        rt.four_state = false;
        break;
      case BaseTypeKind::kLongint:
        rt.width = 64;
        rt.msb = 63;
        rt.is_signed = !dt.explicit_unsigned;
        rt.four_state = false;
        break;
      case BaseTypeKind::kByte:
        rt.width = 8;
        rt.msb = 7;
        rt.is_signed = !dt.explicit_unsigned;
        rt.four_state = false;
        break;
      case BaseTypeKind::kTime:
        rt.width = 64;
        rt.msb = 63;
        rt.is_signed = false;
        rt.four_state = true;
        break;
      case BaseTypeKind::kReal:
        rt.width = 64;
        rt.four_state = false;
        break;
      case BaseTypeKind::kString:
      case BaseTypeKind::kEvent:
      case BaseTypeKind::kChandle:
      case BaseTypeKind::kVoid:
      case BaseTypeKind::kVirtualInterface:
        rt.width = 64;
        rt.four_state = false;
        if (dt.kind == BaseTypeKind::kVirtualInterface && !dt.class_param_args.empty()) {
          rt.type_name = detail::FormatVirtualInterfaceTypeName(dt.type_name, dt.class_param_args,
                                                                modules_, env, pkg_envs_);
        }
        break;
      case BaseTypeKind::kEnum: {
        if (dt.enum_base != nullptr) {
          SVPP_ASSIGN_OR_RETURN(rt, ResolveType(*dt.enum_base, env));
          rt.kind = BaseTypeKind::kEnum;
        } else {
          rt.width = 32;
          rt.msb = 31;
          rt.is_signed = true;
          rt.four_state = false;
        }
        int64_t next_val = 0;
        for (const EnumMemberDecl& em : dt.enum_members) {
          if (em.value != nullptr) {
            SVPP_ASSIGN_OR_RETURN(const int64_t ev, EvalConstI64(*em.value, env));
            next_val = ev;
          }
          rt.enum_members.emplace_back(em.name, Logic4::FromI64(rt.width, next_val, rt.is_signed));
          ++next_val;
        }
        break;
      }
      case BaseTypeKind::kStructPacked:
      case BaseTypeKind::kUnionPacked:
      case BaseTypeKind::kUnionTagged: {
        SVPP_ASSIGN_OR_RETURN(rt, detail::ResolveStructOrUnionElab(dt, [&](const DataType& fdt) {
                                return ResolveType(fdt, env);
                              }));
        break;
      }
      case BaseTypeKind::kNamed: {
        const ScopeEnv* lookup = &env;
        if (!dt.package_name.empty()) {
          const auto pit = pkg_envs_.find(dt.package_name);
          if (pit != pkg_envs_.end()) {
            lookup = &pit->second;
          }
        }
        if (const auto tit = lookup->typedefs.find(dt.type_name); tit != lookup->typedefs.end()) {
          rt = tit->second;
          if (dt.net_kind != NetKind::kNone) {
            rt.net_kind = dt.net_kind;
          }
        } else {
          // Class handle, parameterized class specialization, semaphore, mailbox, process, or
          // interface port.
          rt.width = 64;
          rt.four_state = false;
          if (!dt.class_param_args.empty()) {
            ClassSpecialization spec;
            spec.base_class_name = dt.type_name;
            for (const ClassParamArg& arg : dt.class_param_args) {
              ClassSpecArg sa;
              sa.param_name = arg.param_name;
              if (arg.is_type && arg.type_val != nullptr) {
                sa.is_type = true;
                SVPP_ASSIGN_OR_RETURN(sa.type_val, ResolveType(*arg.type_val, env));
              } else if (arg.expr_val != nullptr) {
                if (const auto* sl = std::get_if<StringLiteralExpr>(&arg.expr_val->node);
                    sl != nullptr) {
                  sa.is_string = true;
                  sa.string_val = sl->value;
                } else if (auto iv = EvalConstI64(*arg.expr_val, env); iv.has_value()) {
                  sa.value_val = Logic4::FromI64(32, *iv, true);
                } else if (const auto* id = std::get_if<IdentExpr>(&arg.expr_val->node);
                           id != nullptr) {
                  DataType named_dt;
                  named_dt.kind = BaseTypeKind::kNamed;
                  named_dt.type_name = id->name;
                  named_dt.package_name = id->package_scope;
                  sa.is_type = true;
                  SVPP_ASSIGN_OR_RETURN(sa.type_val, ResolveType(named_dt, env));
                }
              }
              spec.args.push_back(std::move(sa));
            }
            const std::string mangled = FormatClassSpecMangledName(dt.type_name, spec.args);
            spec.mangled_name = mangled;
            rt.type_name = mangled;
            class_specializations_.emplace(mangled, std::move(spec));
          }
        }
        break;
      }
    }

    // Apply packed dimensions (`logic [7:0]`, `logic [3:0][7:0]`, `data_t [N-1:0]`, ...).
    if (!dt.packed_dims.empty()) {
      const uint32_t base_w =
          (dt.kind == BaseTypeKind::kLogic || dt.kind == BaseTypeKind::kBit) ? 1u : rt.width;
      uint32_t packed_mult = base_w;
      int32_t first_msb = 0;
      int32_t first_lsb = 0;
      uint32_t first_span = 1;
      for (size_t i = 0; i < dt.packed_dims.size(); ++i) {
        const RangeDim& d = dt.packed_dims[i];
        if (d.kind == RangeDim::Kind::kRange && d.msb != nullptr && d.lsb != nullptr) {
          SVPP_ASSIGN_OR_RETURN(const int64_t hi, EvalConstI64(*d.msb, env));
          SVPP_ASSIGN_OR_RETURN(const int64_t lo, EvalConstI64(*d.lsb, env));
          const auto span = static_cast<uint32_t>(std::abs(hi - lo) + 1);
          packed_mult *= span;
          if (i == 0) {
            first_msb = static_cast<int32_t>(hi);
            first_lsb = static_cast<int32_t>(lo);
            first_span = span;
          }
        } else if (d.kind == RangeDim::Kind::kSize && d.msb != nullptr) {
          SVPP_ASSIGN_OR_RETURN(const int64_t sz, EvalConstI64(*d.msb, env));
          const auto span = static_cast<uint32_t>(std::max<int64_t>(1, sz));
          packed_mult *= span;
          if (i == 0) {
            first_msb = static_cast<int32_t>(span - 1);
            first_lsb = 0;
            first_span = span;
          }
        }
      }
      rt.width = std::max<uint32_t>(1, packed_mult);
      const bool multi_packed = (dt.packed_dims.size() >= 2) || (base_w > 1u);
      rt.msb = multi_packed ? static_cast<int32_t>(rt.width - 1) : first_msb;
      rt.lsb = multi_packed ? 0 : first_lsb;
      if (multi_packed && first_span > 0) {
        rt.packed_elem_width = rt.width / first_span;
      }
    }

    return rt;
  }

  void ScanStmtClassSpecs(const Stmt& s, const ScopeEnv& env) {
    std::visit(
        [&](const auto& node) {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, BlockStmt>) {
            for (const VarDecl& lv : node.local_vars) {
              if (!lv.type.class_param_args.empty()) {
                const auto resolved = ResolveType(lv.type, env);
                (void)resolved;
              }
            }
            for (const StmtPtr& sub : node.stmts) {
              if (sub != nullptr) {
                ScanStmtClassSpecs(*sub, env);
              }
            }
          } else if constexpr (std::is_same_v<T, IfStmt>) {
            if (node.then_branch != nullptr)
              ScanStmtClassSpecs(*node.then_branch, env);
            if (node.else_branch != nullptr)
              ScanStmtClassSpecs(*node.else_branch, env);
          } else if constexpr (std::is_same_v<T, ForkStmt>) {
            for (const StmtPtr& br : node.branches) {
              if (br != nullptr)
                ScanStmtClassSpecs(*br, env);
            }
          } else if constexpr (std::is_same_v<T, ForStmt> || std::is_same_v<T, WhileStmt> ||
                               std::is_same_v<T, RepeatStmt> || std::is_same_v<T, ForeverStmt> ||
                               std::is_same_v<T, DelayStmt> || std::is_same_v<T, EventCtrlStmt>) {
            if (node.body != nullptr)
              ScanStmtClassSpecs(*node.body, env);
          }
        },
        s.node);
  }

  Status ResolveUnpackedDims(const std::vector<RangeDim>& dims, const ScopeEnv& env,
                             std::vector<ResolvedUnpackedDim>& out) {
    for (const RangeDim& d : dims) {
      ResolvedUnpackedDim rd;
      rd.kind = d.kind;
      rd.assoc_key_type = d.assoc_key_type;
      if (d.kind == RangeDim::Kind::kRange && d.msb != nullptr && d.lsb != nullptr) {
        SVPP_ASSIGN_OR_RETURN(const int64_t l, EvalConstI64(*d.msb, env));
        SVPP_ASSIGN_OR_RETURN(const int64_t r, EvalConstI64(*d.lsb, env));
        rd.left = static_cast<int32_t>(l);
        rd.right = static_cast<int32_t>(r);
        rd.count = static_cast<uint32_t>(std::abs(l - r) + 1);
      } else if (d.kind == RangeDim::Kind::kSize && d.msb != nullptr) {
        auto sz_res = EvalConstI64(*d.msb, env);
        if (!sz_res.has_value()) {
          if (const auto* id = std::get_if<IdentExpr>(&d.msb->node); id != nullptr) {
            rd.kind = RangeDim::Kind::kAssociative;
            rd.assoc_key_type = id->name;
            out.push_back(std::move(rd));
            continue;
          }
          return std::unexpected(sz_res.error());
        }
        const int64_t sz = *sz_res;
        rd.left = 0;
        rd.right = static_cast<int32_t>(std::max<int64_t>(1, sz) - 1);
        rd.count = static_cast<uint32_t>(std::max<int64_t>(1, sz));
      }
      out.push_back(std::move(rd));
    }
    return OkStatus();
  }

  // ===========================================================================
  // Compile-Time Constant Evaluator (delegated to elab_eval.cpp)
  // ===========================================================================

  Result<int64_t> EvalConstI64(const Expr& e, const ScopeEnv& env) const {
    return detail::EvalElabConstI64(e, env, pkg_envs_);
  }

  Result<ConstValue> EvalConst(const Expr& e, const ScopeEnv& env) const {
    return detail::EvalElabConst(e, env, pkg_envs_);
  }

  const CompilationUnit& unit_;
  const ElaborateOptions& opts_;
  ScopeEnv unit_scope_;
  std::unordered_map<std::string, const PackageDecl*> packages_;
  std::unordered_map<std::string, ScopeEnv> pkg_envs_;
  std::unordered_map<std::string, const ModuleDecl*> modules_;
  mutable std::unordered_map<std::string, ClassSpecialization> class_specializations_;
};

size_t CountInstances(const ElaboratedInstance& inst) noexcept {
  size_t n = 1;
  for (const ElaboratedInstance& c : inst.children) {
    n += CountInstances(c);
  }
  return n;
}

size_t CountSignals(const ElaboratedInstance& inst) noexcept {
  size_t n = inst.ports.size() + inst.signals.size();
  for (const ElaboratedInstance& c : inst.children) {
    n += CountSignals(c);
  }
  return n;
}

}  // namespace

size_t ElaboratedDesign::TotalInstances() const noexcept {
  size_t total = 0;
  for (const ElaboratedInstance& r : roots) {
    total += CountInstances(r);
  }
  return total;
}

size_t ElaboratedDesign::TotalSignals() const noexcept {
  size_t total = 0;
  for (const ElaboratedInstance& r : roots) {
    total += CountSignals(r);
  }
  return total;
}

Result<ElaboratedDesign> Elaborate(const CompilationUnit& unit, const ElaborateOptions& options) {
  Elaborator elab(unit, options);
  return elab.Run();
}

}  // namespace svpp::lang
