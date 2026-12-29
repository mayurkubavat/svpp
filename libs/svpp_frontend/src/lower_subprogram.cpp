/**
 * @file lower_subprogram.cpp
 * @brief Pass 2–3 subprogram signature registration, DPI-C import stubs, and body lowering.
 */
#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <unordered_set>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

Status Lowerer::RegisterAllSubprogramSignatures() {
  // Index out-of-block `ClassName::method` definitions across `$unit`, packages, and modules.
  struct OutOfBlockDef {
    const lang::SubprogramDecl* decl = nullptr;
    std::optional<size_t> scope_idx;
    std::string pkg_name;
  };
  std::unordered_map<std::string, OutOfBlockDef> extern_defs;
  std::unordered_map<std::string, std::unordered_map<std::string, OutOfBlockDef>> pkg_extern_defs;
  auto index_out_of_block = [&](const lang::SubprogramDecl* sub, std::optional<size_t> sidx,
                                const std::string& pname) {
    if (sub != nullptr && sub->name.find("::") != std::string::npos) {
      OutOfBlockDef def{.decl = sub, .scope_idx = sidx, .pkg_name = pname};
      if (!pname.empty()) {
        pkg_extern_defs[pname].insert_or_assign(sub->name, def);
      } else if (!sidx.has_value()) {
        pkg_extern_defs["$unit"].insert_or_assign(sub->name, def);
      }
      extern_defs.try_emplace(sub->name, std::move(def));
    }
  };
  for (const auto& [uname, usub] : elab_.unit_subprograms) {
    (void)uname;
    index_out_of_block(usub, std::nullopt, {});
  }
  for (const auto& [pname, pdecl] : elab_.packages) {
    for (const lang::ModuleItem& item : pdecl->items) {
      if (const auto* sub = std::get_if<lang::SubprogramDecl>(&item.node); sub != nullptr) {
        index_out_of_block(sub, std::nullopt, pname);
      }
    }
  }
  for (size_t sidx = 0; sidx < scopes_.size(); ++sidx) {
    for (const lang::SubprogramDecl* sub : scopes_[sidx].elab->Subprograms()) {
      index_out_of_block(sub, sidx, {});
    }
  }

  // 0. Class methods (register own methods first, then compose vtables root -> derived so
  // specialized base classes appended later in `design_.classes` inherit properly!).
  std::vector<std::unordered_map<std::string, uint32_t>> own_vtable(design_.classes.size());
  std::vector<std::unordered_map<std::string, uint32_t>> own_static(design_.classes.size());
  std::vector<std::unordered_map<std::string, ir::ClassMemberAccess>> own_method_acc(
      design_.classes.size());
  std::vector<std::unordered_map<std::string, ir::ClassMemberAccess>> own_static_acc(
      design_.classes.size());
  for (size_t ci = 0; ci < design_.classes.size(); ++ci) {
    ir::SimClassDef& cdef = design_.classes[ci];
    const lang::ClassDecl* cast = class_ast_by_id_[ci];
    const ScopedClassCtx cls_guard(current_class_, cdef.id);
    const ScopedPkgCtx pkg_guard(
        current_pkg_ctx_, (ci < class_pkg_by_id_.size()) ? class_pkg_by_id_[ci] : std::string{});
    for (const lang::SubprogramDecl& m : cast->methods) {
      const ir::ClassMemberAccess macc{
          .is_local = m.is_local,
          .is_protected = m.is_protected,
          .is_virtual = m.is_virtual || m.is_pure || cast->is_interface_class,
          .owner_class = cdef.id};
      if (m.name != "new") {
        own_method_acc[ci].insert_or_assign(m.name, macc);
        if (m.is_static) {
          own_static_acc[ci].insert_or_assign(m.name, macc);
        }
      }
      const lang::SubprogramDecl* impl_decl = &m;
      std::optional<size_t> impl_scope = std::nullopt;
      if (ci < class_owner_inst_by_id_.size() && class_owner_inst_by_id_[ci] != nullptr) {
        if (const auto sit = scope_by_elab_.find(class_owner_inst_by_id_[ci]);
            sit != scope_by_elab_.end()) {
          impl_scope = sit->second;
        }
      }
      std::string impl_pkg = (ci < class_pkg_by_id_.size()) ? class_pkg_by_id_[ci] : std::string{};
      auto make_ps = [&](uint32_t sid, const lang::SubprogramDecl* d,
                         const lang::SubprogramDecl* proto = nullptr) {
        return PendingSubprogram{.id = sid,
                                 .scope_idx = impl_scope,
                                 .pkg_name = impl_pkg,
                                 .owner_class = cdef.id,
                                 .decl = d,
                                 .proto_decl = proto};
      };
      if (m.is_extern || (cast->is_interface_class && m.body.empty())) {
        if (m.is_pure || (cast->is_interface_class && m.body.empty())) {
          const uint32_t stub_id = RegisterSubprogramStub(cdef.name + "::" + m.name, impl_scope, m);
          pure_subprogram_meta_.insert_or_assign(stub_id, make_ps(stub_id, &m));
          if (m.name != "new") {
            own_vtable[ci].insert_or_assign(m.name, stub_id);
          }
          continue;
        }
        const std::string oob_key = cast->name + "::" + m.name;
        const lang::SubprogramDecl* matched_oob = nullptr;
        if (impl_scope.has_value()) {
          for (const lang::SubprogramDecl* sub : scopes_[*impl_scope].elab->Subprograms()) {
            if (sub != nullptr && sub->name == oob_key) {
              matched_oob = sub;
              break;
            }
          }
        }
        if (matched_oob != nullptr) {
          impl_decl = matched_oob;
        } else {
          const OutOfBlockDef* matched_pkg_oob = nullptr;
          const std::string pkg_key = impl_pkg.empty() ? std::string("$unit") : impl_pkg;
          if (const auto pit = pkg_extern_defs.find(pkg_key); pit != pkg_extern_defs.end()) {
            if (const auto oit = pit->second.find(oob_key); oit != pit->second.end()) {
              matched_pkg_oob = &oit->second;
            }
          }
          if (matched_pkg_oob == nullptr) {
            if (const auto oit = extern_defs.find(oob_key);
                oit != extern_defs.end() && oit->second.pkg_name == impl_pkg) {
              matched_pkg_oob = &oit->second;
            }
          }
          if (matched_pkg_oob == nullptr) {
            continue;
          }
          impl_decl = matched_pkg_oob->decl;
          impl_scope = matched_pkg_oob->scope_idx;
          if (!matched_pkg_oob->pkg_name.empty()) {
            impl_pkg = matched_pkg_oob->pkg_name;
          }
        }
      }
      if (m.name == "new" && m.has_default_ctor_arg && m.body.empty()) {
        continue;
      }
      const uint32_t id = RegisterSubprogramStub(cdef.name + "::" + m.name, impl_scope, *impl_decl);
      if (m.is_extern && impl_decl != &m) {
        extern_method_proto_.insert_or_assign(id, &m);
      }
      if (m.name == "new") {
        cdef.constructor_id = id;
      } else {
        own_vtable[ci].insert_or_assign(m.name, id);
        if (m.is_static) {
          own_static[ci].insert_or_assign(m.name, id);
        }
      }
      pending_subprograms_.push_back(
          make_ps(id, impl_decl, (m.is_extern && impl_decl != &m) ? &m : nullptr));
    }
  }
  for (size_t ci = 0; ci < design_.classes.size(); ++ci) {
    std::vector<size_t> chain;
    for (size_t cur = ci, guard = 0; guard < 32u; ++guard) {
      chain.push_back(cur);
      if (!design_.classes[cur].base_class.IsValid())
        break;
      cur = design_.classes[cur].base_class.Index();
    }
    std::ranges::reverse(chain);
    ir::SimClassDef& cdef = design_.classes[ci];
    for (size_t ancestor : chain) {
      for (const auto& [mname, mid] : own_vtable[ancestor])
        cdef.vtable.insert_or_assign(mname, mid);
      for (const auto& [mname, mid] : own_static[ancestor])
        cdef.static_methods.insert_or_assign(mname, mid);
      for (const auto& [mname, macc] : own_method_acc[ancestor]) {
        ir::ClassMemberAccess merged = macc;
        if (const auto prev = cdef.method_access.find(mname); prev != cdef.method_access.end())
          merged.is_virtual = merged.is_virtual || prev->second.is_virtual;
        cdef.method_access.insert_or_assign(mname, merged);
      }
      for (const auto& [mname, macc] : own_static_acc[ancestor])
        cdef.static_method_access.insert_or_assign(mname, macc);
    }
    PropagateInterfaceVirtualFlags(ci, chain);
    if (!cdef.constructor_id.has_value() && class_ast_by_id_[ci] != nullptr)
      for (const lang::SubprogramDecl& m : class_ast_by_id_[ci]->methods)
        if (m.name == "new" && m.has_default_ctor_arg && m.body.empty()) {
          const bool has_own_inits = std::ranges::any_of(
              class_ast_by_id_[ci]->fields,
              [](const lang::VarDecl& f) { return !f.is_static && f.init != nullptr; });
          if (!has_own_inits)
            for (size_t ancestor : chain)
              if (ancestor != ci && design_.classes[ancestor].constructor_id.has_value())
                cdef.constructor_id = design_.classes[ancestor].constructor_id;
          break;
        }
  }
  SynthesizeDefaultConstructors();
  SVPP_RETURN_IF_ERROR(ValidateClassHierarchy());

  // 1. Package subprograms (skipping out-of-block `Class::method` already bound above).
  for (const auto& [pname, pdecl] : elab_.packages) {
    const ScopedPkgCtx pkg_guard(current_pkg_ctx_, pname);
    for (const lang::ModuleItem& item : pdecl->items) {
      if (const auto* sub = std::get_if<lang::SubprogramDecl>(&item.node); sub != nullptr) {
        if (sub->name.find("::") != std::string::npos) {
          continue;
        }
        const uint32_t id = RegisterSubprogramStub(pname + "::" + sub->name, std::nullopt, *sub);
        pkg_subprograms_[pname].emplace(sub->name, id);
        pending_subprograms_.push_back(
            PendingSubprogram{.id = id, .scope_idx = std::nullopt, .pkg_name = pname, .decl = sub});
      }
    }
  }

  // 1b. Import `$unit`-level `import pkg::*;` subprograms into `unit_subprograms_`.
  for (const lang::ImportDecl& imp : elab_.unit_imports)
    if (const auto pit = pkg_subprograms_.find(imp.package_name); pit != pkg_subprograms_.end()) {
      if (imp.symbol_name == "*")
        for (const auto& [fn, id] : pit->second)
          unit_subprograms_.insert_or_assign(fn, id);
      else if (const auto fit = pit->second.find(imp.symbol_name); fit != pit->second.end())
        unit_subprograms_.insert_or_assign(fit->first, fit->second);
    }

  // 1c. Register `$unit`-level functions/tasks (skipping out-of-block `Class::method`).
  for (const auto& [uname, usub] : elab_.unit_subprograms) {
    if (usub == nullptr || uname.find("::") != std::string::npos) {
      continue;
    }
    const uint32_t id = RegisterSubprogramStub("$unit::" + uname, std::nullopt, *usub);
    unit_subprograms_.insert_or_assign(uname, id);
    pending_subprograms_.push_back(
        PendingSubprogram{.id = id, .scope_idx = std::nullopt, .pkg_name = {}, .decl = usub});
  }

  // 2. Instance subprograms & package imports into each scope.
  for (size_t sidx = 0; sidx < scopes_.size(); ++sidx) {
    ScopeContext& ctx = scopes_[sidx];
    // Bind imported package functions/tasks into scope.
    for (const lang::ModuleItem& item : ctx.elab->decl->items) {
      if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node); imp != nullptr) {
        if (const auto pit = pkg_subprograms_.find(imp->package_name);
            pit != pkg_subprograms_.end()) {
          if (imp->symbol_name == "*") {
            for (const auto& [fn, id] : pit->second) {
              ctx.subprograms.insert_or_assign(fn, id);
            }
          } else if (const auto fit = pit->second.find(imp->symbol_name);
                     fit != pit->second.end()) {
            ctx.subprograms.insert_or_assign(fit->first, fit->second);
          }
        }
      }
    }
    // Register local module functions/tasks (skipping out-of-block `Class::method`).
    const auto& sub_list = ctx.elab->Subprograms();
    const auto& sub_gctxs = ctx.elab->SubprogramGenCtxs();
    for (size_t si = 0; si < sub_list.size(); ++si) {
      const lang::SubprogramDecl* sub = sub_list[si];
      if (sub->name.find("::") != std::string::npos) {
        continue;
      }
      const std::shared_ptr<const lang::GenerateContext> gctx =
          (si < sub_gctxs.size()) ? sub_gctxs[si] : std::shared_ptr<const lang::GenerateContext>{};
      const bool has_pfx = gctx != nullptr && !gctx->prefix.empty();
      const std::string pfx_name = has_pfx ? (gctx->prefix + "." + sub->name) : sub->name;
      const ScopedGenCtx stub_gen_guard(active_gen_ctx_, active_gen_scope_, gctx.get(), sidx);
      const uint32_t id = RegisterSubprogramStub(ctx.elab->full_path + "." + pfx_name, sidx, *sub);
      if (has_pfx) {
        ctx.subprograms.insert_or_assign(pfx_name, id);
        design_.scopes[ctx.scope_id.Index()].subprograms.insert_or_assign(pfx_name, id);
      } else {
        ctx.subprograms.insert_or_assign(sub->name, id);
        design_.scopes[ctx.scope_id.Index()].subprograms.insert_or_assign(sub->name, id);
      }
      pending_subprograms_.push_back(PendingSubprogram{
          .id = id, .scope_idx = sidx, .pkg_name = {}, .decl = sub, .gen_ctx = gctx});
    }
    // Register local module DPI-C imports (`import "DPI-C" ...`).
    for (const lang::DpiImportDecl* dpi : ctx.elab->DpiDecls()) {
      if (!dpi->is_export) {
        const std::string fpath = ctx.elab->full_path + "." + dpi->sv_name;
        const uint32_t id = RegisterDpiImportStub(fpath, sidx, *dpi);
        ctx.subprograms.insert_or_assign(dpi->sv_name, id);
      }
    }
  }

  // 3. `$unit` & package DPI-C imports.
  for (const auto& [pname, pdecl] : elab_.packages) {
    for (const lang::ModuleItem& item : pdecl->items) {
      if (const auto* dpi = std::get_if<lang::DpiImportDecl>(&item.node);
          dpi != nullptr && !dpi->is_export) {
        const uint32_t id = RegisterDpiImportStub(pname + "::" + dpi->sv_name, std::nullopt, *dpi);
        pkg_subprograms_[pname].insert_or_assign(dpi->sv_name, id);
      }
    }
  }
  for (const auto& [sv_name, dpi] : elab_.unit_dpi_decls) {
    if (dpi != nullptr && !dpi->is_export) {
      const uint32_t id = RegisterDpiImportStub(sv_name, std::nullopt, *dpi);
      unit_subprograms_.insert_or_assign(sv_name, id);
    }
  }

  // 4. Resolve `export "DPI-C"` declarations to their lowered SV subprogram IDs.
  for (ScopeContext& ctx : scopes_) {
    for (const lang::DpiImportDecl* dpi : ctx.elab->DpiDecls()) {
      if (dpi->is_export) {
        if (const auto fit = ctx.subprograms.find(dpi->sv_name); fit != ctx.subprograms.end()) {
          design_.dpi_exports.push_back(ir::SimDpiExport{
              .c_name = dpi->c_name.empty() ? dpi->sv_name : dpi->c_name,
              .sv_name = dpi->sv_name,
              .subprogram_id = fit->second,
              .scope = ctx.scope_id,
          });
        }
      }
    }
  }
  for (const auto& [sv_name, dpi] : elab_.unit_dpi_decls) {
    if (dpi != nullptr && dpi->is_export) {
      if (const auto fit = unit_subprograms_.find(sv_name); fit != unit_subprograms_.end()) {
        design_.dpi_exports.push_back(ir::SimDpiExport{
            .c_name = dpi->c_name.empty() ? dpi->sv_name : dpi->c_name,
            .sv_name = dpi->sv_name,
            .subprogram_id = fit->second,
            .scope = ScopeId::Invalid(),
        });
      }
    }
  }
  return OkStatus();
}

ir::DpiTypeKind Lowerer::ClassifyDpiType(const lang::DataType& dt, const lang::ResolvedType& rt) {
  switch (dt.kind) {
    case lang::BaseTypeKind::kVoid:
      return ir::DpiTypeKind::kVoid;
    case lang::BaseTypeKind::kString:
      return ir::DpiTypeKind::kString;
    case lang::BaseTypeKind::kChandle:
      return ir::DpiTypeKind::kChandle;
    case lang::BaseTypeKind::kLongint:
      return ir::DpiTypeKind::kInt64;
    case lang::BaseTypeKind::kReal:
      return (dt.is_shortreal || rt.is_shortreal) ? ir::DpiTypeKind::kShortReal
                                                  : ir::DpiTypeKind::kReal;
    case lang::BaseTypeKind::kInt:
    case lang::BaseTypeKind::kShortint:
    case lang::BaseTypeKind::kByte:
      return dt.explicit_unsigned ? ir::DpiTypeKind::kUint32 : ir::DpiTypeKind::kInt32;
    case lang::BaseTypeKind::kBit:
      return dt.packed_dims.empty() ? ir::DpiTypeKind::kBitScalar : ir::DpiTypeKind::kBitVec;
    case lang::BaseTypeKind::kLogic:
      return dt.packed_dims.empty() ? ir::DpiTypeKind::kLogicScalar : ir::DpiTypeKind::kLogicVec;
    case lang::BaseTypeKind::kInteger:
    case lang::BaseTypeKind::kTime:
      return ir::DpiTypeKind::kLogicVec;
    case lang::BaseTypeKind::kStructPacked:
      return rt.four_state ? ir::DpiTypeKind::kLogicVec : ir::DpiTypeKind::kBitVec;
    default:
      if (rt.four_state) {
        return ir::DpiTypeKind::kLogicVec;
      }
      if (!rt.struct_fields.empty() || !dt.packed_dims.empty() || rt.width > 32u) {
        return ir::DpiTypeKind::kBitVec;
      }
      return ir::DpiTypeKind::kInt32;
  }
}

uint32_t Lowerer::RegisterDpiImportStub(std::string full_path, std::optional<size_t> scope_idx,
                                        const lang::DpiImportDecl& dpi) {
  const auto id = static_cast<uint32_t>(design_.subprograms.size());
  ir::SimSubprogram ir_sub;
  ir_sub.id = id;
  ir_sub.full_path = std::move(full_path);
  ir_sub.is_task = dpi.is_task;
  ir_sub.is_automatic = true;
  ir_sub.is_dpi_import = true;
  ir_sub.dpi_is_context = dpi.is_context;
  ir_sub.dpi_c_name = dpi.c_name.empty() ? dpi.sv_name : dpi.c_name;
  ir_sub.dpi_scope = scope_idx.has_value() ? scopes_[*scope_idx].scope_id : ScopeId::Invalid();
  ir_sub.owner_scope = ir_sub.dpi_scope;
  ir_sub.loc = dpi.loc;

  if (!dpi.is_task && dpi.return_type.kind != lang::BaseTypeKind::kVoid) {
    ir_sub.returns_void = false;
    const lang::ResolvedType rt = ResolveAstTypeQuick(dpi.return_type, scope_idx);
    ir_sub.return_width = rt.width;
    ir_sub.return_signed = rt.is_signed;
    ir_sub.return_four_state = rt.four_state;
    ir_sub.return_is_real = (rt.kind == lang::BaseTypeKind::kReal);
    ir_sub.return_is_shortreal = (dpi.return_type.is_shortreal || rt.is_shortreal);
    ir_sub.return_dpi_type = ClassifyDpiType(dpi.return_type, rt);
  } else {
    ir_sub.returns_void = true;
    ir_sub.return_dpi_type = ir::DpiTypeKind::kVoid;
  }

  uint32_t slot = 0;
  for (const lang::SubprogramArg& arg : dpi.args) {
    const lang::ResolvedType art = ResolveAstTypeQuick(arg.type, scope_idx);
    ir::ArgDir ad = ir::ArgDir::kInput;
    if (arg.dir == lang::PortDir::kOutput) {
      ad = ir::ArgDir::kOutput;
    } else if (arg.dir == lang::PortDir::kInout) {
      ad = ir::ArgDir::kInout;
    } else if (arg.dir == lang::PortDir::kRef) {
      ad = ir::ArgDir::kRef;
    }
    ir_sub.args.push_back(ir::SubprogramArgMeta{
        .name = arg.name,
        .dir = ad,
        .local_slot = slot++,
        .width = art.width,
        .is_signed = art.is_signed,
        .four_state = art.four_state,
        .is_real = (art.kind == lang::BaseTypeKind::kReal),
        .is_shortreal = (arg.type.is_shortreal || art.is_shortreal),
        .is_open_array = !arg.unpacked_dims.empty(),
        .dpi_type = ClassifyDpiType(arg.type, art),
    });
  }

  design_.subprograms.push_back(std::move(ir_sub));
  return id;
}

uint32_t Lowerer::RegisterSubprogramStub(std::string full_path, std::optional<size_t> scope_idx,
                                         const lang::SubprogramDecl& sub) {
  const auto id = static_cast<uint32_t>(design_.subprograms.size());
  ir::SimSubprogram ir_sub;
  ir_sub.id = id;
  ir_sub.full_path = std::move(full_path);
  ir_sub.is_task = sub.is_task;
  ir_sub.is_automatic = sub.is_automatic;
  ir_sub.owner_scope = scope_idx.has_value() ? scopes_[*scope_idx].scope_id : ScopeId::Invalid();
  ir_sub.loc = sub.loc;

  if (!sub.is_task && sub.return_type.kind != lang::BaseTypeKind::kVoid) {
    ir_sub.returns_void = false;
    const lang::ResolvedType rt = ResolveAstTypeQuick(sub.return_type, scope_idx);
    const lang::CompactVector<lang::RangeDim> no_ret_dims;
    const auto* ret_udims = EffectiveUnpackedDims(sub.return_type, &no_ret_dims, scope_idx);
    const bool ret_is_unpacked =
        !rt.unpacked_dims.empty() || (ret_udims != nullptr && !ret_udims->empty());
    ir_sub.return_width = ret_is_unpacked ? 64u : rt.width;
    ir_sub.return_signed = !ret_is_unpacked && rt.is_signed;
    ir_sub.return_four_state = !ret_is_unpacked && rt.four_state;
    ir_sub.return_is_real = !ret_is_unpacked && (rt.kind == lang::BaseTypeKind::kReal);
    ir_sub.return_is_shortreal =
        !ret_is_unpacked && (sub.return_type.is_shortreal || rt.is_shortreal);
    ir_sub.return_dpi_type = ClassifyDpiType(sub.return_type, rt);
  } else {
    ir_sub.returns_void = true;
  }

  // Pre-populate argument directions & widths so forward calls in `LowerAllSubprogramBodies`
  // know which arguments are `output`/`inout`/`ref` before the callee's body is lowered!
  for (const lang::SubprogramArg& arg : sub.args) {
    const lang::ResolvedType art = ResolveAstTypeQuick(arg.type, scope_idx);
    ir::ArgDir ad = ir::ArgDir::kInput;
    if (arg.dir == lang::PortDir::kOutput) {
      ad = ir::ArgDir::kOutput;
    } else if (arg.dir == lang::PortDir::kInout) {
      ad = ir::ArgDir::kInout;
    } else if (arg.dir == lang::PortDir::kRef) {
      ad = ir::ArgDir::kRef;
    }
    ir_sub.args.push_back(ir::SubprogramArgMeta{
        .name = arg.name,
        .dir = ad,
        .is_const = arg.is_const,
        .local_slot = 0,
        .width = art.width,
        .is_signed = art.is_signed,
        .four_state = art.four_state,
        .is_real = (arg.type.kind == lang::BaseTypeKind::kReal),
    });
  }

  design_.subprograms.push_back(std::move(ir_sub));
  return id;
}

Status Lowerer::LowerAllSubprogramBodies() {
  for (const PendingSubprogram& ps : pending_subprograms_) {
    bool soft_mixin = false;
    if (ps.owner_class.IsValid() && IsUnspecializedTemplate(ps.owner_class)) {
      const lang::ClassDecl* owner_cls = class_ast_by_id_[ps.owner_class.Index()];
      const bool base_ok = design_.classes[ps.owner_class.Index()].base_class.IsValid();
      if (owner_cls != nullptr && !owner_cls->base_name.empty() && !base_ok) {
        continue;
      }
      soft_mixin = (owner_cls != nullptr && IsMixinTypeParamTemplate(*owner_cls));
    }
    const size_t saved_gi = global_inits_.size();
    ir::SimSubprogram& ir_sub = design_.subprograms[ps.id];
    const std::string eff_pkg =
        !ps.pkg_name.empty()
            ? ps.pkg_name
            : ((ps.owner_class.IsValid() && ps.owner_class.Index() < class_pkg_by_id_.size())
                   ? class_pkg_by_id_[ps.owner_class.Index()]
                   : std::string{});
    AssignSubprogramTimescale(ir_sub, ps.scope_idx, eff_pkg);
    const lang::SubprogramDecl& sub = *ps.decl;
    ir_sub.args.clear();

    LocalFrameBuilder fb;
    fb.slots = &ir_sub.locals;
    fb.subprogram = &sub;
    fb.local_imports.assign(sub.local_imports.begin(), sub.local_imports.end());
    const ScopedClassCtx sub_cls_guard(current_class_, ps.owner_class);
    const ScopedPkgCtx sub_pkg_guard(current_pkg_ctx_, eff_pkg);
    const ScopedGenCtx sub_gen_guard(active_gen_ctx_, active_gen_scope_, ps.gen_ctx.get(),
                                     ps.scope_idx);
    const ScopedValue sub_imp_guard(
        active_local_imports_,
        static_cast<const std::vector<lang::ImportDecl>*>(&fb.local_imports));
    const ScopedValue sub_td_guard(block_typedefs_);
    const ScopedValue sub_ret_guard(current_return_type_, std::optional<lang::ResolvedType>{});
    const ScopedActiveLocalFrame sub_fb_guard(&fb);
    const size_t eval_sidx = ps.scope_idx.value_or(scopes_.size());
    auto total_udims = [&](const lang::DataType& dt,
                           const lang::CompactVector<lang::RangeDim>& vdims,
                           const lang::ResolvedType& rt) -> uint32_t {
      size_t td_n = rt.unpacked_dims.size();
      if (td_n == 0u)
        if (const auto* u = LookupTypedefUnpackedDims(dt, ps.scope_idx))
          td_n = u->size();
      return static_cast<uint32_t>(vdims.size() + td_n);
    };
    auto resolve_local_td = [&](const lang::TypedefDecl& td) -> lang::ResolvedType {
      auto type = ResolveDataTypeFull(td.type, ps.scope_idx);
      for (const lang::RangeDim& ud : td.unpacked_dims)
        if (ud.kind == lang::RangeDim::Kind::kQueue || ud.kind == lang::RangeDim::Kind::kDynamic ||
            ud.kind == lang::RangeDim::Kind::kAssociative)
          type.unpacked_dims.push_back(
              lang::ResolvedUnpackedDim{.kind = ud.kind, .assoc_key_type = ud.assoc_key_type});
      return type;
    };
    for (const lang::TypedefDecl& td : sub.local_typedefs)
      if (!td.name.empty()) {
        auto type = resolve_local_td(td);
        BindLocalEnumLiterals(type, &fb);
        block_typedefs_.insert_or_assign(td.name, std::move(type));
      }

    // Slot 0: implicit function-name return variable (IEEE 1800 §13.4.1).
    if (!ir_sub.returns_void) {
      const lang::ResolvedType ret_rt = ResolveDataTypeFull(sub.return_type, ps.scope_idx);
      current_return_type_ = ret_rt;
      const std::string ret_name = [&]() {
        const size_t pos = sub.name.rfind("::");
        return (pos != std::string::npos) ? sub.name.substr(pos + 2u) : sub.name;
      }();
      const lang::CompactVector<lang::RangeDim> no_ret_dims;
      const auto* ret_udims = EffectiveUnpackedDims(sub.return_type, &no_ret_dims, ps.scope_idx);
      const bool ret_is_unpacked =
          !ret_rt.unpacked_dims.empty() || (ret_udims != nullptr && !ret_udims->empty());
      if (ret_is_unpacked) {
        ir_sub.return_width = 64u;
        ir_sub.return_signed = false;
        ir_sub.return_four_state = false;
        ir_sub.return_is_real = false;
        ir_sub.return_is_shortreal = false;
      } else {
        ir_sub.return_is_shortreal = (sub.return_type.is_shortreal || ret_rt.is_shortreal);
      }
      ir_sub.return_dpi_type = ClassifyDpiType(sub.return_type, ret_rt);
      ir_sub.return_slot = AddTypedLocalSlot(
          fb, ret_name, sub.return_type, no_ret_dims, ret_rt, DefaultInitForType(ret_rt),
          total_udims(sub.return_type, no_ret_dims, ret_rt), ps.scope_idx);
      if (!ret_is_unpacked && ret_rt.kind == lang::BaseTypeKind::kReal) {
        (*fb.slots)[ir_sub.return_slot].is_real = true;
      }
    }

    // Arguments.
    for (size_t ai = 0; ai < sub.args.size(); ++ai) {
      const lang::SubprogramArg& arg = sub.args[ai];
      const lang::ResolvedType art = ResolveDataTypeFull(arg.type, ps.scope_idx);
      Logic4 arg_init = DefaultInitForType(art);
      std::string arg_init_str;
      const lang::Expr* def_expr = arg.default_value.get();
      if (def_expr == nullptr && ps.proto_decl != nullptr && ai < ps.proto_decl->args.size())
        def_expr = ps.proto_decl->args[ai].default_value.get();
      if (def_expr != nullptr) {
        if (art.kind == lang::BaseTypeKind::kString) {
          if (auto sv = EvalStaticString(*def_expr, eval_sidx, &fb); sv.has_value())
            arg_init_str = std::move(*sv);
        } else if (auto sv = EvalStaticString(*def_expr, eval_sidx, &fb); sv.has_value()) {
          // §5.9 / §13.5.3: Integral default from string literal packs MSB-first ASCII bytes.
          arg_init = PackStringLiteralToLogic4(*sv, art.width, art.is_signed);
        } else if (const auto* rl = std::get_if<lang::RealLiteralExpr>(&def_expr->node); rl) {
          arg_init = Logic4::FromU64(64, std::bit_cast<uint64_t>(rl->value), false);
        } else if (auto cv = EvalStaticLogic(*def_expr, eval_sidx, &fb); cv.has_value()) {
          arg_init = cv->Resize(art.width, art.is_signed);
        }
      }
      const uint32_t slot = AddTypedLocalSlot(fb, arg.name, arg.type, arg.unpacked_dims, art,
                                              std::move(arg_init),
                                              total_udims(arg.type, arg.unpacked_dims, art),
                                              ps.scope_idx);
      if (arg.dir == lang::PortDir::kRef && arg.is_const) {
        fb.const_ref_names.insert(arg.name);
      }
      if (arg.dir == lang::PortDir::kRef && !arg.unpacked_dims.empty() &&
          (arg.unpacked_dims[0].kind == lang::RangeDim::Kind::kRange ||
           arg.unpacked_dims[0].kind == lang::RangeDim::Kind::kSize)) {
        (*fb.slots)[slot].hvl_kind = ir::HvlKind::kFixedArrayRef;
        (*fb.slots)[slot].width = 64u;
        (*fb.slots)[slot].hvl_elem_width = art.width;
        (*fb.slots)[slot].hvl_elem_signed = art.is_signed;
      }
      if (!arg_init_str.empty())
        (*fb.slots)[slot].init_str = std::move(arg_init_str);
      const bool is_real_arg = (art.kind == lang::BaseTypeKind::kReal) &&
                               (*fb.slots)[slot].hvl_kind == ir::HvlKind::kNone;
      if (is_real_arg)
        (*fb.slots)[slot].is_real = true;
      ir::ArgDir ad = ir::ArgDir::kInput;
      if (arg.dir == lang::PortDir::kOutput)
        ad = ir::ArgDir::kOutput;
      else if (arg.dir == lang::PortDir::kInout)
        ad = ir::ArgDir::kInout;
      else if (arg.dir == lang::PortDir::kRef)
        ad = ir::ArgDir::kRef;
      ir_sub.args.push_back(ir::SubprogramArgMeta{
          .name = arg.name,
          .dir = ad,
          .is_const = arg.is_const,
          .local_slot = slot,
          .width = art.width,
          .is_signed = art.is_signed,
          .four_state = art.four_state,
          .is_real = is_real_arg,
          .is_shortreal = is_real_arg && (arg.type.is_shortreal || art.is_shortreal),
          .is_open_array = !arg.unpacked_dims.empty(),
          .dpi_type = ClassifyDpiType(arg.type, art),
      });
    }

    // Local variable declarations (distinguishing `localparam`, `static`, and automatic vars).
    // IEEE 1800-2023 §6.21 & §8.6: Class methods always have automatic local lifetime by default.
    const bool method_is_automatic = sub.is_automatic || ps.owner_class.IsValid();
    for (const lang::VarDecl& lv : sub.local_vars) {
      if (lv.is_localparam && lv.init != nullptr) {
        const lang::ResolvedType lrt = ResolveDataTypeFull(lv.type, ps.scope_idx);
        if (TryBindLocalParam(lv, lrt, fb, eval_sidx)) {
          for (const lang::TypedefDecl& td : sub.local_typedefs) {
            if (!td.name.empty()) {
              auto td_rt = resolve_local_td(td);
              BindLocalEnumLiterals(td_rt, &fb);
              block_typedefs_.insert_or_assign(td.name, std::move(td_rt));
            }
          }
          continue;
        }
      }
      const lang::ResolvedType lrt = ResolveAstTypeQuick(lv.type, ps.scope_idx);
      if (lv.type.kind == lang::BaseTypeKind::kEnum) {
        BindLocalEnumLiterals(lrt, &fb);
      }
      const bool has_const_init =
          (lv.init != nullptr) && EvalStaticLogic(*lv.init, eval_sidx, &fb).has_value();
      const bool is_static_task_scalar =
          !method_is_automatic && !lv.is_automatic && sub.is_task && lv.init == nullptr &&
          lv.unpacked_dims.empty() && ClassifyHvlKind(lrt, {}, ps.scope_idx) == ir::HvlKind::kNone;
      if (lv.is_static || (!method_is_automatic && !lv.is_automatic && has_const_init) ||
          is_static_task_scalar) {
        // Persistent static variable backed by a hidden `SimSignal` in `StateBuffer`!
        const SignalId ssid = RegisterStaticLocalSignal(
            lv, lrt, sub.name + "." + lv.name, ir_sub.full_path + "." + lv.name, ps.scope_idx);
        if (ps.owner_class.IsValid() && ps.owner_class.Index() < design_.classes.size()) {
          design_.classes[ps.owner_class.Index()].static_fields.emplace(sub.name + "." + lv.name,
                                                                        ssid);
        }
        // IEEE 1800-2023 §6.21: Static local variables with non-constant initializers
        // execute once before any `initial` block. Snapshot prior static locals before inserting
        // `lv.name` so `static int a = f(); static int b = a + 1;` resolves cleanly.
        if (lv.init != nullptr) {
          const ir::SimSignal& ssig = design_.signals[ssid.Index()];
          const bool folded_const =
              (ssig.hvl_kind == ir::HvlKind::kNone) &&
              ((lrt.kind == lang::BaseTypeKind::kReal &&
                std::holds_alternative<lang::RealLiteralExpr>(lv.init->node)) ||
               (lrt.kind != lang::BaseTypeKind::kReal && has_const_init));
          if (!folded_const && !IsUnspecializedTemplate(ps.owner_class)) {
            global_inits_.push_back({.decl = &lv,
                                     .signal = ssid,
                                     .pkg_name = eff_pkg,
                                     .owner_class = ps.owner_class,
                                     .scope_idx = ps.scope_idx,
                                     .gen_ctx = ps.gen_ctx,
                                     .local_static_signals = fb.static_signals,
                                     .local_static_types = fb.static_types,
                                     .local_val_params = fb.local_val_params});
          }
        }
        fb.EraseLocalParam(lv.name);
        fb.slot_by_name.erase(lv.name);
        fb.type_by_name.erase(lv.name);
        fb.static_arrays.erase(lv.name);
        fb.static_signals.insert_or_assign(lv.name, ssid);
        fb.static_types.insert_or_assign(lv.name, lrt);
        fb.static_sig_unpacked_dims[ssid.raw] = total_udims(lv.type, lv.unpacked_dims, lrt);
      } else {
        const uint32_t slot = AddBlockLocalSlot(
            fb, lv, lrt, total_udims(lv.type, lv.unpacked_dims, lrt), ps.scope_idx);
        const ir::LocalSlotMeta& lmeta = (*fb.slots)[slot];
        if (lv.init != nullptr) {
          ir::IrLvalue init_lhs{
              .target = ir::LocalLval{.slot = slot,
                                      .width = lmeta.width,
                                      .is_signed = lmeta.is_signed,
                                      .four_state = lmeta.four_state,
                                      .slice = std::nullopt},
              .width = lmeta.width,
              .is_signed = lmeta.is_signed,
              .four_state = lmeta.four_state,
              .is_real = lmeta.is_real,
              .hvl_kind = lmeta.hvl_kind,
              .class_id = lmeta.class_id,
              .enum_id = lmeta.enum_id,
          };
          Result<ir::IrExprPtr> init_res;
          if (const auto* ne = std::get_if<lang::NewExpr>(&lv.init->node)) {
            init_res = LowerNewExpr(*ne, init_lhs, *lv.init, ps.scope_idx, &fb, eff_pkg, lv.loc);
          } else if (IsCollectionLiteral(*lv.init, init_lhs.hvl_kind)) {
            init_res =
                LowerCollectionLiteral(*lv.init, init_lhs, ps.scope_idx, &fb, eff_pkg, lv.loc);
          } else {
            init_res = LowerExpr(*lv.init, ps.scope_idx, &fb, &lrt, eff_pkg);
            if (init_res.has_value() && init_lhs.hvl_kind == ir::HvlKind::kQueue &&
                *init_res != nullptr) {
              if (auto* clit = ir::GetBoxedIf<ir::CollectionLitIrExpr>((*init_res)->node);
                  clit != nullptr) {
                clit->kind = ir::HvlKind::kQueue;
              }
            }
          }
          if (!init_res.has_value()) {
            if (!Recovering())
              return std::unexpected(std::move(init_res).error());
            RecordLowerError(init_res.error());
            continue;
          }
          ir_sub.body.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
              .node = ir::AssignIrStmt{.non_blocking = false,
                                       .lhs = std::move(init_lhs),
                                       .rhs = std::move(*init_res)},
              .loc = lv.loc,
          }));
        }
      }
    }

    const bool is_class_ctor =
        ps.owner_class.IsValid() && (sub.name == "new" || sub.name.ends_with("::new"));
    if (is_class_ctor) {
      auto cr = LowerConstructorBody(ps, fb, ir_sub);
      if (const auto* cr_err = cr.has_value() ? nullptr : &cr.error(); cr_err != nullptr) {
        if (soft_mixin) {
          ir_sub.body.clear();
          global_inits_.resize(saved_gi);
          continue;
        }
        return std::unexpected(*cr_err);
      }
    } else {
      for (const lang::StmtPtr& st : sub.body) {
        const ScopedClassCtx cls_guard(current_class_, ps.owner_class);
        auto st_res = LowerStmt(*st, ps.scope_idx, &fb, eff_pkg);
        if (!st_res.has_value()) {
          if (soft_mixin) {
            ir_sub.body.clear();
            global_inits_.resize(saved_gi);
            break;
          }
          if (!Recovering())
            return std::unexpected(std::move(st_res).error());
          RecordLowerError(st_res.error());
          continue;
        }
        ir_sub.body.push_back(std::move(*st_res));
      }
    }
  }
  SVPP_RETURN_IF_ERROR(LowerSynthesizedConstructors());
  return OkStatus();
}

}  // namespace svpp::frontend::detail
