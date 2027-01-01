/**
 * @file lower_const_eval_ext.cpp
 * @brief Extended compile-time constant evaluation: concatenations, replications, packed struct
 * member access, bit-vector sysfuncs, `$bits`, and bounded pure constant-function evaluation.
 */
#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

std::optional<Result<Logic4>> Lowerer::EvalStaticLogicExt(const lang::Expr& e, size_t sidx,
                                                          const LocalFrameBuilder* fb) const {
  // 1-3. ConcatExpr, ReplicateExpr, AssignPatternExpr.
  if (auto cr = EvalStaticConcatOrRep(e, sidx, fb))
    return cr;
  if (const auto* pat = std::get_if<lang::AssignPatternExpr>(&e.node))
    if (auto pr = EvalStaticAssignPattern(*pat, nullptr, sidx, fb))
      return pr;

  const std::optional<size_t> opt_sidx =
      (sidx < scopes_.size()) ? std::optional<size_t>{sidx} : std::nullopt;
  const LocalFrameBuilder* eff_fb = (fb != nullptr) ? fb : GetActiveLocalFrame();
  const std::string eff_pkg =
      !current_pkg_ctx_.empty()
          ? current_pkg_ctx_
          : ((current_class_.IsValid() && current_class_.Index() < class_pkg_by_id_.size())
                 ? class_pkg_by_id_[current_class_.Index()]
                 : std::string{});

  // Shared helper: search imported/owning packages in IEEE 1800-2023 §26.3 order.
  auto search_pkgs = [&](std::string_view sym, std::string_view explicit_pkg, auto&& probe) {
    std::unordered_set<std::string> visited;
    auto visit = [&](const std::string& p, bool unexp) {
      if (unexp)
        visited.clear();
      return VisitPackageGraph(elab_, p, std::string(sym), visited, 0u, unexp, probe);
    };
    if (!explicit_pkg.empty())
      return visit(std::string(explicit_pkg), false);
    if (ForEachLocalImportPkg(sym, [&](const std::string& p) { return visit(p, false); }, eff_fb))
      return true;
    if (!eff_pkg.empty() && visit(eff_pkg, true))
      return true;
    ClassId w = current_class_;
    for (uint32_t d = 0u; d < 32u && w.IsValid(); ++d) {
      if (w.Index() < class_ast_by_id_.size() && class_ast_by_id_[w.Index()])
        for (const auto& imp : class_ast_by_id_[w.Index()]->imports)
          if ((imp.symbol_name == "*" || imp.symbol_name == sym) && visit(imp.package_name, false))
            return true;
      if (w.Index() < class_pkg_by_id_.size() && !class_pkg_by_id_[w.Index()].empty() &&
          visit(class_pkg_by_id_[w.Index()], false))
        return true;
      w = (w.Index() < design_.classes.size()) ? design_.classes[w.Index()].base_class
                                               : ClassId::Invalid();
    }
    if (opt_sidx && eff_pkg.empty() && scopes_[*opt_sidx].elab && scopes_[*opt_sidx].elab->decl)
      for (const auto& item : scopes_[*opt_sidx].elab->decl->items)
        if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node);
            imp && (imp->symbol_name == "*" || imp->symbol_name == sym) &&
            visit(imp->package_name, false))
          return true;
    if (probe("$unit"))
      return true;
    for (const auto& imp : elab_.unit_imports)
      if ((imp.symbol_name == "*" || imp.symbol_name == sym) && visit(imp.package_name, false))
        return true;
    return false;
  };

  auto resolve_param_type = [&](const lang::IdentExpr& id) -> std::optional<lang::ResolvedType> {
    auto is_untyped_param = [](const lang::DataType& dt) noexcept {
      return dt.kind == lang::BaseTypeKind::kLogic && dt.packed_dims.empty() && !dt.is_signed &&
             dt.type_name.empty();
    };
    auto in_cls = [&](ClassId start) -> std::optional<lang::ResolvedType> {
      ClassId w = start;
      for (uint32_t d = 0u; d < 32u && w.IsValid(); ++d) {
        if (w.Index() < class_ast_by_id_.size() && class_ast_by_id_[w.Index()]) {
          const ScopedClassCtx cg(current_class_, w);
          const ScopedPkgCtx pg(current_pkg_ctx_, (w.Index() < class_pkg_by_id_.size())
                                                      ? class_pkg_by_id_[w.Index()]
                                                      : std::string{});
          for (const auto& lp : class_ast_by_id_[w.Index()]->local_params)
            if (!lp.is_type_param && lp.name == id.name && !is_untyped_param(lp.type))
              return ResolveDataTypeFull(lp.type, opt_sidx);
          for (const auto& p : class_ast_by_id_[w.Index()]->params)
            if (!p.is_type_param && p.name == id.name && !is_untyped_param(p.type))
              return ResolveDataTypeFull(p.type, opt_sidx);
        }
        w = (w.Index() < design_.classes.size()) ? design_.classes[w.Index()].base_class
                                                 : ClassId::Invalid();
      }
      return std::nullopt;
    };
    std::optional<lang::ResolvedType> found;
    auto probe_pt = [&](const std::string& p) -> bool {
      if (p == "$unit") {
        if (elab_.unit_scope)
          if (const auto it = elab_.unit_scope->param_types.find(id.name);
              it != elab_.unit_scope->param_types.end())
            return found = it->second, true;
        return false;
      }
      if (const auto pit = elab_.package_param_types.find(p);
          pit != elab_.package_param_types.end())
        if (const auto it = pit->second.find(id.name); it != pit->second.end())
          return found = it->second, true;
      if (const auto pit = elab_.packages.find(p); pit != elab_.packages.end() && pit->second)
        for (const auto& item : pit->second->items)
          if (const auto* pd = std::get_if<lang::ParamDecl>(&item.node);
              pd && !pd->is_type_param && pd->name == id.name && !is_untyped_param(pd->type)) {
            const ScopedPkgCtx pg(current_pkg_ctx_, p);
            return found = ResolveDataTypeFull(pd->type, opt_sidx), true;
          }
      return false;
    };
    if (!id.package_scope.empty() || !id.scope_chain.empty()) {
      if (const auto cid = ResolveScopedClassTarget(id, opt_sidx))
        if (auto rt = in_cls(*cid))
          return rt;
      if (!id.package_scope.empty() && search_pkgs(id.name, id.package_scope, probe_pt))
        return found;
      return std::nullopt;
    }
    if (eff_fb)
      if (const auto it = eff_fb->type_by_name.find(id.name); it != eff_fb->type_by_name.end())
        return it->second;
    if (current_class_.IsValid()) {
      if (auto rt = in_cls(current_class_))
        return rt;
      std::optional<lang::ResolvedType> enc_rt;
      if (ForEachEnclosingClass(current_class_,
                                [&](ClassId enc) { return (enc_rt = in_cls(enc)).has_value(); }))
        return enc_rt;
    }
    if (opt_sidx && eff_pkg.empty()) {
      if (active_gen_ctx_)
        if (const auto it = active_gen_ctx_->param_types.find(id.name);
            it != active_gen_ctx_->param_types.end())
          return it->second;
      if (scopes_[*opt_sidx].elab)
        if (const auto* pt = scopes_[*opt_sidx].elab->FindParamType(id.name))
          return *pt;
    }
    return search_pkgs(id.name, {}, probe_pt) ? found : std::nullopt;
  };

  // 4. MemberExpr struct-field access on constant unpacked/packed structs (`cfg.address`,
  //    `pkg::CFG.field`, `CLS::CFG.f`).
  if (std::holds_alternative<lang::MemberExpr>(e.node)) {
    if (auto leaf_agg = TryEvalAggregateMember(e, opt_sidx, eff_fb); leaf_agg.has_value()) {
      if (const auto* lv = leaf_agg->AsLogic(); lv != nullptr)
        return *lv;
      if (const auto* dv = leaf_agg->AsDouble(); dv != nullptr)
        if (auto rounded = SafeRoundDoubleToI64(*dv); rounded.has_value())
          return Logic4::FromI64(32u, *rounded, true);
    }
    std::vector<std::string_view> rev_fields;
    const lang::Expr* root = &e;
    while (const auto* mem = std::get_if<lang::MemberExpr>(&root->node)) {
      if (!mem->base)
        break;
      rev_fields.push_back(mem->member);
      root = mem->base.get();
    }
    if (!rev_fields.empty() && root) {
      std::optional<lang::ResolvedType> root_rt;
      if (const auto* rid = std::get_if<lang::IdentExpr>(&root->node))
        root_rt = resolve_param_type(*rid);
      else if (const auto* rix = std::get_if<lang::IndexExpr>(&root->node); rix && rix->base) {
        const lang::Expr* abase = rix->base.get();
        while (const auto* nix = abase ? std::get_if<lang::IndexExpr>(&abase->node) : nullptr) {
          abase = nix->base.get();
        }
        if (abase != nullptr) {
          if (const auto ca = LookupConstArrayParamForExpr(*abase, opt_sidx, eff_fb, current_pkg_ctx_);
              ca.has_value() && !ca->elem_type.struct_fields.empty()) {
            root_rt = ca->elem_type;
          } else if (const auto* bid = std::get_if<lang::IdentExpr>(&abase->node)) {
            root_rt = resolve_param_type(*bid);
          }
        }
      } else if (const auto* rc = std::get_if<lang::CastExpr>(&root->node)) {
        if (rc->target_data_type)
          root_rt = ResolveDataTypeFull(*rc->target_data_type, opt_sidx);
        else if (!rc->target_type.empty())
          root_rt = ResolveDataTypeFull(lang::DataType{.kind = lang::BaseTypeKind::kNamed,
                                                       .type_name = rc->target_type,
                                                       .package_name = rc->package_scope},
                                        opt_sidx);
      }
      if (root_rt && !root_rt->struct_fields.empty()) {
        const auto* cur = &root_rt->struct_fields;
        const lang::ResolvedStructField* leaf = nullptr;
        uint32_t total_lsb = 0u;
        for (auto it = rev_fields.rbegin(); it != rev_fields.rend(); ++it) {
          leaf = nullptr;
          for (const auto& sf : *cur)
            if (sf.name == *it) {
              leaf = &sf, total_lsb += sf.lsb_offset, cur = &sf.sub_fields;
              break;
            }
          if (!leaf)
            break;
        }
        if (leaf && leaf->width > 0u)
          if (auto base_lv = EvalStaticLogic(*root, sidx, fb)) {
            Logic4 out = Logic4::Zero(leaf->width, leaf->is_signed);
            for (uint32_t b = 0u; b < leaf->width && (total_lsb + b) < base_lv->Width(); ++b)
              out.SetBit(b, base_lv->Bit(total_lsb + b));
            return out;
          }
      }
    }
  }

  // 5. CallExpr: bit-vector sysfuncs, fixed `$bits(...)`, and bounded pure constant functions.
  const auto* call = std::get_if<lang::CallExpr>(&e.node);
  const auto* cid =
      (call && call->callee) ? std::get_if<lang::IdentExpr>(&call->callee->node) : nullptr;
  if (!cid)
    return std::nullopt;

  // 5a. Bit-vector & real-to-int system functions.
  if (auto sf = EvalStaticBitVecSysFunc(*call, *cid, sidx, fb))
    return sf;
  if (cid->package_scope.empty() && cid->scope_chain.empty()) {
    // 5b. Fixed `$bits(...)`: unpacked dims, `scope_chain`, class fields, class/pkg params.
    if (cid->name == "$bits" && call->args.size() == 1u && call->args[0]) {
      auto range_mult = [&](const lang::CompactVector<lang::RangeDim>& udims) {
        constexpr uint64_t kCap = uint64_t{1} << 30u;
        uint64_t mult = 1u;
        for (const lang::RangeDim& ud : udims) {
          if (ud.kind == lang::RangeDim::Kind::kSize && ud.msb) {
            if (auto sz = EvalStaticI64(*ud.msb, sidx, fb); sz && *sz > 0) {
              const uint64_t c = std::min<uint64_t>(static_cast<uint64_t>(*sz), kCap);
              mult = std::min<uint64_t>(mult * c, kCap);
            }
          } else if (ud.kind == lang::RangeDim::Kind::kRange && ud.msb && ud.lsb) {
            if (auto hi = EvalStaticI64(*ud.msb, sidx, fb), lo = EvalStaticI64(*ud.lsb, sidx, fb);
                hi && lo) {
              const uint64_t diff =
                  (*hi >= *lo ? static_cast<uint64_t>(*hi) - static_cast<uint64_t>(*lo)
                              : static_cast<uint64_t>(*lo) - static_cast<uint64_t>(*hi));
              const uint64_t c = (diff >= kCap) ? kCap : (diff + 1u);
              mult = std::min<uint64_t>(mult * c, kCap);
            }
          }
        }
        return mult;
      };
      auto total_bits = [&](const lang::ResolvedType& rt, const lang::DataType* dt_ast) {
        uint64_t bits = std::max<uint32_t>(1u, rt.width);
        if (!rt.unpacked_dims.empty()) {
          for (const auto& ud : rt.unpacked_dims)
            if ((ud.kind == lang::RangeDim::Kind::kRange ||
                 ud.kind == lang::RangeDim::Kind::kSize) &&
                ud.count > 0u)
              bits = std::min<uint64_t>(bits * ud.count, uint64_t{1} << 30u);
        } else if (dt_ast) {
          if (const auto* u = LookupTypedefUnpackedDims(*dt_ast, opt_sidx))
            bits = std::min<uint64_t>(bits * range_mult(*u), uint64_t{1} << 30u);
        }
        return bits;
      };
      auto cls_member_bits = [&](ClassId start, const std::string& name,
                                 bool inst_fields) -> std::optional<uint64_t> {
        ClassId w = start;
        for (uint32_t d = 0u; d < 32u && w.IsValid(); ++d) {
          if (w.Index() < class_param_envs_.size()) {
            const auto& pe = class_param_envs_[w.Index()];
            if (const auto it = pe.type_params.find(name); it != pe.type_params.end())
              return total_bits(it->second, nullptr);
            if (const auto it = pe.typedefs.find(name); it != pe.typedefs.end())
              return total_bits(it->second, nullptr);
            if (const auto it = pe.val_params.find(name); it != pe.val_params.end())
              return it->second.Width();
            if (const auto it = pe.array_params.find(name); it != pe.array_params.end())
              return static_cast<uint64_t>(it->second.elems.size()) *
                     std::max<uint32_t>(1u, it->second.elem_type.width);
          }
          if (w.Index() < class_field_types_.size() &&
              (inst_fields || (w.Index() < design_.classes.size() &&
                               design_.classes[w.Index()].static_fields.contains(name))))
            if (const auto ft = class_field_types_[w.Index()].find(name);
                ft != class_field_types_[w.Index()].end())
              return total_bits(ft->second, nullptr);
          if (w.Index() < design_.classes.size()) {
            const auto& cdef = design_.classes[w.Index()];
            if (inst_fields)
              if (const auto fit = cdef.field_index.find(name); fit != cdef.field_index.end()) {
                const auto& fm = cdef.fields[fit->second];
                return fm.fixed_array_size > 0u ? static_cast<uint64_t>(fm.fixed_array_size) *
                                                      std::max<uint32_t>(1u, fm.elem_width)
                                                : fm.width;
              }
            if (const auto sit = cdef.static_fields.find(name); sit != cdef.static_fields.end())
              return design_.signals[sit->second.Index()].width;
          }
          if (w.Index() < class_ast_by_id_.size() && class_ast_by_id_[w.Index()])
            for (const lang::VarDecl& f : class_ast_by_id_[w.Index()]->fields)
              if (f.name == name && (inst_fields || f.is_static)) {
                const ScopedClassCtx cg(current_class_, w);
                const ScopedPkgCtx pg(current_pkg_ctx_, (w.Index() < class_pkg_by_id_.size())
                                                            ? class_pkg_by_id_[w.Index()]
                                                            : std::string{});
                return std::min<uint64_t>(
                    total_bits(ResolveDataTypeFull(f.type, opt_sidx), &f.type) *
                        range_mult(f.unpacked_dims),
                    uint64_t{1} << 30u);
              }
          w = (w.Index() < design_.classes.size()) ? design_.classes[w.Index()].base_class
                                                   : ClassId::Invalid();
        }
        return std::nullopt;
      };
      const lang::Expr& arg = *call->args[0];
      if (const auto* ta = std::get_if<lang::TypeArgExpr>(&arg.node); ta && ta->type)
        return Logic4::FromU64(
            32u, total_bits(ResolveDataTypeFull(*ta->type, opt_sidx), ta->type.get()), true);
      if (const auto* aid = std::get_if<lang::IdentExpr>(&arg.node)) {
        if (!aid->scope_chain.empty() || !aid->package_scope.empty()) {
          if (const auto scid = ResolveScopedClassTarget(*aid, opt_sidx))
            if (auto b = cls_member_bits(*scid, aid->name, false))
              return Logic4::FromU64(32u, *b, true);
          lang::DataType ndt;
          ndt.kind = lang::BaseTypeKind::kNamed;
          ndt.type_name = aid->name;
          ndt.package_name =
              !aid->package_scope.empty() ? aid->package_scope : aid->scope_chain.back().name;
          const lang::ResolvedType rt = ResolveAstTypeQuick(ndt, opt_sidx);
          if (rt.kind != lang::BaseTypeKind::kNamed || !rt.struct_fields.empty() ||
              !rt.enum_members.empty())
            return Logic4::FromU64(32u, total_bits(rt, &ndt), true);
        } else {
          if (eff_fb) {
            if (const auto it = eff_fb->local_val_params.find(aid->name);
                it != eff_fb->local_val_params.end())
              return Logic4::FromU64(32u, it->second.Width(), true);
            if (const auto it = eff_fb->local_array_params.find(aid->name);
                it != eff_fb->local_array_params.end())
              return Logic4::FromU64(32u,
                                     static_cast<uint64_t>(it->second.elems.size()) *
                                         std::max<uint32_t>(1u, it->second.elem_type.width),
                                     true);
            if (const auto it = eff_fb->slot_by_name.find(aid->name);
                it != eff_fb->slot_by_name.end()) {
              const auto& lm = (*eff_fb->slots)[it->second];
              return Logic4::FromU64(32u,
                                     lm.fixed_array_size > 0u
                                         ? static_cast<uint64_t>(lm.fixed_array_size) *
                                               std::max<uint32_t>(1u, lm.hvl_elem_width)
                                         : lm.width,
                                     true);
            }
          }
          if (const auto bit = block_typedefs_.find(aid->name); bit != block_typedefs_.end())
            return Logic4::FromU64(32u, total_bits(bit->second, nullptr), true);
          if (current_class_.IsValid()) {
            if (auto b = cls_member_bits(current_class_, aid->name, true))
              return Logic4::FromU64(32u, *b, true);
            std::optional<uint64_t> enc_b;
            if (ForEachEnclosingClass(current_class_, [&](ClassId enc) {
                  return (enc_b = cls_member_bits(enc, aid->name, false)).has_value();
                }))
              return Logic4::FromU64(32u, *enc_b, true);
          }
          lang::DataType ndt;
          ndt.kind = lang::BaseTypeKind::kNamed;
          ndt.type_name = aid->name;
          const lang::ResolvedType rt = ResolveDataTypeFull(ndt, opt_sidx);
          if (rt.kind != lang::BaseTypeKind::kNamed || !rt.struct_fields.empty() ||
              !rt.enum_members.empty())
            return Logic4::FromU64(32u, total_bits(rt, &ndt), true);
          if (opt_sidx && eff_pkg.empty())
            if (const auto arr_id = LookupScopeArray(*opt_sidx, aid->name)) {
              const auto& a = design_.arrays[arr_id->Index()];
              return Logic4::FromU64(32u, static_cast<uint64_t>(a.total_elems) * a.elem_width,
                                     true);
            }
        }
        if (auto lv = EvalStaticLogic(arg, sidx, fb))
          return Logic4::FromU64(32u, lv->Width(), true);
        // Check unpacked array/aggregate params (whose `param_types` store element type only).
        auto agg_bits = [&](const lang::AggregateConstValue& agg,
                            const lang::ResolvedType* elem_pt) -> uint64_t {
          auto count_leaves = [](auto&& self, const lang::AggregateConstValue& a,
                                 uint32_t dep) -> uint64_t {
            if (dep > 16u)
              return 0u;
            if (const auto* arr = a.AsArray()) {
              uint64_t n = 0u;
              for (const auto& el : arr->elements)
                n += self(self, el, dep + 1u);
              return n;
            }
            return 1u;
          };
          const uint64_t cnt = count_leaves(count_leaves, agg, 0u);
          const uint64_t ew = (elem_pt && elem_pt->width > 0u) ? elem_pt->width : 32u;
          return cnt * ew;
        };
        if (const auto* ca = LookupClassConstArrayParam(*aid, opt_sidx, eff_fb))
          return Logic4::FromU64(
              32u,
              static_cast<uint64_t>(ca->elems.size()) * std::max<uint32_t>(1u, ca->elem_type.width),
              true);
        if (opt_sidx && eff_pkg.empty() && aid->package_scope.empty() && aid->scope_chain.empty()) {
          if (const auto* av = LookupScopeArrayParam(*opt_sidx, aid->name); av && !av->empty()) {
            const auto* lv0 = std::get_if<Logic4>(&(*av)[0]);
            const uint32_t ew = (lv0 && lv0->Width() > 0u) ? lv0->Width() : 32u;
            return Logic4::FromU64(32u, static_cast<uint64_t>(av->size()) * ew, true);
          }
          if (active_gen_ctx_ != nullptr) {
            if (const auto it = active_gen_ctx_->aggregate_params.find(aid->name);
                it != active_gen_ctx_->aggregate_params.end() && it->second) {
              const auto tit = active_gen_ctx_->param_types.find(aid->name);
              const lang::ResolvedType* ept =
                  (tit != active_gen_ctx_->param_types.end()) ? &tit->second : nullptr;
              return Logic4::FromU64(32u, agg_bits(*it->second, ept), true);
            }
          }
          if (scopes_[*opt_sidx].elab)
            if (const auto* ap = scopes_[*opt_sidx].elab->FindAggregateParam(aid->name); ap && *ap)
              return Logic4::FromU64(
                  32u, agg_bits(**ap, scopes_[*opt_sidx].elab->FindParamType(aid->name)), true);
        }
        std::optional<uint64_t> pkg_agg_b;
        auto probe_pkg_agg = [&](const std::string& p) -> bool {
          if (p == "$unit" && elab_.unit_scope) {
            if (const auto it = elab_.unit_scope->aggregate_params.find(aid->name);
                it != elab_.unit_scope->aggregate_params.end() && it->second) {
              const auto tit = elab_.unit_scope->param_types.find(aid->name);
              const lang::ResolvedType* ept =
                  (tit != elab_.unit_scope->param_types.end()) ? &tit->second : nullptr;
              return pkg_agg_b = agg_bits(*it->second, ept), true;
            }
            if (const auto it = elab_.unit_scope->array_params.find(aid->name);
                it != elab_.unit_scope->array_params.end() && !it->second.empty()) {
              const auto* lv0 = std::get_if<Logic4>(&it->second[0]);
              const uint32_t ew = (lv0 && lv0->Width() > 0u) ? lv0->Width() : 32u;
              return pkg_agg_b = static_cast<uint64_t>(it->second.size()) * ew, true;
            }
            return false;
          }
          if (const auto pit = elab_.package_aggregate_params.find(p);
              pit != elab_.package_aggregate_params.end())
            if (const auto it = pit->second.find(aid->name);
                it != pit->second.end() && it->second) {
              const lang::ResolvedType* ept = nullptr;
              if (const auto pt = elab_.package_param_types.find(p);
                  pt != elab_.package_param_types.end())
                if (const auto tit = pt->second.find(aid->name); tit != pt->second.end())
                  ept = &tit->second;
              return pkg_agg_b = agg_bits(*it->second, ept), true;
            }
          return false;
        };
        if (search_pkgs(aid->name, aid->package_scope, probe_pkg_agg) && pkg_agg_b &&
            *pkg_agg_b > 0u)
          return Logic4::FromU64(32u, *pkg_agg_b, true);
        if (auto prt = resolve_param_type(*aid); prt && prt->width > 0u)
          return Logic4::FromU64(32u, total_bits(*prt, nullptr), true);
      }
      if (auto lv = EvalStaticLogic(arg, sidx, fb))
        return Logic4::FromU64(32u, lv->Width(), true);
      return Logic4::FromU64(32u, InferAstExprWidth(arg, sidx, fb), true);
    }
  }

  // 5c. Bounded pure constant-function evaluation (`pkg::calc_mask(...)`, `Cls::fn(...)`).
  return EvalPureConstFuncCall(*call, *cid, sidx, fb);
}

}  // namespace svpp::frontend::detail
