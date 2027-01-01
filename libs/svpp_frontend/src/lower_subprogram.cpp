/**
 * @file lower_subprogram.cpp
 * @brief Pass 2–3 subprogram signature registration, DPI-C import stubs, and body lowering.
 */
#include <fmt/format.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <limits>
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
    if (sub == nullptr || sub->name.find("::") == std::string::npos) return;
    OutOfBlockDef def{.decl = sub, .scope_idx = sidx, .pkg_name = pname};
    if (!pname.empty()) pkg_extern_defs[pname].insert_or_assign(sub->name, def);
    else if (!sidx.has_value()) pkg_extern_defs["$unit"].insert_or_assign(sub->name, def);
    extern_defs.try_emplace(sub->name, std::move(def));
  };
  for (const auto& [uname, usub] : elab_.unit_subprograms) {
    (void)uname;
    index_out_of_block(usub, std::nullopt, {});
  }
  for (const auto& [pname, pdecl] : elab_.packages)
    for (const lang::ModuleItem& item : pdecl->items)
      if (const auto* sub = std::get_if<lang::SubprogramDecl>(&item.node); sub != nullptr)
        index_out_of_block(sub, std::nullopt, pname);
  for (size_t sidx = 0; sidx < scopes_.size(); ++sidx)
    for (const lang::SubprogramDecl* sub : scopes_[sidx].elab->Subprograms())
      index_out_of_block(sub, sidx, {});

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
        if (m.is_static) own_static_acc[ci].insert_or_assign(m.name, macc);
      }
      const lang::SubprogramDecl* impl_decl = &m;
      std::optional<size_t> impl_scope = std::nullopt;
      if (ci < class_owner_inst_by_id_.size() && class_owner_inst_by_id_[ci] != nullptr)
        if (const auto sit = scope_by_elab_.find(class_owner_inst_by_id_[ci]);
            sit != scope_by_elab_.end())
          impl_scope = sit->second;
      std::string impl_pkg = (ci < class_pkg_by_id_.size()) ? class_pkg_by_id_[ci] : std::string{};
      auto make_ps = [&](uint32_t sid, const lang::SubprogramDecl* d,
                         const lang::SubprogramDecl* proto = nullptr) {
        return PendingSubprogram{.id = sid, .scope_idx = impl_scope, .pkg_name = impl_pkg,
                                 .owner_class = cdef.id, .decl = d, .proto_decl = proto};
      };
      if (m.is_pure || (cast->is_interface_class && m.body.empty())) {
        const uint32_t stub_id = RegisterSubprogramStub(cdef.name + "::" + m.name, impl_scope, m);
        pure_subprogram_meta_.insert_or_assign(stub_id, make_ps(stub_id, &m));
        if (m.name != "new") own_vtable[ci].insert_or_assign(m.name, stub_id);
        continue;
      }
      if (m.is_extern) {
        const std::string oob_key = cast->name + "::" + m.name;
        const lang::SubprogramDecl* matched_oob = nullptr;
        if (impl_scope.has_value())
          for (const lang::SubprogramDecl* sub : scopes_[*impl_scope].elab->Subprograms())
            if (sub != nullptr && sub->name == oob_key) { matched_oob = sub; break; }
        if (matched_oob != nullptr) {
          impl_decl = matched_oob;
        } else {
          const OutOfBlockDef* matched_pkg_oob = nullptr;
          const std::string pkg_key = impl_pkg.empty() ? std::string("$unit") : impl_pkg;
          if (const auto pit = pkg_extern_defs.find(pkg_key); pit != pkg_extern_defs.end())
            if (const auto oit = pit->second.find(oob_key); oit != pit->second.end())
              matched_pkg_oob = &oit->second;
          if (matched_pkg_oob == nullptr)
            if (const auto oit = extern_defs.find(oob_key);
                oit != extern_defs.end() && oit->second.pkg_name == impl_pkg)
              matched_pkg_oob = &oit->second;
          if (matched_pkg_oob == nullptr) continue;
          impl_decl = matched_pkg_oob->decl;
          impl_scope = matched_pkg_oob->scope_idx;
          if (!matched_pkg_oob->pkg_name.empty()) impl_pkg = matched_pkg_oob->pkg_name;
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
    if (cdef.is_interface_class) {
      std::unordered_set<size_t> seen_ifaces{ci};
      std::vector<size_t> iface_q;
      for (size_t anc : chain)
        for (const ClassId iid : design_.classes[anc].implemented_interfaces)
          if (iid.IsValid() && iid.Index() < design_.classes.size())
            iface_q.push_back(iid.Index());
      while (!iface_q.empty()) {
        const size_t ii = iface_q.back();
        iface_q.pop_back();
        if (!seen_ifaces.insert(ii).second)
          continue;
        for (const auto& [mname, mid] : own_vtable[ii])
          cdef.vtable.try_emplace(mname, mid);
        for (const auto& [mname, macc] : own_method_acc[ii])
          cdef.method_access.try_emplace(mname, macc);
        if (design_.classes[ii].base_class.IsValid())
          iface_q.push_back(design_.classes[ii].base_class.Index());
        for (const ClassId sub_iid : design_.classes[ii].implemented_interfaces)
          if (sub_iid.IsValid() && sub_iid.Index() < design_.classes.size())
            iface_q.push_back(sub_iid.Index());
      }
    }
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

  // 1. Package subprograms and package DPI-C imports (skipping out-of-block `Class::method`
  // already bound above) in each package's `ScopedPkgCtx` before `$unit` and module wildcard
  // `import pkg::*;` propagation.
  for (const auto& [pname, pdecl] : elab_.packages) {
    const ScopedPkgCtx pkg_guard(current_pkg_ctx_, pname);
    for (const lang::ModuleItem& item : pdecl->items) {
      if (const auto* sub = std::get_if<lang::SubprogramDecl>(&item.node);
          sub != nullptr && sub->name.find("::") == std::string::npos) {
        const uint32_t id = RegisterSubprogramStub(pname + "::" + sub->name, std::nullopt, *sub);
        pkg_subprograms_[pname].emplace(sub->name, id);
        pending_subprograms_.push_back(
            PendingSubprogram{.id = id, .scope_idx = std::nullopt, .pkg_name = pname, .decl = sub});
      } else if (const auto* dpi = std::get_if<lang::DpiImportDecl>(&item.node);
                 dpi != nullptr && !dpi->is_export) {
        pkg_subprograms_[pname].insert_or_assign(
            dpi->sv_name, RegisterDpiImportStub(pname + "::" + dpi->sv_name, std::nullopt, *dpi));
      }
    }
  }
  for (const lang::ImportDecl& imp : elab_.unit_imports)
    if (const auto pit = pkg_subprograms_.find(imp.package_name); pit != pkg_subprograms_.end()) {
      if (imp.symbol_name == "*")
        for (const auto& [fn, id] : pit->second) unit_subprograms_.insert_or_assign(fn, id);
      else if (const auto fit = pit->second.find(imp.symbol_name); fit != pit->second.end())
        unit_subprograms_.insert_or_assign(fit->first, fit->second);
    }
  for (const auto& [uname, usub] : elab_.unit_subprograms) {
    if (usub == nullptr || uname.find("::") != std::string::npos) continue;
    const uint32_t id = RegisterSubprogramStub("$unit::" + uname, std::nullopt, *usub);
    unit_subprograms_.insert_or_assign(uname, id);
    pending_subprograms_.push_back(
        PendingSubprogram{.id = id, .scope_idx = std::nullopt, .pkg_name = {}, .decl = usub});
  }

  // 2. Instance subprograms & package imports into each scope.
  for (size_t sidx = 0; sidx < scopes_.size(); ++sidx) {
    ScopeContext& ctx = scopes_[sidx];
    for (const lang::ModuleItem& item : ctx.elab->decl->items)
      if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node); imp != nullptr)
        if (const auto pit = pkg_subprograms_.find(imp->package_name);
            pit != pkg_subprograms_.end()) {
          if (imp->symbol_name == "*")
            for (const auto& [fn, id] : pit->second) ctx.subprograms.insert_or_assign(fn, id);
          else if (const auto fit = pit->second.find(imp->symbol_name); fit != pit->second.end())
            ctx.subprograms.insert_or_assign(fit->first, fit->second);
        }
    const auto& sub_list = ctx.elab->Subprograms();
    const auto& sub_gctxs = ctx.elab->SubprogramGenCtxs();
    for (size_t si = 0; si < sub_list.size(); ++si) {
      const lang::SubprogramDecl* sub = sub_list[si];
      if (sub->name.find("::") != std::string::npos) continue;
      const auto gctx = (si < sub_gctxs.size()) ? sub_gctxs[si]
                                                : std::shared_ptr<const lang::GenerateContext>{};
      const bool has_pfx = gctx != nullptr && !gctx->prefix.empty();
      const std::string pfx_name = has_pfx ? (gctx->prefix + "." + sub->name) : sub->name;
      const ScopedGenCtx stub_gen_guard(active_gen_ctx_, active_gen_scope_, gctx.get(), sidx);
      const uint32_t id = RegisterSubprogramStub(ctx.elab->full_path + "." + pfx_name, sidx, *sub);
      const std::string& reg_name = has_pfx ? pfx_name : sub->name;
      ctx.subprograms.insert_or_assign(reg_name, id);
      design_.scopes[ctx.scope_id.Index()].subprograms.insert_or_assign(reg_name, id);
      pending_subprograms_.push_back(PendingSubprogram{
          .id = id, .scope_idx = sidx, .pkg_name = {}, .decl = sub, .gen_ctx = gctx});
    }
    for (const lang::DpiImportDecl* dpi : ctx.elab->DpiDecls())
      if (!dpi->is_export)
        ctx.subprograms.insert_or_assign(
            dpi->sv_name, RegisterDpiImportStub(ctx.elab->full_path + "." + dpi->sv_name, sidx, *dpi));
  }

  // 3. `$unit` DPI-C imports.
  for (const auto& [sv_name, dpi] : elab_.unit_dpi_decls)
    if (dpi != nullptr && !dpi->is_export)
      unit_subprograms_.insert_or_assign(sv_name, RegisterDpiImportStub(sv_name, std::nullopt, *dpi));

  // 4. Resolve `export "DPI-C"` declarations to their lowered SV subprogram IDs.
  for (ScopeContext& ctx : scopes_)
    for (const lang::DpiImportDecl* dpi : ctx.elab->DpiDecls())
      if (dpi->is_export)
        if (const auto fit = ctx.subprograms.find(dpi->sv_name); fit != ctx.subprograms.end())
          design_.dpi_exports.push_back(ir::SimDpiExport{
              .c_name = dpi->c_name.empty() ? dpi->sv_name : dpi->c_name,
              .sv_name = dpi->sv_name,
              .subprogram_id = fit->second,
              .scope = ctx.scope_id});
  for (const auto& [sv_name, dpi] : elab_.unit_dpi_decls)
    if (dpi != nullptr && dpi->is_export)
      if (const auto fit = unit_subprograms_.find(sv_name); fit != unit_subprograms_.end())
        design_.dpi_exports.push_back(ir::SimDpiExport{
            .c_name = dpi->c_name.empty() ? dpi->sv_name : dpi->c_name,
            .sv_name = dpi->sv_name,
            .subprogram_id = fit->second,
            .scope = ScopeId::Invalid()});
  for (uint32_t sid = 0; sid < design_.subprograms.size(); ++sid)
    if (const auto pit = pure_subprogram_meta_.find(sid); pit != pure_subprogram_meta_.end())
      LowerPureSubprogramStubSignature(pit->second);
  return OkStatus();
}

namespace {

ir::ArgDir PortDirToArgDir(lang::PortDir d) noexcept {
  if (d == lang::PortDir::kOutput) return ir::ArgDir::kOutput;
  if (d == lang::PortDir::kInout) return ir::ArgDir::kInout;
  if (d == lang::PortDir::kRef) return ir::ArgDir::kRef;
  return ir::ArgDir::kInput;
}

ir::DpiStructFieldLayout BuildDpiStructFieldLayout(const lang::ResolvedStructField& sf) {
  ir::DpiStructFieldLayout out;
  out.name = sf.name;
  out.sv_lsb_offset = sf.lsb_offset;
  out.is_signed = sf.is_signed;
  out.four_state = sf.four_state;
  const uint32_t ew = (!sf.unpacked_dims.empty() && sf.packed_elem_width > 0u) ? sf.packed_elem_width
                                                                               : sf.width;
  out.width = ew;
  for (const lang::ResolvedUnpackedDim& d : sf.unpacked_dims) {
    if ((d.kind == lang::RangeDim::Kind::kRange || d.kind == lang::RangeDim::Kind::kSize) &&
        d.count > 0u) {
      out.unpacked_dims.push_back(ir::ArrayDimInfo{.left = d.left, .right = d.right, .count = d.count});
    }
  }
  if (!sf.sub_fields.empty() && !sf.is_packed && !sf.is_union) {
    out.dpi_type = ir::DpiTypeKind::kUnpackedStruct;
    out.fields.reserve(sf.sub_fields.size());
    for (const auto& sub : sf.sub_fields) out.fields.push_back(BuildDpiStructFieldLayout(sub));
    return out;
  }
  if (!sf.sub_fields.empty()) {
    out.dpi_type = sf.four_state ? ir::DpiTypeKind::kLogicVec : ir::DpiTypeKind::kBitVec;
    return out;
  }
  if (sf.is_string) out.dpi_type = ir::DpiTypeKind::kString;
  else if (sf.is_real) out.dpi_type = sf.is_shortreal ? ir::DpiTypeKind::kShortReal : ir::DpiTypeKind::kReal;
  else if (sf.four_state)
    out.dpi_type = (sf.packed_dims.empty() && ew == 1u) ? ir::DpiTypeKind::kLogicScalar
                                                        : ir::DpiTypeKind::kLogicVec;
  else if (!sf.packed_dims.empty()) out.dpi_type = ir::DpiTypeKind::kBitVec;
  else if (ew == 1u) out.dpi_type = ir::DpiTypeKind::kBitScalar;
  else if (ew == 8u) out.dpi_type = ir::DpiTypeKind::kInt8;
  else if (ew == 16u) out.dpi_type = ir::DpiTypeKind::kInt16;
  else if (ew == 32u) out.dpi_type = sf.is_signed ? ir::DpiTypeKind::kInt32 : ir::DpiTypeKind::kUint32;
  else if (ew == 64u) out.dpi_type = sf.is_signed ? ir::DpiTypeKind::kInt64 : ir::DpiTypeKind::kChandle;
  else out.dpi_type = ir::DpiTypeKind::kBitVec;
  return out;
}

ir::DpiTypeKind ClassifyDpiTypeImpl(const lang::DataType& dt, const lang::ResolvedType& rt) {
  if (!rt.is_packed && !rt.is_union && !rt.struct_fields.empty()) {
    return ir::DpiTypeKind::kUnpackedStruct;
  }
  const lang::BaseTypeKind eff = (dt.kind == lang::BaseTypeKind::kNamed) ? rt.kind : dt.kind;
  switch (eff) {
    case lang::BaseTypeKind::kVoid: return ir::DpiTypeKind::kVoid;
    case lang::BaseTypeKind::kString: return ir::DpiTypeKind::kString;
    case lang::BaseTypeKind::kChandle: return ir::DpiTypeKind::kChandle;
    case lang::BaseTypeKind::kLongint: return ir::DpiTypeKind::kInt64;
    case lang::BaseTypeKind::kReal:
      return (dt.is_shortreal || rt.is_shortreal) ? ir::DpiTypeKind::kShortReal
                                                  : ir::DpiTypeKind::kReal;
    case lang::BaseTypeKind::kByte: return ir::DpiTypeKind::kInt8;
    case lang::BaseTypeKind::kShortint: return ir::DpiTypeKind::kInt16;
    case lang::BaseTypeKind::kInt:
      return (dt.explicit_unsigned || !rt.is_signed) ? ir::DpiTypeKind::kUint32
                                                     : ir::DpiTypeKind::kInt32;
    case lang::BaseTypeKind::kBit:
      return (dt.packed_dims.empty() && rt.packed_dims.empty() && rt.width == 1u)
                 ? ir::DpiTypeKind::kBitScalar
                 : ir::DpiTypeKind::kBitVec;
    case lang::BaseTypeKind::kLogic:
      return (dt.packed_dims.empty() && rt.packed_dims.empty() && rt.width == 1u)
                 ? ir::DpiTypeKind::kLogicScalar
                 : ir::DpiTypeKind::kLogicVec;
    case lang::BaseTypeKind::kInteger:
    case lang::BaseTypeKind::kTime: return ir::DpiTypeKind::kLogicVec;
    case lang::BaseTypeKind::kStructPacked:
      return rt.four_state ? ir::DpiTypeKind::kLogicVec : ir::DpiTypeKind::kBitVec;
    default:
      if (rt.four_state) return ir::DpiTypeKind::kLogicVec;
      if (!rt.struct_fields.empty() || !dt.packed_dims.empty() || !rt.packed_dims.empty() ||
          rt.width > 32u)
        return ir::DpiTypeKind::kBitVec;
      return rt.is_signed ? ir::DpiTypeKind::kInt32 : ir::DpiTypeKind::kUint32;
  }
}

}  // namespace

void PopulateDpiArgMeta(const lang::SubprogramArg& arg, lang::ResolvedType& art,
                        const lang::CompactVector<lang::RangeDim>* td_udims,
                        const std::function<Result<int64_t>(const lang::Expr&)>& eval_i64,
                        ir::SubprogramArgMeta& out) {
  NormalizeUnpackedStructLayout(art);
  out.dpi_type = ClassifyDpiTypeImpl(arg.type, art);
  out.dpi_struct_fields.clear();
  if (out.dpi_type == ir::DpiTypeKind::kUnpackedStruct) {
    out.dpi_struct_fields.reserve(art.struct_fields.size());
    for (const auto& sf : art.struct_fields)
      out.dpi_struct_fields.push_back(BuildDpiStructFieldLayout(sf));
  }
  out.dpi_fixed_dims.clear();
  out.is_open_array = false;
  bool has_non_dpi_unpacked = false, invalid_fixed_dim = false;
  constexpr int64_t kI32Min = std::numeric_limits<int32_t>::min();
  constexpr int64_t kI32Max = std::numeric_limits<int32_t>::max();
  auto push_range_dims = [&](const lang::CompactVector<lang::RangeDim>& rds) {
    for (const lang::RangeDim& ud : rds) {
      if (ud.kind == lang::RangeDim::Kind::kDynamic) {
        out.is_open_array = true;
      } else if (ud.kind == lang::RangeDim::Kind::kQueue ||
                 ud.kind == lang::RangeDim::Kind::kAssociative) {
        has_non_dpi_unpacked = true;
      } else if (ud.kind == lang::RangeDim::Kind::kSize && ud.msb != nullptr) {
        if (const auto n = eval_i64(*ud.msb); n.has_value() && *n > 0 && *n <= kI32Max) {
          const auto cnt = static_cast<uint32_t>(*n);
          out.dpi_fixed_dims.push_back(
              ir::ArrayDimInfo{.left = 0, .right = static_cast<int32_t>(cnt - 1u), .count = cnt});
        } else {
          invalid_fixed_dim = true;
        }
      } else if (ud.kind == lang::RangeDim::Kind::kRange && ud.msb != nullptr &&
                 ud.lsb != nullptr) {
        const auto hi = eval_i64(*ud.msb), lo = eval_i64(*ud.lsb);
        if (hi.has_value() && lo.has_value() && *hi >= kI32Min && *hi <= kI32Max &&
            *lo >= kI32Min && *lo <= kI32Max) {
          const uint64_t diff = (*hi >= *lo) ? (static_cast<uint64_t>(*hi) - static_cast<uint64_t>(*lo))
                                             : (static_cast<uint64_t>(*lo) - static_cast<uint64_t>(*hi));
          if (diff < static_cast<uint64_t>(kI32Max))
            out.dpi_fixed_dims.push_back(ir::ArrayDimInfo{
                .left = static_cast<int32_t>(*hi), .right = static_cast<int32_t>(*lo),
                .count = static_cast<uint32_t>(diff + 1u)});
          else invalid_fixed_dim = true;
        } else invalid_fixed_dim = true;
      } else {
        invalid_fixed_dim = true;
      }
    }
  };
  push_range_dims(arg.unpacked_dims);
  if (!art.unpacked_dims.empty()) {
    for (const lang::ResolvedUnpackedDim& rd : art.unpacked_dims) {
      if (rd.kind == lang::RangeDim::Kind::kDynamic) out.is_open_array = true;
      else if (rd.kind == lang::RangeDim::Kind::kQueue ||
               rd.kind == lang::RangeDim::Kind::kAssociative) has_non_dpi_unpacked = true;
      else if ((rd.kind == lang::RangeDim::Kind::kRange || rd.kind == lang::RangeDim::Kind::kSize) &&
               rd.count > 0u && rd.count <= static_cast<uint32_t>(kI32Max)) {
        const uint64_t diff =
            (rd.left >= rd.right)
                ? static_cast<uint64_t>(static_cast<int64_t>(rd.left) - rd.right)
                : static_cast<uint64_t>(static_cast<int64_t>(rd.right) - rd.left);
        if (diff + 1u == static_cast<uint64_t>(rd.count))
          out.dpi_fixed_dims.push_back(
              ir::ArrayDimInfo{.left = rd.left, .right = rd.right, .count = rd.count});
        else invalid_fixed_dim = true;
      } else invalid_fixed_dim = true;
    }
  } else if (td_udims != nullptr && !td_udims->empty()) {
    push_range_dims(*td_udims);
  }
  if (has_non_dpi_unpacked) {
    out.is_open_array = false, out.dpi_fixed_dims.clear();
  } else if (out.is_open_array || invalid_fixed_dim) {
    out.dpi_fixed_dims.clear();
  } else if (!out.dpi_fixed_dims.empty()) {
    uint64_t prod = 1u;
    for (const auto& d : out.dpi_fixed_dims) {
      if (d.count == 0u || prod > static_cast<uint64_t>(kI32Max) / d.count) {
        out.dpi_fixed_dims.clear();
        break;
      }
      prod *= d.count;
    }
  }
}

ir::DpiTypeKind Lowerer::ClassifyDpiType(const lang::DataType& dt, const lang::ResolvedType& rt) {
  return ClassifyDpiTypeImpl(dt, rt);
}

uint32_t Lowerer::RegisterDpiImportStub(std::string full_path, std::optional<size_t> scope_idx,
                                        const lang::DpiImportDecl& dpi) {
  const auto id = static_cast<uint32_t>(design_.subprograms.size());
  ir::SimSubprogram ir_sub;
  ir_sub.id = id, ir_sub.full_path = std::move(full_path);
  ir_sub.is_task = dpi.is_task, ir_sub.is_automatic = true, ir_sub.is_dpi_import = true;
  ir_sub.dpi_is_context = dpi.is_context;
  ir_sub.dpi_c_name = dpi.c_name.empty() ? dpi.sv_name : dpi.c_name;
  ir_sub.dpi_scope = scope_idx.has_value() ? scopes_[*scope_idx].scope_id : ScopeId::Invalid();
  ir_sub.owner_scope = ir_sub.dpi_scope, ir_sub.loc = dpi.loc;

  if (!dpi.is_task && dpi.return_type.kind != lang::BaseTypeKind::kVoid) {
    ir_sub.returns_void = false;
    const lang::ResolvedType rt = ResolveAstTypeQuick(dpi.return_type, scope_idx);
    ir_sub.return_width = rt.width, ir_sub.return_signed = rt.is_signed;
    ir_sub.return_four_state = rt.four_state;
    ir_sub.return_is_real = (rt.kind == lang::BaseTypeKind::kReal);
    ir_sub.return_is_shortreal = (dpi.return_type.is_shortreal || rt.is_shortreal);
    ir_sub.return_dpi_type = ClassifyDpiType(dpi.return_type, rt);
  } else {
    ir_sub.returns_void = true, ir_sub.return_dpi_type = ir::DpiTypeKind::kVoid;
  }

  const size_t eval_sidx = scope_idx.value_or(scopes_.size());
  auto eval_dim = [&](const lang::Expr& e) { return EvalStaticI64(e, eval_sidx); };
  uint32_t slot = 0;
  for (const lang::SubprogramArg& arg : dpi.args) {
    lang::ResolvedType art = ResolveAstTypeQuick(arg.type, scope_idx);
    NormalizeUnpackedStructLayout(art);
    ir::SubprogramArgMeta meta{.name = arg.name, .dir = PortDirToArgDir(arg.dir),
                               .local_slot = slot++, .width = art.width, .is_signed = art.is_signed,
                               .four_state = art.four_state, .is_real = (art.kind == lang::BaseTypeKind::kReal),
                               .is_shortreal = (arg.type.is_shortreal || art.is_shortreal)};
    PopulateDpiArgMeta(arg, art, LookupTypedefUnpackedDims(arg.type, scope_idx), eval_dim, meta);
    ir_sub.args.push_back(std::move(meta));
  }
  design_.subprograms.push_back(std::move(ir_sub));
  return id;
}

uint32_t Lowerer::RegisterSubprogramStub(std::string full_path, std::optional<size_t> scope_idx,
                                         const lang::SubprogramDecl& sub) {
  const auto id = static_cast<uint32_t>(design_.subprograms.size());
  ir::SimSubprogram ir_sub;
  ir_sub.id = id, ir_sub.full_path = std::move(full_path);
  ir_sub.is_task = sub.is_task, ir_sub.is_automatic = sub.is_automatic;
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
    ir_sub.return_is_shortreal = !ret_is_unpacked && (sub.return_type.is_shortreal || rt.is_shortreal);
    ir_sub.return_dpi_type = ClassifyDpiType(sub.return_type, rt);
  } else {
    ir_sub.returns_void = true;
  }

  for (const lang::SubprogramArg& arg : sub.args) {
    const lang::ResolvedType art = ResolveAstTypeQuick(arg.type, scope_idx);
    ir_sub.args.push_back(ir::SubprogramArgMeta{
        .name = arg.name, .dir = PortDirToArgDir(arg.dir), .is_const = arg.is_const,
        .local_slot = 0, .width = art.width, .is_signed = art.is_signed,
        .four_state = art.four_state, .is_real = (arg.type.kind == lang::BaseTypeKind::kReal)});
  }
  design_.subprograms.push_back(std::move(ir_sub));
  return id;
}

const ir::SimClassDef* Lowerer::ResolveSubprogramReturnClassDef(uint32_t sub_id) const {
  if (sub_id >= design_.subprograms.size()) return nullptr;
  const ir::SimSubprogram& sub = design_.subprograms[sub_id];
  if (!sub.returns_void && sub.return_slot < sub.locals.size()) {
    const ir::LocalSlotMeta& rm = sub.locals[sub.return_slot];
    if (rm.hvl_kind == ir::HvlKind::kClassObject && rm.class_id.IsValid() &&
        rm.class_id.Index() < design_.classes.size())
      return &design_.classes[rm.class_id.Index()];
  }
  const PendingSubprogram* ps = FindSubprogramMeta(sub_id);
  if (ps == nullptr || ps->decl == nullptr || ps->decl->is_task ||
      ps->decl->return_type.kind != lang::BaseTypeKind::kNamed) return nullptr;
  const lang::DataType& rt = ps->decl->return_type;
  std::string tname = rt.type_name;
  if (ps->owner_class.IsValid() && ps->owner_class.Index() < class_param_envs_.size() &&
      rt.package_name.empty()) {
    const auto& tps = class_param_envs_[ps->owner_class.Index()].type_params;
    if (const auto tit = tps.find(tname);
        tit != tps.end() && tit->second.kind == lang::BaseTypeKind::kNamed) tname = tit->second.type_name;
  }
  if (const auto cid = LookupClassByName(tname, ps->scope_idx, rt.package_name);
      cid.has_value() && cid->Index() < design_.classes.size()) return &design_.classes[cid->Index()];
  if (rt.package_name.empty() && !ps->pkg_name.empty())
    if (const auto cid = LookupClassByName(tname, ps->scope_idx, ps->pkg_name);
        cid.has_value() && cid->Index() < design_.classes.size()) return &design_.classes[cid->Index()];
  return nullptr;
}

void Lowerer::LowerPureSubprogramStubSignature(const PendingSubprogram& ps) {
  if (ps.id >= design_.subprograms.size() || ps.decl == nullptr) return;
  if (ps.owner_class.IsValid() && IsUnspecializedTemplate(ps.owner_class)) {
    const lang::ClassDecl* owner_cls = class_ast_by_id_[ps.owner_class.Index()];
    if (owner_cls != nullptr && !owner_cls->base_name.empty() &&
        !design_.classes[ps.owner_class.Index()].base_class.IsValid())
      return;
  }
  ir::SimSubprogram& ir_sub = design_.subprograms[ps.id];
  const std::string eff_pkg =
      !ps.pkg_name.empty()
          ? ps.pkg_name
          : ((ps.owner_class.IsValid() && ps.owner_class.Index() < class_pkg_by_id_.size())
                 ? class_pkg_by_id_[ps.owner_class.Index()]
                 : std::string{});
  LocalFrameBuilder fb;
  fb.slots = &ir_sub.locals, fb.subprogram = ps.decl;
  fb.local_imports.assign(ps.decl->local_imports.begin(), ps.decl->local_imports.end());
  const ScopedClassCtx cls_guard(current_class_, ps.owner_class);
  const ScopedPkgCtx pkg_guard(current_pkg_ctx_, eff_pkg);
  const ScopedGenCtx gen_guard(active_gen_ctx_, active_gen_scope_, ps.gen_ctx.get(), ps.scope_idx);
  const ScopedValue imp_guard(active_local_imports_,
                              static_cast<const std::vector<lang::ImportDecl>*>(&fb.local_imports));
  const ScopedValue td_guard(block_typedefs_);
  const ScopedValue ret_guard(current_return_type_, std::optional<lang::ResolvedType>{});
  const ScopedActiveLocalFrame fb_guard(&fb);
  LowerSubprogramSignature(ps, ir_sub, fb, eff_pkg);
}

Status Lowerer::LowerAllSubprogramBodies() {
  for (const PendingSubprogram& ps : pending_subprograms_) {
    bool soft_mixin = false;
    if (ps.owner_class.IsValid() && IsUnspecializedTemplate(ps.owner_class)) {
      const lang::ClassDecl* owner_cls = class_ast_by_id_[ps.owner_class.Index()];
      const bool base_ok = design_.classes[ps.owner_class.Index()].base_class.IsValid();
      if (owner_cls != nullptr && !owner_cls->base_name.empty() && !base_ok) continue;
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
    const lang::SubprogramDecl& sub = *ps.decl;

    LocalFrameBuilder fb;
    fb.slots = &ir_sub.locals, fb.subprogram = &sub;
    fb.local_imports.assign(sub.local_imports.begin(), sub.local_imports.end());
    const ScopedClassCtx sub_cls_guard(current_class_, ps.owner_class);
    const ScopedPkgCtx sub_pkg_guard(current_pkg_ctx_, eff_pkg);
    const ScopedGenCtx sub_gen_guard(active_gen_ctx_, active_gen_scope_, ps.gen_ctx.get(), ps.scope_idx);
    const ScopedValue sub_imp_guard(active_local_imports_,
                                    static_cast<const std::vector<lang::ImportDecl>*>(&fb.local_imports));
    const ScopedValue sub_td_guard(block_typedefs_);
    const ScopedValue sub_td_ast_guard(block_typedef_asts_);
    const ScopedValue sub_ret_guard(current_return_type_, std::optional<lang::ResolvedType>{});
    const ScopedActiveLocalFrame sub_fb_guard(&fb);
    const size_t eval_sidx = ps.scope_idx.value_or(scopes_.size());
    auto total_udims = [&](const lang::DataType& dt, const lang::CompactVector<lang::RangeDim>& vdims,
                           const lang::ResolvedType& rt) -> uint32_t {
      size_t td_n = rt.unpacked_dims.size();
      if (td_n == 0u)
        if (const auto* u = LookupTypedefUnpackedDims(dt, ps.scope_idx)) td_n = u->size();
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
    LowerSubprogramSignature(ps, ir_sub, fb, eff_pkg);

    // Local variable declarations (distinguishing `localparam`, `static`, and automatic vars).
    // IEEE 1800-2023 §6.21 & §8.6: Class methods always have automatic local lifetime by default.
    const bool method_is_automatic = sub.is_automatic || ps.owner_class.IsValid();
    for (const lang::VarDecl& lv : sub.local_vars) {
      if (lv.is_localparam && lv.init != nullptr) {
        lang::ResolvedType lrt = ResolveDataTypeFull(lv.type, ps.scope_idx);
        NormalizeUnpackedStructLayout(lrt);
        if (TryBindLocalParam(lv, lrt, fb, eval_sidx)) {
          for (const lang::TypedefDecl& td : sub.local_typedefs) {
            if (!td.name.empty()) {
              auto td_rt = resolve_local_td(td);
              NormalizeUnpackedStructLayout(td_rt);
              BindLocalEnumLiterals(td_rt, &fb);
              block_typedefs_.insert_or_assign(td.name, std::move(td_rt));
              block_typedef_asts_.insert_or_assign(td.name, &td.type);
            }
          }
          continue;
        }
      }
      lang::ResolvedType lrt = ResolveAstTypeQuick(lv.type, ps.scope_idx);
      NormalizeUnpackedStructLayout(lrt);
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
        const uint32_t s_udims = total_udims(lv.type, lv.unpacked_dims, lrt);
        if (s_udims > 0u && design_.signals[ssid.Index()].hvl_kind == ir::HvlKind::kNone) {
          ir::SimSignal& ssig = design_.signals[ssid.Index()];
          const auto* eu = EffectiveUnpackedDims(lv.type, &lv.unpacked_dims, ps.scope_idx);
          uint32_t fsz = 0u;
          int64_t flo = 0;
          bool fdesc = false;
          bool ok = (eu != nullptr && !eu->empty()) &&
                    TryExtractFixedRangeDim((*eu)[0], eval_sidx, fsz, flo, fdesc);
          if (!ok && !lrt.unpacked_dims.empty() && lrt.unpacked_dims[0].count > 0u &&
              (lrt.unpacked_dims[0].kind == lang::RangeDim::Kind::kRange ||
               lrt.unpacked_dims[0].kind == lang::RangeDim::Kind::kSize)) {
            fsz = lrt.unpacked_dims[0].count, flo = std::min(lrt.unpacked_dims[0].left, lrt.unpacked_dims[0].right);
            fdesc = lrt.unpacked_dims[0].left > lrt.unpacked_dims[0].right, ok = true;
          }
          if (ok && fsz > 0u) {
            ssig.hvl_kind = ir::HvlKind::kDynArray, ssig.width = 64u, ssig.msb = 63, ssig.lsb = 0;
            ssig.is_signed = false, ssig.four_state = false, ssig.is_real = false;
            ssig.init_val = Logic4::Zero(64, false);
            ssig.fixed_array_size = fsz, ssig.fixed_array_lo = flo, ssig.fixed_array_descending = fdesc;
            if (s_udims >= 2u && ssig.hvl_elem_kind == ir::HvlKind::kNone) ssig.hvl_elem_kind = ir::HvlKind::kDynArray;
            ssig.hvl_elem_width = lrt.width, ssig.hvl_elem_signed = lrt.is_signed;
            ssig.hvl_elem_four_state = lrt.four_state, ssig.hvl_elem_is_real = (lrt.kind == lang::BaseTypeKind::kReal);
          }
        }
        if (ps.owner_class.IsValid() && ps.owner_class.Index() < design_.classes.size())
          design_.classes[ps.owner_class.Index()].static_fields.emplace(sub.name + "." + lv.name, ssid);
        if (lv.init != nullptr) {
          const ir::SimSignal& ssig = design_.signals[ssid.Index()];
          const bool folded_const =
              (ssig.hvl_kind == ir::HvlKind::kNone) &&
              ((lrt.kind == lang::BaseTypeKind::kReal &&
                std::holds_alternative<lang::RealLiteralExpr>(lv.init->node)) ||
               (lrt.kind != lang::BaseTypeKind::kReal && has_const_init));
          if (!folded_const && !IsUnspecializedTemplate(ps.owner_class))
            global_inits_.push_back({.decl = &lv, .signal = ssid, .pkg_name = eff_pkg,
                                     .owner_class = ps.owner_class, .scope_idx = ps.scope_idx,
                                     .gen_ctx = ps.gen_ctx, .local_static_signals = fb.static_signals,
                                     .local_static_types = fb.static_types,
                                     .local_val_params = fb.local_val_params});
        }
        fb.BindStaticSignal(lv.name, ssid, lrt, s_udims);
      } else {
        const uint32_t slot = AddBlockLocalSlot(
            fb, lv, lrt, total_udims(lv.type, lv.unpacked_dims, lrt), ps.scope_idx);
        const ir::LocalSlotMeta& lmeta = (*fb.slots)[slot];
        if (lv.init != nullptr) {
          ir::IrLvalue init_lhs{
              .target = ir::LocalLval{.slot = slot, .width = lmeta.width,
                                      .is_signed = lmeta.is_signed, .four_state = lmeta.four_state,
                                      .slice = std::nullopt},
              .width = lmeta.width, .is_signed = lmeta.is_signed, .four_state = lmeta.four_state,
              .is_real = lmeta.is_real, .hvl_kind = lmeta.hvl_kind,
              .class_id = lmeta.class_id, .enum_id = lmeta.enum_id};
          Result<ir::IrExprPtr> init_res;
          if (const auto* ne = std::get_if<lang::NewExpr>(&lv.init->node))
            init_res = LowerNewExpr(*ne, init_lhs, *lv.init, ps.scope_idx, &fb, eff_pkg, lv.loc);
          else if (IsCollectionLiteral(*lv.init, init_lhs.hvl_kind))
            init_res = LowerCollectionLiteral(*lv.init, init_lhs, ps.scope_idx, &fb, eff_pkg, lv.loc);
          else {
            init_res = LowerExpr(*lv.init, ps.scope_idx, &fb, &lrt, eff_pkg);
            if (init_res.has_value() && init_lhs.hvl_kind == ir::HvlKind::kQueue && *init_res)
              if (auto* clit = ir::GetBoxedIf<ir::CollectionLitIrExpr>((*init_res)->node))
                clit->kind = ir::HvlKind::kQueue;
          }
          if (!init_res.has_value()) {
            if (!Recovering()) return std::unexpected(std::move(init_res).error());
            RecordLowerError(init_res.error());
            continue;
          }
          ir_sub.body.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
              .node = ir::AssignIrStmt{.non_blocking = false, .lhs = std::move(init_lhs),
                                       .rhs = std::move(*init_res)},
              .loc = lv.loc}));
        }
      }
    }
    const bool is_class_ctor =
        ps.owner_class.IsValid() && (sub.name == "new" || sub.name.ends_with("::new"));
    if (is_class_ctor) {
      auto cr = LowerConstructorBody(ps, fb, ir_sub);
      if (!cr.has_value()) {
        if (soft_mixin) { ir_sub.body.clear(); global_inits_.resize(saved_gi); continue; }
        return std::unexpected(cr.error());
      }
    } else {
      for (const lang::StmtPtr& st : sub.body) {
        const ScopedClassCtx cls_guard(current_class_, ps.owner_class);
        auto st_res = LowerStmt(*st, ps.scope_idx, &fb, eff_pkg);
        if (!st_res.has_value()) {
          if (soft_mixin) { ir_sub.body.clear(); global_inits_.resize(saved_gi); break; }
          if (!Recovering()) return std::unexpected(std::move(st_res).error());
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
