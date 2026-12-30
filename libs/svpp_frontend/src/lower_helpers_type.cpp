/**
 * @file lower_helpers_type.cpp
 * @brief Quick AST type resolution, time-literal scaling, static constant evaluation, and AST width
 * inference.
 */
#include <fmt/format.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <unordered_set>

#include "lower_internal.hpp"
#include "svpp/base/text_util.hpp"

namespace svpp::frontend::detail {

std::vector<lang::ScopeSegment> BuildDataTypeScopeChain(const lang::DataType& dt);
std::string BuildDataTypeQualifiedBase(const lang::DataType& dt);
bool TryEnterTypedefAstResolve(const lang::TypedefDecl* td) noexcept;
void LeaveTypedefAstResolve(const lang::TypedefDecl* td) noexcept;
void PrependResolvedUnpackedDims(
    const lang::CompactVector<lang::RangeDim>& ast_dims,
    std::vector<lang::ResolvedUnpackedDim>& out_dims, const void* ctx,
    std::optional<int64_t> (*eval_i64)(const void*, const lang::Expr&));
ParsedTimeLiteral EvalTimeLiteralCore(std::string_view raw, ir::TimescaleInfo ts,
                                      int32_t global_prec) noexcept;

void Lowerer::BuildPostPass1Indices() {
  std::unordered_set<const lang::CanonicalInstanceBody*> seen_bodies;
  std::unordered_set<const lang::UnitScopeTables*> seen_units;
  for (const ScopeContext& sc : scopes_) {
    if (sc.elab == nullptr)
      continue;
    const lang::CanonicalInstanceBody* body = &sc.elab->Body();
    if (!seen_bodies.insert(body).second)
      continue;
    for (const auto& [tname, trt] : body->typedefs)
      fallback_scope_typedefs_.try_emplace(tname, &trt);
    if (body->unit_scope != nullptr && seen_units.insert(body->unit_scope.get()).second)
      for (const auto& [tname, trt] : body->unit_scope->typedefs)
        fallback_scope_typedefs_.try_emplace(tname, &trt);
  }
}

void Lowerer::ApplyPackedDims(lang::ResolvedType& rt, const lang::DataType& dt,
                              std::optional<size_t> sidx) const {
  if (dt.packed_dims.empty()) {
    return;
  }
  const size_t eval_sidx = sidx.value_or(scopes_.size());
  const uint32_t base_w =
      (dt.kind == lang::BaseTypeKind::kLogic || dt.kind == lang::BaseTypeKind::kBit) ? 1u
                                                                                     : rt.width;
  uint64_t packed_mult = base_w;
  int32_t first_msb = 0;
  int32_t first_lsb = 0;
  uint32_t first_span = 1u;
  std::vector<std::pair<int32_t, int32_t>> new_packed_dims;
  new_packed_dims.reserve(dt.packed_dims.size() + rt.packed_dims.size());
  for (size_t i = 0; i < dt.packed_dims.size(); ++i) {
    const lang::RangeDim& d = dt.packed_dims[i];
    if (d.kind == lang::RangeDim::Kind::kRange && d.msb != nullptr && d.lsb != nullptr) {
      const auto hi = EvalStaticI64(*d.msb, eval_sidx);
      const auto lo = EvalStaticI64(*d.lsb, eval_sidx);
      if (hi.has_value() && lo.has_value()) {
        const uint64_t diff = (*hi >= *lo)
                                  ? (static_cast<uint64_t>(*hi) - static_cast<uint64_t>(*lo))
                                  : (static_cast<uint64_t>(*lo) - static_cast<uint64_t>(*hi));
        const uint32_t span = (diff == std::numeric_limits<uint64_t>::max())
                                  ? std::numeric_limits<uint32_t>::max()
                                  : static_cast<uint32_t>(std::min<uint64_t>(
                                        diff + 1u, std::numeric_limits<uint32_t>::max()));
        packed_mult = std::min<uint64_t>(packed_mult * span, std::numeric_limits<uint32_t>::max());
        new_packed_dims.emplace_back(static_cast<int32_t>(*hi), static_cast<int32_t>(*lo));
        if (i == 0u) {
          first_msb = static_cast<int32_t>(*hi);
          first_lsb = static_cast<int32_t>(*lo);
          first_span = span;
        }
      }
    } else if (d.kind == lang::RangeDim::Kind::kSize && d.msb != nullptr) {
      if (const auto sz = EvalStaticI64(*d.msb, eval_sidx); sz.has_value()) {
        const auto span = static_cast<uint32_t>(std::max<int64_t>(1, *sz));
        packed_mult = std::min<uint64_t>(packed_mult * span, std::numeric_limits<uint32_t>::max());
        new_packed_dims.emplace_back(static_cast<int32_t>(span - 1u), 0);
        if (i == 0u) {
          first_msb = static_cast<int32_t>(span - 1u);
          first_lsb = 0;
          first_span = span;
        }
      }
    }
  }
  if (new_packed_dims.empty()) {
    return;
  }
  const size_t added_dims = new_packed_dims.size();
  if (rt.packed_dims.empty() &&
      (rt.kind == lang::BaseTypeKind::kLogic || rt.kind == lang::BaseTypeKind::kBit) &&
      (rt.width > 1u || rt.msb != 0 || rt.lsb != 0)) {
    new_packed_dims.emplace_back(rt.msb, rt.lsb);
  } else {
    new_packed_dims.insert(new_packed_dims.end(), rt.packed_dims.begin(), rt.packed_dims.end());
  }
  rt.packed_dims = std::move(new_packed_dims);
  rt.width = static_cast<uint32_t>(std::max<uint64_t>(1u, packed_mult));
  const bool multi_packed = (rt.packed_dims.size() >= 2u) || (base_w > 1u);
  rt.msb = multi_packed ? static_cast<int32_t>(rt.width - 1u) : first_msb;
  rt.lsb = multi_packed ? 0 : first_lsb;
  if (multi_packed && first_span > 0u) {
    rt.packed_elem_width = rt.width / first_span;
  }
  if (dt.kind == lang::BaseTypeKind::kLogic || dt.kind == lang::BaseTypeKind::kBit) {
    rt.packed_elem_signed_mask = 0;
  } else {
    const bool elem_was_signed = rt.is_signed;
    uint64_t next_mask = (added_dims < 64u) ? (rt.packed_elem_signed_mask << added_dims) : 0u;
    if (elem_was_signed && added_dims <= 64u)
      next_mask |= (uint64_t{1} << (added_dims - 1u));
    rt.packed_elem_signed_mask = next_mask;
    rt.is_signed = (dt.kind == lang::BaseTypeKind::kNamed) ? dt.is_signed : false;
  }
  if (rt.kind == lang::BaseTypeKind::kEnum) {
    rt.kind = rt.four_state ? lang::BaseTypeKind::kLogic : lang::BaseTypeKind::kBit;
    rt.enum_members.clear();
  }
}

lang::ResolvedType Lowerer::ResolveAstTypeQuick(const lang::DataType& dt,
                                                std::optional<size_t> sidx) const {
  if (dt.kind == lang::BaseTypeKind::kStructPacked || dt.kind == lang::BaseTypeKind::kUnionPacked ||
      dt.kind == lang::BaseTypeKind::kUnionTagged) {
    return ResolveDataTypeFull(dt, sidx);
  }
  std::optional<ClassId> resolved_scope_cid;
  if (dt.kind == lang::BaseTypeKind::kNamed) {
    auto finalize = [&](lang::ResolvedType resolved) -> lang::ResolvedType {
      ApplyPackedDims(resolved, dt, sidx);
      NormalizeUnpackedStructLayout(resolved);
      return resolved;
    };
    struct EvalCtx {
      const Lowerer* self;
      size_t eval_sidx;
    };
    auto prepend_udims = [&](const lang::CompactVector<lang::RangeDim>& ast_dims,
                             lang::ResolvedType& rt_out, size_t eval_sc) {
      if (ast_dims.empty())
        return;
      const EvalCtx ectx{this, eval_sc};
      PrependResolvedUnpackedDims(
          ast_dims, rt_out.unpacked_dims, &ectx,
          [](const void* raw, const lang::Expr& ex) -> std::optional<int64_t> {
            const auto* c = static_cast<const EvalCtx*>(raw);
            auto r = c->self->EvalStaticI64(ex, c->eval_sidx);
            return r.has_value() ? std::optional<int64_t>(*r) : std::nullopt;
          });
    };
    struct IsoGuard {
      ScopedActiveLocalFrame fb{nullptr};
      ScopedValue<const std::vector<lang::ImportDecl>*> imp;
      ScopedValue<std::unordered_map<std::string, lang::ResolvedType>> btd;
      ScopedGenCtx gen;
      ScopedClassCtx cls;
      ScopedPkgCtx pkg;
      IsoGuard(const Lowerer& self, ClassId cid, std::string pname)
          : imp(self.active_local_imports_, nullptr),
            btd(self.block_typedefs_, {}),
            gen(self.active_gen_ctx_, self.active_gen_scope_, nullptr, std::nullopt),
            cls(self.current_class_, cid),
            pkg(self.current_pkg_ctx_, std::move(pname)) {}
    };
    struct CycGuard {
      const lang::TypedefDecl* ptr;
      explicit CycGuard(const lang::TypedefDecl* p) noexcept : ptr(p) {}
      ~CycGuard() noexcept { LeaveTypedefAstResolve(ptr); }
      CycGuard(const CycGuard&) = delete;
      CycGuard& operator=(const CycGuard&) = delete;
    };
    auto copy_nettype = [](lang::ResolvedType& dst, const lang::ResolvedType* src) {
      if (src != nullptr && src->is_user_nettype) {
        dst.is_user_nettype = true;
        dst.user_nettype_name = src->user_nettype_name;
        dst.net_kind = src->net_kind;
        dst.nettype_resolve_fn = src->nettype_resolve_fn;
        dst.nettype_resolve_pkg = src->nettype_resolve_pkg;
      }
    };
    auto is_empty_agg = [](const lang::ResolvedType& r) noexcept {
      return (r.kind == lang::BaseTypeKind::kStructPacked ||
              r.kind == lang::BaseTypeKind::kUnionPacked ||
              r.kind == lang::BaseTypeKind::kUnionTagged) &&
             r.struct_fields.empty();
    };
    auto is_fwd_self_td = [](const lang::TypedefDecl& td) {
      return td.type.kind == lang::BaseTypeKind::kNamed && td.type.package_name.empty() &&
             td.type.scope_segments.empty() && td.type.class_param_args.empty() &&
             td.type.type_name == td.name;
    };
    auto lookup_pkg_typedef = [&](const std::string& start_pkg, bool allow_unexp,
                                  bool direct_only = false) -> std::optional<lang::ResolvedType> {
      std::string owner_pkg;
      const lang::TypedefDecl* found_td = nullptr;
      const lang::ResolvedType* found_ert = nullptr;
      const lang::ResolvedType* first_ert = nullptr;
      auto check_pkg = [&](const std::string& p) -> bool {
        const lang::TypedefDecl* cur_td = nullptr;
        const lang::ResolvedType* cur_ert = nullptr;
        if (const auto pit = pkg_typedef_asts_by_pkg_.find(p);
            pit != pkg_typedef_asts_by_pkg_.end()) {
          if (const auto tdit = pit->second.find(dt.type_name);
              tdit != pit->second.end() && tdit->second != nullptr) {
            cur_td = tdit->second;
          }
        }
        if (p == "$unit") {
          if (elab_.unit_scope != nullptr) {
            if (const auto tit = elab_.unit_scope->typedefs.find(dt.type_name);
                tit != elab_.unit_scope->typedefs.end())
              cur_ert = &tit->second;
          }
        } else if (!direct_only || cur_td != nullptr || !elab_.packages.contains(p)) {
          if (const auto ptit = elab_.package_typedefs.find(p);
              ptit != elab_.package_typedefs.end()) {
            if (const auto tit = ptit->second.find(dt.type_name); tit != ptit->second.end())
              cur_ert = &tit->second;
          }
        }
        if (cur_ert != nullptr && first_ert == nullptr)
          first_ert = cur_ert;
        if (cur_td != nullptr) {
          found_td = cur_td;
          found_ert = cur_ert;
          owner_pkg = p;
          return true;
        }
        if (cur_ert != nullptr && cur_ert->kind != lang::BaseTypeKind::kNamed &&
            !is_empty_agg(*cur_ert)) {
          found_ert = cur_ert;
          owner_pkg = p;
          return true;
        }
        return false;
      };
      if (direct_only) {
        (void)check_pkg(start_pkg);
      } else {
        std::unordered_set<std::string> visited;
        (void)VisitPackageGraph(elab_, start_pkg, dt.type_name, visited, 0u, allow_unexp,
                                check_pkg);
      }
      if (found_ert == nullptr)
        found_ert = first_ert;
      if (found_td == nullptr && found_ert == nullptr)
        return std::nullopt;
      const bool need_chase =
          found_td != nullptr &&
          (found_td->type.kind == lang::BaseTypeKind::kNamed || found_ert == nullptr ||
           found_ert->kind == lang::BaseTypeKind::kNamed || is_empty_agg(*found_ert));
      if (!need_chase && found_ert != nullptr)
        return *found_ert;
      if (found_td != nullptr && TryEnterTypedefAstResolve(found_td)) {
        const CycGuard cyc{found_td};
        const IsoGuard iso(*this, ClassId::Invalid(),
                           (owner_pkg == "$unit") ? std::string{} : owner_pkg);
        lang::ResolvedType res = ResolveDataTypeFull(found_td->type, std::nullopt);
        prepend_udims(found_td->unpacked_dims, res, scopes_.size());
        copy_nettype(res, found_ert);
        return res;
      }
      return found_ert != nullptr ? std::optional<lang::ResolvedType>(*found_ert) : std::nullopt;
    };
    auto lookup_in_class = [&](ClassId start_cid, bool tp_first,
                               uint32_t max_hops = 32u) -> std::optional<lang::ResolvedType> {
      ClassId walk = start_cid;
      for (uint32_t g = 0u;
           g < max_hops && walk.IsValid() && walk.Index() < design_.classes.size(); ++g) {
        const lang::TypedefDecl* ast_td = nullptr;
        if (walk.Index() < class_ast_by_id_.size() && class_ast_by_id_[walk.Index()] != nullptr) {
          for (const lang::TypedefDecl& td : class_ast_by_id_[walk.Index()]->typedefs) {
            if (td.name == dt.type_name && !is_fwd_self_td(td)) {
              ast_td = &td;
              break;
            }
          }
        }
        auto walk_sidx = [&]() -> std::optional<size_t> {
          if (walk.Index() < class_owner_inst_by_id_.size() &&
              class_owner_inst_by_id_[walk.Index()] != nullptr) {
            if (const auto sit = scope_by_elab_.find(class_owner_inst_by_id_[walk.Index()]);
                sit != scope_by_elab_.end())
              return sit->second;
          }
          return std::nullopt;
        };
        const std::string wpkg =
            (walk.Index() < class_pkg_by_id_.size()) ? class_pkg_by_id_[walk.Index()] : "";
        auto attach_udims = [&](lang::ResolvedType& rt_out,
                                const lang::CompactVector<lang::RangeDim>* udims,
                                bool skip_if_present) {
          if (udims == nullptr || udims->empty() ||
              (skip_if_present && !rt_out.unpacked_dims.empty()))
            return;
          const IsoGuard iso(*this, walk, wpkg);
          prepend_udims(*udims, rt_out, walk_sidx().value_or(scopes_.size()));
        };
        if (walk.Index() < class_param_envs_.size()) {
          const auto& penv = class_param_envs_[walk.Index()];
          auto try_tp = [&]() -> std::optional<lang::ResolvedType> {
            if (const auto tpit = penv.type_params.find(dt.type_name);
                tpit != penv.type_params.end()) {
              lang::ResolvedType res = tpit->second;
              if (const auto uit = penv.type_param_unpacked_dims.find(dt.type_name);
                  uit != penv.type_param_unpacked_dims.end())
                attach_udims(res, uit->second, true);
              return res;
            }
            return std::nullopt;
          };
          auto try_td = [&]() -> std::optional<lang::ResolvedType> {
            if (const auto tdit = penv.typedefs.find(dt.type_name); tdit != penv.typedefs.end()) {
              lang::ResolvedType res = tdit->second;
              if (ast_td != nullptr)
                attach_udims(res, &ast_td->unpacked_dims, false);
              return res;
            }
            return std::nullopt;
          };
          if (auto r = tp_first ? try_tp() : try_td(); r.has_value())
            return r;
          if (auto r = tp_first ? try_td() : try_tp(); r.has_value())
            return r;
        }
        if (ast_td != nullptr && TryEnterTypedefAstResolve(ast_td)) {
          const CycGuard cyc{ast_td};
          const IsoGuard iso(*this, walk, wpkg);
          const auto wsidx = walk_sidx();
          lang::ResolvedType res = ResolveDataTypeFull(ast_td->type, wsidx);
          prepend_udims(ast_td->unpacked_dims, res, wsidx.value_or(scopes_.size()));
          return res;
        }
        walk = design_.classes[walk.Index()].base_class;
      }
      return std::nullopt;
    };
    auto lookup_any_pkg_typedef = [&]() -> std::optional<lang::ResolvedType> {
      const auto ait = all_package_typedefs_.find(dt.type_name);
      if (ait != all_package_typedefs_.end() && ait->second != nullptr &&
          ait->second->kind != lang::BaseTypeKind::kNamed)
        return *ait->second;
      if (const auto tdit = pkg_typedef_ast_by_name_.find(dt.type_name);
          tdit != pkg_typedef_ast_by_name_.end() && tdit->second != nullptr) {
        for (const auto& [pname, tmap] : pkg_typedef_asts_by_pkg_)
          if (const auto it = tmap.find(dt.type_name);
              it != tmap.end() && it->second == tdit->second) {
            if (auto r = lookup_pkg_typedef(pname, true); r.has_value())
              return r;
            break;
          }
      }
      if (ait != all_package_typedefs_.end() && ait->second != nullptr)
        return *ait->second;
      return std::nullopt;
    };

    // IEEE 1800-2023 §8.23 / §8.25: Parameterized or nested class-scoped typedefs
    // (`[pkg::]Class#(...)::typedef_t`, `[pkg::]Outer#(4)::Inner#(8)::typedef_t`).
    if (!dt.scope_segments.empty()) {
      resolved_scope_cid = ResolveScopedClassChain(BuildDataTypeScopeChain(dt), {}, sidx);
      if (resolved_scope_cid.has_value() && IsUnspecializedTemplate(*resolved_scope_cid) &&
          current_class_.IsValid() && current_class_.Index() < class_ast_by_id_.size() &&
          resolved_scope_cid->Index() < class_ast_by_id_.size() &&
          class_ast_by_id_[current_class_.Index()] ==
              class_ast_by_id_[resolved_scope_cid->Index()] &&
          dt.scope_segments.back().param_args.empty())
        resolved_scope_cid = current_class_;
      if (dt.class_param_args.empty() && resolved_scope_cid.has_value())
        if (auto r = lookup_in_class(*resolved_scope_cid, false); r.has_value())
          return finalize(std::move(*r));
    } else if (!dt.package_name.empty()) {
      if (dt.class_param_args.empty()) {
        if (auto r = lookup_pkg_typedef(dt.package_name, false); r.has_value())
          return finalize(std::move(*r));
        const std::optional<ClassId> scoped_cid =
            (current_class_.IsValid() && current_class_.Index() < class_ast_by_id_.size() &&
             class_ast_by_id_[current_class_.Index()] != nullptr &&
             class_ast_by_id_[current_class_.Index()]->name == dt.package_name)
                ? std::optional<ClassId>(current_class_)
                : ResolveScopedClassChain(BuildDataTypeScopeChain(dt), {}, sidx);
        if (scoped_cid.has_value())
          if (auto r = lookup_in_class(*scoped_cid, false); r.has_value())
            return finalize(std::move(*r));
      }
    } else if (dt.class_param_args.empty()) {
      auto is_top_cls = [&](ClassId cid) {
        return cid.IsValid() && !(cid.Index() < enclosing_class_by_id_.size() &&
                                  enclosing_class_by_id_[cid.Index()].IsValid());
      };
      auto pkg_has_cls = [&](const std::string& p) {
        const auto pc = LookupClassByName(dt.type_name, std::nullopt, p);
        return pc.has_value() && is_top_cls(*pc);
      };
      auto cls_has_nested = [&](ClassId cid) {
        return cid.Index() < design_.classes.size() &&
               design_.class_by_name.contains(design_.classes[cid.Index()].name + "::" +
                                              std::string(dt.type_name));
      };
      auto resolve_unqual = [&]() -> std::optional<lang::ResolvedType> {
        std::optional<lang::ResolvedType> imp_hit;
        // 1. Block scope: block_typedefs_ -> active_local_imports_ (typedef or shadowing class).
        if (const auto bit = block_typedefs_.find(dt.type_name); bit != block_typedefs_.end())
          return bit->second;
        if (ForEachLocalImportPkg(dt.type_name, [&](const std::string& p) {
              if (pkg_has_cls(p))
                return true;
              imp_hit = lookup_pkg_typedef(p, false);
              return imp_hit.has_value();
            }))
          return imp_hit;

        // 2. Class scope: interleave typedef/type_param vs nested class per class & enclosing
        // level, then class-local imports.
        if (current_class_.IsValid()) {
          ClassId w = current_class_;
          for (uint32_t g = 0u; g < 32u && w.IsValid() && w.Index() < design_.classes.size();
               w = design_.classes[w.Index()].base_class, ++g) {
            if (auto r = lookup_in_class(w, true, 1u); r.has_value())
              return r;
            if (cls_has_nested(w))
              return std::nullopt;
          }
          std::optional<lang::ResolvedType> enc_hit;
          if (ForEachEnclosingClass(current_class_, [&](ClassId enc) {
                if (auto r = lookup_in_class(enc, true, 1u); r.has_value()) {
                  enc_hit = std::move(r);
                  return true;
                }
                return cls_has_nested(enc);
              }))
            return enc_hit;
          if (current_class_.Index() < class_ast_by_id_.size() &&
              class_ast_by_id_[current_class_.Index()] != nullptr) {
            if (ForEachImportPkg(&class_ast_by_id_[current_class_.Index()]->imports, dt.type_name,
                                 [&](const std::string& p) {
                                   if (pkg_has_cls(p))
                                     return true;
                                   imp_hit = lookup_pkg_typedef(p, false);
                                   return imp_hit.has_value();
                                 }))
              return imp_hit;
          }
        }

        // 3. Module scope (active scope `sidx`, or `current_class_` owning instance when `!sidx`).
        const lang::ElaboratedInstance* mod_elab = nullptr;
        std::optional<size_t> mod_sidx = sidx;
        if (current_pkg_ctx_.empty()) {
          if (sidx.has_value() && *sidx < scopes_.size()) {
            mod_elab = scopes_[*sidx].elab;
          } else if (current_class_.IsValid() &&
                     current_class_.Index() < class_owner_inst_by_id_.size()) {
            mod_elab = class_owner_inst_by_id_[current_class_.Index()];
            if (mod_elab != nullptr)
              if (const auto sit = scope_by_elab_.find(mod_elab); sit != scope_by_elab_.end())
                mod_sidx = sit->second;
          }
        }
        if (mod_elab != nullptr) {
          const auto oit = inst_local_classes_.find(mod_elab);
          const auto* lc_map = (mod_sidx.has_value() && *mod_sidx < scopes_.size())
                                   ? &scopes_[*mod_sidx].local_classes
                                   : (oit != inst_local_classes_.end() ? &oit->second : nullptr);
          if (lc_map != nullptr)
            if (const auto lcit = lc_map->find(dt.type_name);
                lcit != lc_map->end() && is_top_cls(lcit->second))
              return std::nullopt;
          const auto& b_tds = mod_elab->Body().typedefs;
          const auto btit = b_tds.find(dt.type_name);
          const lang::ResolvedType* body_td = (btit != b_tds.end()) ? &btit->second : nullptr;
          const lang::ModuleDecl* mdecl = mod_elab->decl;
          const lang::TypedefDecl* local_td = nullptr;
          if (mdecl != nullptr)
            for (const lang::ModuleItem& it : mdecl->items)
              if (const auto* ltd = std::get_if<lang::TypedefDecl>(&it.node);
                  ltd != nullptr && ltd->name == dt.type_name && !is_fwd_self_td(*ltd)) {
                local_td = ltd;
                break;
              }
          if (local_td != nullptr) {
            if (body_td != nullptr && body_td->kind != lang::BaseTypeKind::kNamed &&
                !is_empty_agg(*body_td))
              return *body_td;
            if (TryEnterTypedefAstResolve(local_td)) {
              const CycGuard cyc{local_td};
              const IsoGuard iso(*this, ClassId::Invalid(), std::string{});
              lang::ResolvedType res = ResolveDataTypeFull(local_td->type, mod_sidx);
              prepend_udims(local_td->unpacked_dims, res, mod_sidx.value_or(scopes_.size()));
              copy_nettype(res, body_td);
              return res;
            }
          }
          bool mod_imp_hit = false;
          auto scan_mod_imports = [&](bool wildcard) -> std::optional<lang::ResolvedType> {
            if (mdecl == nullptr)
              return std::nullopt;
            for (size_t i = mdecl->items.size(); i-- > 0u;) {
              const auto* imp = std::get_if<lang::ImportDecl>(&mdecl->items[i].node);
              if (imp == nullptr ||
                  (wildcard ? (imp->symbol_name != "*") : (imp->symbol_name != dt.type_name)))
                continue;
              if (pkg_has_cls(imp->package_name))
                return mod_imp_hit = true, std::nullopt;
              if (auto r = lookup_pkg_typedef(imp->package_name, false); r.has_value())
                return mod_imp_hit = true, std::move(r);
            }
            return std::nullopt;
          };
          if (auto r = scan_mod_imports(false); r.has_value() || mod_imp_hit)
            return r;
          if (body_td != nullptr && (body_td->kind != lang::BaseTypeKind::kNamed ||
                                     LookupClassByName(body_td->type_name, mod_sidx).has_value()))
            return *body_td;
          if (auto r = scan_mod_imports(true); r.has_value() || mod_imp_hit)
            return r;
          if (body_td != nullptr)
            return *body_td;
        }

        // 4. Package scope (`eff_pkg`: direct class -> direct typedef -> explicit/wildcard imports
        //    per IEEE §26.3 -> direct non-AST fallback).
        const std::string eff_pkg =
            !current_pkg_ctx_.empty()
                ? current_pkg_ctx_
                : ((current_class_.IsValid() && current_class_.Index() < class_pkg_by_id_.size())
                       ? class_pkg_by_id_[current_class_.Index()]
                       : std::string{});
        if (!eff_pkg.empty()) {
          if (const auto pcit = pkg_classes_.find(eff_pkg); pcit != pkg_classes_.end())
            if (const auto cit = pcit->second.find(dt.type_name);
                cit != pcit->second.end() && is_top_cls(cit->second))
              return std::nullopt;
          if (auto r = lookup_pkg_typedef(eff_pkg, false, true); r.has_value())
            return r;
          if (const auto iit = pkg_imports_by_pkg_.find(eff_pkg);
              iit != pkg_imports_by_pkg_.end()) {
            const auto& imps = iit->second.imports;
            for (const bool wild : {false, true}) {
              for (size_t i = imps.size(); i-- > 0u;) {
                const lang::ImportDecl* imp = imps[i];
                if (wild ? (imp->symbol_name != "*") : (imp->symbol_name != dt.type_name))
                  continue;
                if (pkg_has_cls(imp->package_name))
                  return std::nullopt;
                if (auto r = lookup_pkg_typedef(imp->package_name, false); r.has_value())
                  return r;
              }
            }
            for (const lang::PackageExportDecl* exp : iit->second.exports) {
              if (exp->package_name == "*" ||
                  (exp->symbol_name != "*" && exp->symbol_name != dt.type_name))
                continue;
              if (pkg_has_cls(exp->package_name))
                return std::nullopt;
              if (auto r = lookup_pkg_typedef(exp->package_name, false); r.has_value())
                return r;
            }
          }
          if (const auto ptit = elab_.package_typedefs.find(eff_pkg);
              ptit != elab_.package_typedefs.end())
            if (const auto tit = ptit->second.find(dt.type_name); tit != ptit->second.end())
              return tit->second;
        }

        // 5. `$unit` scope (top-level `$unit` class -> `$unit` typedef -> `elab_.unit_imports`).
        const auto uit = unit_classes_by_name_.find(dt.type_name);
        if (uit != unit_classes_by_name_.end() && is_top_cls(uit->second))
          return std::nullopt;
        if (auto r = lookup_pkg_typedef("$unit", true); r.has_value())
          return r;
        if (ForEachImportPkg(&elab_.unit_imports, dt.type_name, [&](const std::string& p) {
              if (pkg_has_cls(p))
                return true;
              imp_hit = lookup_pkg_typedef(p, false);
              return imp_hit.has_value();
            }))
          return imp_hit;

        // 6. Fallback across scopes/packages (only when not a known class).
        if (!LookupClassByName(dt.type_name, sidx).has_value()) {
          if (!sidx.has_value()) {
            if (const auto ftit = fallback_scope_typedefs_.find(dt.type_name);
                ftit != fallback_scope_typedefs_.end())
              return *ftit->second;
            if (scopes_.empty())
              for (const lang::ElaboratedInstance& root : elab_.roots)
                if (const auto* td = root.FindTypedef(dt.type_name))
                  return *td;
          }
          if (auto r = lookup_any_pkg_typedef(); r.has_value())
            return r;
        }
        return std::nullopt;
      };
      if (auto r = resolve_unqual(); r.has_value())
        return finalize(std::move(*r));
    }
  }
  lang::ResolvedType rt;
  rt.kind = dt.kind;
  rt.is_signed = dt.is_signed;
  rt.type_name = dt.type_name;
  rt.modport_name = dt.modport_name;
  if (dt.kind == lang::BaseTypeKind::kNamed) {
    if (!dt.scope_segments.empty()) {
      const std::string base_cls =
          resolved_scope_cid.has_value()
              ? (design_.classes[resolved_scope_cid->Index()].name + "::" +
                 std::string(dt.type_name))
              : BuildDataTypeQualifiedBase(dt);
      if (!dt.class_param_args.empty())
        rt.type_name = ResolveClassSpecMangledName(base_cls, dt.class_param_args, sidx);
      else if (const auto ncid = LookupClassByName(base_cls, sidx); ncid.has_value())
        rt.type_name = design_.classes[ncid->Index()].name;
      else
        rt.type_name = base_cls;
    } else {
      if (!dt.package_name.empty() && dt.package_name != "$unit" &&
          !elab_.packages.contains(dt.package_name)) {
        const std::string qual = dt.package_name + "::" + dt.type_name;
        const auto qcid = LookupClassByName(qual, sidx);
        rt.type_name = qcid.has_value() ? design_.classes[qcid->Index()].name : qual;
      } else if (const auto cid = LookupClassByName(dt.type_name, sidx, dt.package_name);
                 cid.has_value()) {
        rt.type_name = design_.classes[cid->Index()].name;
      } else if (!dt.package_name.empty()) {
        rt.type_name = dt.package_name + "::" + dt.type_name;
      }
      if (!dt.class_param_args.empty())
        rt.type_name = ResolveClassSpecMangledName(rt.type_name, dt.class_param_args, sidx);
    }
  } else if (dt.kind == lang::BaseTypeKind::kVirtualInterface && !dt.class_param_args.empty()) {
    rt.type_name = FormatVirtualInterfaceTypeQuick(dt, sidx);
  }
  auto set_int = [&](uint32_t w, bool fs) {
    rt.width = w, rt.msb = static_cast<int32_t>(w - 1u), rt.lsb = 0;
    rt.is_signed = !dt.explicit_unsigned, rt.four_state = fs;
  };
  switch (dt.kind) {
    case lang::BaseTypeKind::kInt:
      set_int(32, false);
      break;
    case lang::BaseTypeKind::kInteger:
      set_int(32, true);
      break;
    case lang::BaseTypeKind::kShortint:
      set_int(16, false);
      break;
    case lang::BaseTypeKind::kLongint:
      set_int(64, false);
      break;
    case lang::BaseTypeKind::kByte:
      set_int(8, false);
      break;
    case lang::BaseTypeKind::kTime:
      rt.width = 64, rt.msb = 63, rt.lsb = 0, rt.four_state = true;
      break;
    case lang::BaseTypeKind::kBit:
      rt.width = 1, rt.four_state = false;
      break;
    case lang::BaseTypeKind::kReal:
      rt.width = 64, rt.is_signed = true, rt.is_packed = false;
      rt.four_state = false, rt.is_shortreal = dt.is_shortreal;
      break;
    case lang::BaseTypeKind::kString:
    case lang::BaseTypeKind::kEvent:
    case lang::BaseTypeKind::kChandle:
    case lang::BaseTypeKind::kVoid:
    case lang::BaseTypeKind::kVirtualInterface:
    case lang::BaseTypeKind::kNamed:
      rt.width = 64;
      rt.is_packed = false;
      rt.four_state = false;
      break;
    case lang::BaseTypeKind::kEnum: {
      rt.width = 32;
      rt.msb = 31;
      rt.lsb = 0;
      rt.is_signed = true;
      rt.four_state = false;
      if (dt.enum_base != nullptr) {
        const lang::ResolvedType brt = ResolveAstTypeQuick(*dt.enum_base, sidx);
        rt.width = brt.width;
        rt.is_signed = brt.is_signed;
        rt.four_state = brt.four_state;
        rt.msb = brt.msb;
        rt.lsb = brt.lsb;
        rt.packed_dims = brt.packed_dims;
      }
      int64_t next_val = 0;
      const size_t enum_eval_sidx = sidx.value_or(scopes_.size());
      for (const lang::EnumMemberDecl& m : dt.enum_members) {
        Logic4 mv = Logic4::FromI64(rt.width, next_val, rt.is_signed);
        if (m.value != nullptr) {
          if (auto cv = EvalStaticLogic(*m.value, enum_eval_sidx); cv.has_value()) {
            mv = cv->Resize(rt.width, rt.is_signed);
            next_val = static_cast<int64_t>(mv.Resize(64, rt.is_signed).ToU64().value_or(0));
          }
        }
        rt.enum_members.emplace_back(m.name, mv);
        ++next_val;
      }
      break;
    }
    default:
      rt.width = 1;
      rt.four_state = true;
      break;
  }
  ApplyPackedDims(rt, dt, sidx);
  return rt;
}

Lowerer::ParsedTimeLiteral Lowerer::EvalTimeLiteral(std::string_view raw,
                                                    std::optional<size_t> sidx) const noexcept {
  return EvalTimeLiteralCore(raw, ActiveScopeTimescale(sidx), design_.timescale.precision_exp);
}

uint64_t Lowerer::EvalTimeLiteralTicks(std::string_view raw,
                                       std::optional<size_t> sidx) const noexcept {
  const ParsedTimeLiteral tl = EvalTimeLiteral(raw, sidx);
  return tl.int_units;
}

Result<int64_t> Lowerer::EvalStaticI64(const lang::Expr& e, size_t sidx,
                                       const LocalFrameBuilder* fb) const {
  SVPP_ASSIGN_OR_RETURN(Logic4 lv, EvalStaticLogic(e, sidx, fb));
  const auto u = lv.Resize(64, lv.IsSigned()).ToU64();
  if (!u.has_value()) {
    return std::unexpected(Error::Make(ErrorCode::kElaboration, "constant has X/Z", e.loc));
  }
  return static_cast<int64_t>(*u);
}

std::shared_ptr<const std::vector<ir::StructFieldInfo>> Lowerer::InternStructFields(
    const std::vector<lang::ResolvedStructField>& fields) {
  if (fields.empty()) {
    return nullptr;
  }
  uint64_t h = 14695981039346656037ULL;
  auto mix = [&](uint64_t v) noexcept { h = (h ^ v) * 1099511628211ULL; };
  mix(fields.size());
  for (const lang::ResolvedStructField& f : fields) {
    mix(std::hash<std::string_view>{}(f.name));
    mix((static_cast<uint64_t>(f.lsb_offset) << 32u) | f.width);
    mix((uint64_t{f.is_signed} << 2u) | (uint64_t{f.four_state} << 1u) | uint64_t{f.is_real});
  }
  auto& bucket = struct_field_intern_buckets_[h];
  for (const auto& existing : bucket) {
    if (existing->size() == fields.size() &&
        std::ranges::equal(*existing, fields,
                           [](const ir::StructFieldInfo& a, const lang::ResolvedStructField& b) {
                             return a.name == b.name && a.lsb_offset == b.lsb_offset &&
                                    a.width == b.width && a.is_signed == b.is_signed &&
                                    a.four_state == b.four_state && a.is_real == b.is_real;
                           })) {
      return existing;
    }
  }
  auto vec = std::make_shared<std::vector<ir::StructFieldInfo>>();
  vec->reserve(fields.size());
  for (const lang::ResolvedStructField& f : fields) {
    vec->push_back({f.name, f.lsb_offset, f.width, f.is_signed, f.four_state, f.is_real});
  }
  std::shared_ptr<const std::vector<ir::StructFieldInfo>> canonical = std::move(vec);
  bucket.push_back(canonical);
  return canonical;
}

}  // namespace svpp::frontend::detail
