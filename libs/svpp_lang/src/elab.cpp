#include "svpp/lang/elab.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <unordered_set>
#include <utility>

namespace svpp::lang {

namespace {

uint32_t Clog2U64(uint64_t v) noexcept {
  if (v <= 1u) {
    return 0u;
  }
  uint64_t x = v - 1u;
  uint32_t bits = 0;
  while (x > 0u) {
    x >>= 1u;
    ++bits;
  }
  return bits;
}

class Elaborator {
 public:
  Elaborator(const CompilationUnit& unit, const ElaborateOptions& opts)
      : unit_(unit), opts_(opts) {}

  Result<ElaboratedDesign> Run() {
    ElaboratedDesign design;
    design.timescale = unit_.timescale;

    // 1. Index packages, modules, interfaces, and $unit declarations.
    for (const PackageDecl& pkg : unit_.packages) {
      packages_.emplace(pkg.name, &pkg);
      design.packages.emplace(pkg.name, &pkg);
      SVPP_RETURN_IF_ERROR(CollectPackageSymbols(pkg));
    }

    for (const ModuleItem& item : unit_.unit_items) {
      if (const auto* td = std::get_if<TypedefDecl>(&item.node); td != nullptr) {
        SVPP_ASSIGN_OR_RETURN(ResolvedType rt, ResolveType(td->type, unit_scope_));
        unit_scope_.typedefs.insert_or_assign(td->name, std::move(rt));
      } else if (const auto* p = std::get_if<ParamDecl>(&item.node); p != nullptr) {
        if (p->default_value != nullptr) {
          SVPP_ASSIGN_OR_RETURN(ConstValue cv, EvalConst(*p->default_value, unit_scope_));
          unit_scope_.params.insert_or_assign(p->name, std::move(cv));
        }
      } else if (const auto* imp = std::get_if<ImportDecl>(&item.node); imp != nullptr) {
        SVPP_RETURN_IF_ERROR(ApplyImport(*imp, unit_scope_));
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
      }
    }

    for (const ModuleDecl& mod : unit_.modules) {
      modules_.emplace(mod.name, &mod);
    }

    if (unit_.modules.empty()) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration, "no module declarations found in compilation unit"));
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
        return std::unexpected(
            Error::Make(ErrorCode::kElaboration,
                        fmt::format("top module '{}' not found", *opts_.top_module))
                .WithSuggestions(DidYouMean(*opts_.top_module, names)));
      }
      tops.push_back(it->second);
    } else {
      // Auto-infer: modules that are never instantiated by any other module (excluding interfaces).
      std::unordered_set<std::string_view> instantiated;
      for (const ModuleDecl& mod : unit_.modules) {
        CollectInstantiatedNames(mod.items, instantiated);
      }
      for (const ModuleDecl& mod : unit_.modules) {
        if (!mod.is_interface && !instantiated.contains(mod.name)) {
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
      SVPP_ASSIGN_OR_RETURN(ElaboratedInstance inst,
                            ElaborateModule(*top, top->name, top->name, top_overrides, nullptr, 0));
      design.roots.push_back(std::move(inst));
    }
    design.class_specializations = std::move(class_specializations_);

    return design;
  }

 private:
  struct ScopeEnv {
    std::unordered_map<std::string, ConstValue> params;
    std::unordered_map<std::string, ResolvedType> typedefs;
    std::unordered_map<std::string, Logic4> enums;
  };

  void CollectInstantiatedNames(const std::vector<ModuleItem>& items,
                                std::unordered_set<std::string_view>& out) const {
    for (const ModuleItem& item : items) {
      if (const auto* inst = std::get_if<ModuleInstDecl>(&item.node); inst != nullptr) {
        out.insert(inst->module_type);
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
      if (const auto* imp = std::get_if<ImportDecl>(&item.node); imp != nullptr) {
        SVPP_RETURN_IF_ERROR(ApplyImport(*imp, env));
      } else if (const auto* p = std::get_if<ParamDecl>(&item.node); p != nullptr) {
        if (p->default_value != nullptr) {
          SVPP_ASSIGN_OR_RETURN(ConstValue cv, EvalConst(*p->default_value, env));
          env.params.insert_or_assign(p->name, std::move(cv));
        }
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
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration, fmt::format("unknown package '{}'", imp.package_name), imp.loc));
    }
    const ScopeEnv& src = it->second;
    if (imp.symbol_name == "*") {
      for (const auto& [k, v] : src.params)
        env.params.insert_or_assign(k, v);
      for (const auto& [k, v] : src.typedefs)
        env.typedefs.insert_or_assign(k, v);
      for (const auto& [k, v] : src.enums)
        env.enums.insert_or_assign(k, v);
    } else {
      if (const auto pit = src.params.find(imp.symbol_name); pit != src.params.end()) {
        env.params.insert_or_assign(pit->first, pit->second);
      }
      if (const auto tit = src.typedefs.find(imp.symbol_name); tit != src.typedefs.end()) {
        env.typedefs.insert_or_assign(tit->first, tit->second);
      }
      if (const auto eit = src.enums.find(imp.symbol_name); eit != src.enums.end()) {
        env.enums.insert_or_assign(eit->first, eit->second);
      }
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
      uint32_t depth) {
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

    // 1. Apply any header imports first.
    for (const ModuleItem& item : mod.items) {
      if (const auto* imp = std::get_if<ImportDecl>(&item.node); imp != nullptr) {
        SVPP_RETURN_IF_ERROR(ApplyImport(*imp, env));
      }
    }

    // 2. Bind header parameter ports (override takes precedence over default).
    for (const ParamDecl& p : mod.params) {
      if (p.is_type_param) {
        SVPP_ASSIGN_OR_RETURN(ResolvedType rt, ResolveType(p.type, env));
        env.typedefs.insert_or_assign(p.name, std::move(rt));
        continue;
      }
      if (const auto oit = overrides.find(p.name); oit != overrides.end()) {
        env.params.insert_or_assign(p.name, oit->second);
      } else if (p.default_value != nullptr) {
        SVPP_ASSIGN_OR_RETURN(ConstValue cv, EvalConst(*p.default_value, env));
        env.params.insert_or_assign(p.name, std::move(cv));
      } else {
        env.params.insert_or_assign(p.name, Logic4::Zero(32, true));
      }
    }

    // 3. Resolve ports.
    for (const PortDecl& port : mod.ports) {
      SVPP_ASSIGN_OR_RETURN(ResolvedType rt, ResolveType(port.type, env));
      std::vector<ResolvedUnpackedDim> udims;
      SVPP_RETURN_IF_ERROR(ResolveUnpackedDims(port.unpacked_dims, env, udims));
      out.ports.push_back(ElaboratedSignal{
          .name = port.name,
          .port_dir = port.dir,
          .type = std::move(rt),
          .unpacked_dims = std::move(udims),
          .init_expr = port.default_value.get(),
          .is_static = true,
          .loc = port.loc,
      });
    }

    // 4. Process module body items (including generate expansion).
    SVPP_RETURN_IF_ERROR(ElaborateItems(mod.items, env, out, "", depth));

    out.params = std::move(env.params);
    out.typedefs = std::move(env.typedefs);
    out.enum_constants = std::move(env.enums);
    return out;
  }

  Status ElaborateItems(const std::vector<ModuleItem>& items, ScopeEnv& env,
                        ElaboratedInstance& out, const std::string& gen_prefix, uint32_t depth) {
    for (const ModuleItem& item : items) {
      SVPP_RETURN_IF_ERROR(std::visit(
          [&](const auto& node) -> Status {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, ImportDecl>) {
              return ApplyImport(node, env);
            } else if constexpr (std::is_same_v<T, ParamDecl>) {
              if (node.is_type_param) {
                SVPP_ASSIGN_OR_RETURN(ResolvedType rt, ResolveType(node.type, env));
                env.typedefs.insert_or_assign(node.name, std::move(rt));
              } else if (node.default_value != nullptr) {
                SVPP_ASSIGN_OR_RETURN(ConstValue cv, EvalConst(*node.default_value, env));
                env.params.insert_or_assign(node.name, std::move(cv));
              }
              return OkStatus();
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
                  .loc = node.loc,
              });
              return OkStatus();
            } else if constexpr (std::is_same_v<T, ContinuousAssignDecl>) {
              out.assigns.push_back(&node);
              return OkStatus();
            } else if constexpr (std::is_same_v<T, ProcessDecl>) {
              if (node.body != nullptr) {
                ScanStmtClassSpecs(*node.body, env);
              }
              out.processes.push_back(&node);
              return OkStatus();
            } else if constexpr (std::is_same_v<T, GateInstDecl>) {
              out.gates.push_back(&node);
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
                return ElaborateItems(node.then_items, env, out, sub, depth);
              }
              if (!node.else_items.empty()) {
                const std::string sub =
                    node.else_label.empty()
                        ? gen_prefix
                        : (gen_prefix.empty() ? node.else_label
                                              : gen_prefix + "." + node.else_label);
                return ElaborateItems(node.else_items, env, out, sub, depth);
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
                iter_env.params.insert_or_assign(node.var_name, Logic4::FromI64(32, cur, true));
                SVPP_ASSIGN_OR_RETURN(const int64_t cond, EvalConstI64(*node.cond_expr, iter_env));
                if (cond == 0) {
                  break;
                }
                const std::string lbl = node.block_label.empty()
                                            ? fmt::format("genblk[{}]", cur)
                                            : fmt::format("{}[{}]", node.block_label, cur);
                const std::string sub =
                    gen_prefix.empty() ? lbl : fmt::format("{}.{}", gen_prefix, lbl);
                SVPP_RETURN_IF_ERROR(ElaborateItems(node.body_items, iter_env, out, sub, depth));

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
              const auto mit = modules_.find(node.module_type);
              if (mit == modules_.end()) {
                std::vector<std::string_view> names;
                names.reserve(unit_.modules.size());
                for (const ModuleDecl& m : unit_.modules) {
                  names.push_back(m.name);
                }
                return std::unexpected(
                    Error::Make(ErrorCode::kElaboration,
                                fmt::format("unknown module or interface '{}'", node.module_type),
                                node.loc)
                        .WithSuggestions(DidYouMean(node.module_type, names)));
              }
              const ModuleDecl& child_mod = *mit->second;
              std::unordered_map<std::string, ConstValue> child_overrides;
              for (size_t i = 0; i < node.param_overrides.size(); ++i) {
                const NamedConn& ov = node.param_overrides[i];
                if (ov.expr == nullptr) {
                  continue;
                }
                SVPP_ASSIGN_OR_RETURN(ConstValue val, EvalConst(*ov.expr, env));
                if (!ov.port_name.empty()) {
                  child_overrides.insert_or_assign(ov.port_name, std::move(val));
                } else if (i < child_mod.params.size()) {
                  child_overrides.insert_or_assign(child_mod.params[i].name, std::move(val));
                }
              }
              const std::string cname =
                  gen_prefix.empty() ? node.inst_name : (gen_prefix + "." + node.inst_name);
              const std::string cpath = out.full_path + "." + cname;
              SVPP_ASSIGN_OR_RETURN(
                  ElaboratedInstance child,
                  ElaborateModule(child_mod, cname, cpath, child_overrides, &node, depth + 1));
              out.children.push_back(std::move(child));
              return OkStatus();
            }
            return OkStatus();
          },
          item.node));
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
      case BaseTypeKind::kStructPacked: {
        // IEEE 1800-2023 §7.2.1: first declared field occupies the MOST significant bits,
        // last declared field occupies bit 0 (LSB).
        std::vector<ResolvedType> field_types;
        field_types.reserve(dt.struct_fields.size());
        uint32_t total_bits = 0;
        bool any_four_state = false;
        for (const StructFieldDecl& f : dt.struct_fields) {
          SVPP_ASSIGN_OR_RETURN(ResolvedType ft, ResolveType(*f.type, env));
          total_bits += ft.width;
          any_four_state = any_four_state || ft.four_state;
          field_types.push_back(std::move(ft));
        }
        uint32_t cursor = total_bits;
        for (size_t i = 0; i < dt.struct_fields.size(); ++i) {
          const ResolvedType& ft = field_types[i];
          cursor -= ft.width;
          rt.struct_fields.push_back(ResolvedStructField{
              .name = dt.struct_fields[i].name,
              .lsb_offset = cursor,
              .width = ft.width,
              .is_signed = ft.is_signed,
              .four_state = ft.four_state,
              .sub_fields = ft.struct_fields,
          });
        }
        rt.width = std::max<uint32_t>(1, total_bits);
        rt.msb = static_cast<int32_t>(rt.width - 1);
        rt.lsb = 0;
        rt.four_state = any_four_state;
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
            std::string mangled = dt.type_name + "#(";
            for (size_t ai = 0; ai < dt.class_param_args.size(); ++ai) {
              const ClassParamArg& arg = dt.class_param_args[ai];
              if (ai > 0) {
                mangled += ',';
              }
              if (!arg.param_name.empty()) {
                mangled += "." + arg.param_name + "=";
              }
              ClassSpecArg sa;
              sa.param_name = arg.param_name;
              if (arg.is_type && arg.type_val != nullptr) {
                sa.is_type = true;
                SVPP_ASSIGN_OR_RETURN(sa.type_val, ResolveType(*arg.type_val, env));
                mangled += fmt::format("T{}_{}_{}_{}", static_cast<int>(sa.type_val.kind),
                                       sa.type_val.width, sa.type_val.is_signed ? "s" : "u",
                                       sa.type_val.type_name);
              } else if (arg.expr_val != nullptr) {
                if (auto iv = EvalConstI64(*arg.expr_val, env); iv.has_value()) {
                  sa.is_type = false;
                  sa.value_val = Logic4::FromI64(32, *iv, true);
                  mangled += std::to_string(*iv);
                } else if (const auto* id = std::get_if<IdentExpr>(&arg.expr_val->node);
                           id != nullptr) {
                  DataType named_dt;
                  named_dt.kind = BaseTypeKind::kNamed;
                  named_dt.type_name = id->name;
                  named_dt.package_name = id->package_scope;
                  sa.is_type = true;
                  SVPP_ASSIGN_OR_RETURN(sa.type_val, ResolveType(named_dt, env));
                  mangled += fmt::format("T{}_{}_{}_{}", static_cast<int>(sa.type_val.kind),
                                         sa.type_val.width, sa.type_val.is_signed ? "s" : "u",
                                         sa.type_val.type_name);
                }
              }
              spec.args.push_back(std::move(sa));
            }
            mangled += ')';
            spec.mangled_name = mangled;
            rt.type_name = mangled;
            class_specializations_.emplace(mangled, std::move(spec));
          }
        }
        break;
      }
    }

    // Apply packed dimensions (`logic [7:0]`, `logic [3:0][7:0]`, ...).
    if (!dt.packed_dims.empty()) {
      uint32_t packed_mult = rt.width;
      if (dt.kind == BaseTypeKind::kLogic || dt.kind == BaseTypeKind::kBit) {
        packed_mult = 1;
      }
      int32_t first_msb = 0;
      int32_t first_lsb = 0;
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
          }
        } else if (d.kind == RangeDim::Kind::kSize && d.msb != nullptr) {
          SVPP_ASSIGN_OR_RETURN(const int64_t sz, EvalConstI64(*d.msb, env));
          const auto span = static_cast<uint32_t>(std::max<int64_t>(1, sz));
          packed_mult *= span;
          if (i == 0) {
            first_msb = static_cast<int32_t>(span - 1);
            first_lsb = 0;
          }
        }
      }
      rt.width = std::max<uint32_t>(1, packed_mult);
      rt.msb = (dt.packed_dims.size() == 1) ? first_msb : static_cast<int32_t>(rt.width - 1);
      rt.lsb = (dt.packed_dims.size() == 1) ? first_lsb : 0;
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
        SVPP_ASSIGN_OR_RETURN(const int64_t sz, EvalConstI64(*d.msb, env));
        rd.left = 0;
        rd.right = static_cast<int32_t>(std::max<int64_t>(1, sz) - 1);
        rd.count = static_cast<uint32_t>(std::max<int64_t>(1, sz));
      }
      out.push_back(std::move(rd));
    }
    return OkStatus();
  }

  // ===========================================================================
  // Compile-Time Constant Evaluator
  // ===========================================================================

  Result<int64_t> EvalConstI64(const Expr& e, const ScopeEnv& env) {
    SVPP_ASSIGN_OR_RETURN(ConstValue cv, EvalConst(e, env));
    const auto* lv = std::get_if<Logic4>(&cv);
    if (lv == nullptr) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration, "expected integer constant expression", e.loc));
    }
    const auto wide = lv->Resize(64, lv->IsSigned()).ToU64();
    if (!wide.has_value()) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration, "constant expression contains X/Z", e.loc));
    }
    return static_cast<int64_t>(*wide);
  }

  Result<ConstValue> EvalConst(const Expr& e, const ScopeEnv& env) {
    return std::visit(
        [&](const auto& node) -> Result<ConstValue> {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, IntLiteralExpr>) {
            auto parsed = Logic4::ParseSvLiteral(node.raw);
            if (!parsed.has_value()) {
              return std::unexpected(Error::Make(
                  ErrorCode::kCompile,
                  fmt::format("invalid SystemVerilog integer literal '{}'", node.raw), e.loc));
            }
            return ConstValue{std::move(*parsed)};
          } else if constexpr (std::is_same_v<T, StringLiteralExpr>) {
            return ConstValue{node.value};
          } else if constexpr (std::is_same_v<T, IdentExpr>) {
            const ScopeEnv* lookup = &env;
            if (!node.package_scope.empty()) {
              const auto pit = pkg_envs_.find(node.package_scope);
              if (pit != pkg_envs_.end()) {
                lookup = &pit->second;
              }
            }
            if (const auto pit = lookup->params.find(node.name); pit != lookup->params.end()) {
              return pit->second;
            }
            if (const auto eit = lookup->enums.find(node.name); eit != lookup->enums.end()) {
              return ConstValue{eit->second};
            }
            return std::unexpected(
                Error::Make(ErrorCode::kElaboration,
                            fmt::format("unknown constant identifier '{}'", node.name), e.loc));
          } else if constexpr (std::is_same_v<T, UnaryExpr>) {
            SVPP_ASSIGN_OR_RETURN(const int64_t v, EvalConstI64(*node.operand, env));
            switch (node.op) {
              case UnaryOp::kPlus:
                return ConstValue{Logic4::FromI64(32, v, true)};
              case UnaryOp::kMinus:
                return ConstValue{Logic4::FromI64(32, -v, true)};
              case UnaryOp::kBitNot:
                return ConstValue{
                    Logic4::FromI64(32, static_cast<int64_t>(~static_cast<uint64_t>(v)), true)};
              case UnaryOp::kLogNot:
                return ConstValue{Logic4::FromU64(1, v == 0 ? 1u : 0u)};
              default:
                return ConstValue{Logic4::FromI64(32, v, true)};
            }
          } else if constexpr (std::is_same_v<T, BinaryExpr>) {
            SVPP_ASSIGN_OR_RETURN(const int64_t a, EvalConstI64(*node.lhs, env));
            SVPP_ASSIGN_OR_RETURN(const int64_t b, EvalConstI64(*node.rhs, env));
            int64_t r = 0;
            switch (node.op) {
              case BinaryOp::kAdd:
                r = a + b;
                break;
              case BinaryOp::kSub:
                r = a - b;
                break;
              case BinaryOp::kMul:
                r = a * b;
                break;
              case BinaryOp::kDiv:
                r = (b != 0) ? (a / b) : 0;
                break;
              case BinaryOp::kMod:
                r = (b != 0) ? (a % b) : 0;
                break;
              case BinaryOp::kPow: {
                r = 1;
                for (int64_t k = 0; k < b && k < 63; ++k) {
                  r *= a;
                }
                break;
              }
              case BinaryOp::kBitAnd:
                r = static_cast<int64_t>(static_cast<uint64_t>(a) & static_cast<uint64_t>(b));
                break;
              case BinaryOp::kBitOr:
                r = static_cast<int64_t>(static_cast<uint64_t>(a) | static_cast<uint64_t>(b));
                break;
              case BinaryOp::kBitXor:
                r = static_cast<int64_t>(static_cast<uint64_t>(a) ^ static_cast<uint64_t>(b));
                break;
              case BinaryOp::kBitXnor:
                r = static_cast<int64_t>(~(static_cast<uint64_t>(a) ^ static_cast<uint64_t>(b)));
                break;
              case BinaryOp::kLogAnd:
                r = (a != 0 && b != 0) ? 1 : 0;
                break;
              case BinaryOp::kLogOr:
                r = (a != 0 || b != 0) ? 1 : 0;
                break;
              case BinaryOp::kEq:
              case BinaryOp::kCaseEq:
              case BinaryOp::kWildEq:
                r = (a == b) ? 1 : 0;
                break;
              case BinaryOp::kNeq:
              case BinaryOp::kCaseNeq:
              case BinaryOp::kWildNeq:
                r = (a != b) ? 1 : 0;
                break;
              case BinaryOp::kLt:
                r = (a < b) ? 1 : 0;
                break;
              case BinaryOp::kLe:
                r = (a <= b) ? 1 : 0;
                break;
              case BinaryOp::kGt:
                r = (a > b) ? 1 : 0;
                break;
              case BinaryOp::kGe:
                r = (a >= b) ? 1 : 0;
                break;
              case BinaryOp::kShl:
              case BinaryOp::kAShl: {
                const auto sh = static_cast<uint32_t>(static_cast<uint64_t>(b) & 63u);
                r = static_cast<int64_t>(static_cast<uint64_t>(a) << sh);
                break;
              }
              case BinaryOp::kShr: {
                const auto sh = static_cast<uint32_t>(static_cast<uint64_t>(b) & 63u);
                r = static_cast<int64_t>(static_cast<uint64_t>(a) >> sh);
                break;
              }
              case BinaryOp::kAShr: {
                const auto sh = static_cast<uint32_t>(static_cast<uint64_t>(b) & 63u);
                const auto ua = static_cast<uint64_t>(a);
                const uint64_t fill = (a < 0 && sh > 0) ? (~uint64_t{0} << (64u - sh)) : 0u;
                r = static_cast<int64_t>((ua >> sh) | fill);
                break;
              }
              case BinaryOp::kImplies:
                r = (a == 0 || b != 0) ? 1 : 0;
                break;
              case BinaryOp::kIff:
                r = ((a != 0) == (b != 0)) ? 1 : 0;
                break;
            }
            return ConstValue{Logic4::FromI64(32, r, true)};
          } else if constexpr (std::is_same_v<T, TernaryExpr>) {
            SVPP_ASSIGN_OR_RETURN(const int64_t c, EvalConstI64(*node.cond, env));
            return EvalConst(c != 0 ? *node.then_expr : *node.else_expr, env);
          } else if constexpr (std::is_same_v<T, CallExpr>) {
            if (const auto* id = std::get_if<IdentExpr>(&node.callee->node); id != nullptr) {
              if (id->name == "$clog2" && node.args.size() == 1) {
                SVPP_ASSIGN_OR_RETURN(const int64_t v, EvalConstI64(*node.args[0], env));
                const uint32_t res = (v <= 1) ? 0u : Clog2U64(static_cast<uint64_t>(v));
                return ConstValue{Logic4::FromU64(32, res, true)};
              }
              if (id->name == "$bits" && node.args.size() == 1) {
                if (const auto* tid = std::get_if<IdentExpr>(&node.args[0]->node); tid != nullptr) {
                  if (const auto tit = env.typedefs.find(tid->name); tit != env.typedefs.end()) {
                    return ConstValue{Logic4::FromU64(32, tit->second.width, true)};
                  }
                }
                return ConstValue{Logic4::FromU64(32, 32, true)};
              }
            }
            return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                               "unsupported function call in constant expression",
                                               e.loc));
          } else if constexpr (std::is_same_v<T, CastExpr>) {
            return EvalConst(*node.operand, env);
          } else {
            return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                               "non-constant expression in elaboration", e.loc));
          }
        },
        e.node);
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
