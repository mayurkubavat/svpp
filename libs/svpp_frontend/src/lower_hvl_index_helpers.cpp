/**
 * @file lower_hvl_index_helpers.cpp
 * @brief Nested HVL index lvalue lowering and indexed class-handle type resolution, including
 *        instance-accessed and class-scoped static multi-dimensional HVL arrays with IEEE
 *        1800-2023 §8.18 visibility checks.
 */
#include <algorithm>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

void PatchNestedHvlReadKinds(ir::IrExpr* expr, const std::vector<ir::HvlKind>& peeled_kinds,
                             ir::HvlKind leaf_kind);

ir::HvlKind RangeDimKindToHvlKind(lang::RangeDim::Kind k) noexcept {
  if (k == lang::RangeDim::Kind::kQueue) return ir::HvlKind::kQueue;
  if (k == lang::RangeDim::Kind::kAssociative) return ir::HvlKind::kAssocArray;
  return ir::HvlKind::kDynArray;
}

bool CollectEnclosingLocalVarsForExpr(const lang::Stmt* stmt, const lang::IndexExpr* target,
                                      std::vector<const lang::VarDecl*>& out) {
  if (stmt == nullptr || target == nullptr) return false;
  auto ehas = [&](auto&& self, const lang::Expr* e) -> bool {
    if (e == nullptr) return false;
    return std::visit(
        [&](const auto& n) -> bool {
          using T = std::decay_t<decltype(n)>;
          if constexpr (std::is_same_v<T, lang::IndexExpr>)
            return (&n == target) || self(self, n.base.get()) || self(self, n.index.get());
          else if constexpr (std::is_same_v<T, lang::MemberExpr>) return self(self, n.base.get());
          else if constexpr (std::is_same_v<T, lang::SliceExpr>)
            return self(self, n.base.get()) || self(self, n.lhs.get()) || self(self, n.rhs.get());
          else if constexpr (std::is_same_v<T, lang::UnaryExpr>) return self(self, n.operand.get());
          else if constexpr (std::is_same_v<T, lang::BinaryExpr> ||
                             std::is_same_v<T, lang::AssignExpr>)
            return self(self, n.lhs.get()) || self(self, n.rhs.get());
          else if constexpr (std::is_same_v<T, lang::TernaryExpr>)
            return self(self, n.cond.get()) || self(self, n.then_expr.get()) ||
                   self(self, n.else_expr.get());
          else if constexpr (std::is_same_v<T, lang::CastExpr>)
            return self(self, n.operand.get()) || self(self, n.width_expr.get());
          else if constexpr (std::is_same_v<T, lang::ConcatExpr> ||
                             std::is_same_v<T, lang::StreamExpr>)
            return std::ranges::any_of(n.elements,
                                       [&](const auto& el) { return self(self, el.get()); });
          else if constexpr (std::is_same_v<T, lang::ReplicateExpr>)
            return self(self, n.count.get()) ||
                   std::ranges::any_of(n.elements,
                                       [&](const auto& el) { return self(self, el.get()); });
          else if constexpr (std::is_same_v<T, lang::CallExpr>)
            return self(self, n.callee.get()) || self(self, n.array_with_expr.get()) ||
                   std::ranges::any_of(n.args, [&](const auto& a) { return self(self, a.get()); });
          else
            return false;
        },
        e->node);
  };
  auto rec = [&](const lang::Stmt* s) { return CollectEnclosingLocalVarsForExpr(s, target, out); };
  auto visit_scoped = [&](const auto& vars, const auto& children) {
    const size_t saved = out.size();
    for (const lang::VarDecl& vd : vars) {
      if (ehas(ehas, vd.init.get())) return true;
      out.push_back(&vd);
    }
    if (std::ranges::any_of(children, [&](const auto& c) { return rec(c.get()); })) return true;
    out.resize(saved);
    return false;
  };
  return std::visit(
      [&](const auto& n) -> bool {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, lang::BlockStmt>)
          return visit_scoped(n.local_vars, n.stmts);
        else if constexpr (std::is_same_v<T, lang::ForkStmt>)
          return visit_scoped(n.locals, n.branches);
        else if constexpr (std::is_same_v<T, lang::AssignStmt> ||
                           std::is_same_v<T, lang::ForceReleaseStmt>)
          return ehas(ehas, n.lhs.get()) || ehas(ehas, n.rhs.get());
        else if constexpr (std::is_same_v<T, lang::ExprStmt>)
          return ehas(ehas, n.expr.get());
        else if constexpr (std::is_same_v<T, lang::ReturnStmt>)
          return ehas(ehas, n.value.get());
        else if constexpr (std::is_same_v<T, lang::IfStmt>)
          return ehas(ehas, n.cond.get()) || rec(n.then_branch.get()) || rec(n.else_branch.get());
        else if constexpr (std::is_same_v<T, lang::CaseStmt>)
          return ehas(ehas, n.selector.get()) ||
                 std::ranges::any_of(n.items, [&](const auto& ci) {
                   return std::ranges::any_of(
                              ci.patterns, [&](const auto& p) { return ehas(ehas, p.get()); }) ||
                          rec(ci.body.get());
                 });
        else if constexpr (std::is_same_v<T, lang::ForStmt>) {
          const size_t saved = out.size();
          for (const lang::VarDecl& iv : n.init_vars) {
            if (ehas(ehas, iv.init.get())) return true;
            out.push_back(&iv);
          }
          if (ehas(ehas, n.cond.get()) ||
              std::ranges::any_of(n.init_stmts, [&](const auto& s) { return rec(s.get()); }) ||
              std::ranges::any_of(n.step_stmts, [&](const auto& s) { return rec(s.get()); }) ||
              rec(n.body.get()))
            return true;
          out.resize(saved);
          return false;
        } else if constexpr (std::is_same_v<T, lang::WhileStmt> ||
                             std::is_same_v<T, lang::WaitStmt>)
          return ehas(ehas, n.cond.get()) || rec(n.body.get());
        else if constexpr (std::is_same_v<T, lang::ForeachStmt>)
          return ehas(ehas, n.array_expr.get()) || rec(n.body.get());
        else if constexpr (std::is_same_v<T, lang::RepeatStmt>)
          return ehas(ehas, n.count.get()) || rec(n.body.get());
        else if constexpr (std::is_same_v<T, lang::ForeverStmt> ||
                           std::is_same_v<T, lang::DelayStmt> ||
                           std::is_same_v<T, lang::EventCtrlStmt> ||
                           std::is_same_v<T, lang::CycleDelayStmt>)
          return rec(n.body.get());
        else if constexpr (std::is_same_v<T, lang::ImmediateAssertStmt>)
          return ehas(ehas, n.cond.get()) || rec(n.pass_stmt.get()) || rec(n.fail_stmt.get());
        else if constexpr (std::is_same_v<T, lang::ExpectStmt> ||
                           std::is_same_v<T, lang::WaitOrderStmt>)
          return rec(n.pass_stmt.get()) || rec(n.fail_stmt.get());
        else
          return false;
      },
      stmt->node);
}

const ir::SimClassDef* Lowerer::ResolveIndexExprClassDef(const lang::IndexExpr& idx,
                                                         std::optional<size_t> sidx,
                                                         const LocalFrameBuilder* fb) const {
  auto cls_by_id = [&](ClassId cid) -> const ir::SimClassDef* {
    return (cid.IsValid() && cid.Index() < design_.classes.size()) ? &design_.classes[cid.Index()]
                                                                   : nullptr;
  };
  auto resolve_elem = [&](ir::HvlKind hk, ClassId cid) -> const ir::SimClassDef* {
    return (hk == ir::HvlKind::kQueue || hk == ir::HvlKind::kDynArray ||
            hk == ir::HvlKind::kAssocArray)
               ? cls_by_id(cid)
               : nullptr;
  };
  auto resolve_sim_arr = [&](ArrayId aid, size_t depth) -> const ir::SimClassDef* {
    if (!aid.IsValid() || aid.Index() >= design_.arrays.size()) {
      return nullptr;
    }
    const ir::SimArray& arr = design_.arrays[aid.Index()];
    if (depth != arr.dims.size() || arr.hvl_elem_kind != ir::HvlKind::kClassObject) {
      return nullptr;
    }
    const lang::ResolvedType* elem = FindArrayElemType(aid);
    if (elem == nullptr) {
      if (const auto pit = pkg_array_elem_types_.find(aid.raw);
          pit != pkg_array_elem_types_.end()) {
        elem = pit->second;
      }
    }
    if (const auto cit = ResolveArrayElemClassId(aid, elem, sidx); cit.has_value()) {
      return cls_by_id(*cit);
    }
    return nullptr;
  };

  size_t depth = 1u;
  const lang::Expr* base = idx.base.get();
  while (const auto* inner = base ? std::get_if<lang::IndexExpr>(&base->node) : nullptr) {
    if (!inner->base) {
      break;
    }
    ++depth;
    base = inner->base.get();
  }
  if (base == nullptr) {
    return nullptr;
  }

  auto sig_dim_count = [&](SignalId sid, const ir::SimSignal& s) -> size_t {
    if (const auto it = sig_unpacked_dim_count_.find(sid.raw);
        it != sig_unpacked_dim_count_.end() && it->second > 0u) {
      return it->second;
    }
    return IsContainerHvlKind(s.hvl_elem_kind) ? 2u : 1u;
  };
  if (const auto* id = std::get_if<lang::IdentExpr>(&base->node); id != nullptr) {
    const bool unqual = id->scope_chain.empty() && id->package_scope.empty();
    if (unqual && fb != nullptr) {
      if (const auto it = fb->slot_by_name.find(id->name); it != fb->slot_by_name.end()) {
        const auto& lm = (*fb->slots)[it->second];
        const auto dit = fb->slot_unpacked_dims.find(it->second);
        const size_t nd =
            (dit != fb->slot_unpacked_dims.end() && dit->second > 0u) ? dit->second : 1u;
        return (depth == nd) ? resolve_elem(lm.hvl_kind, lm.class_id) : nullptr;
      }
      if (const auto stit = fb->static_signals.find(id->name); stit != fb->static_signals.end()) {
        const ir::SimSignal& s = design_.signals[stit->second.Index()];
        return (depth == sig_dim_count(stit->second, s)) ? resolve_elem(s.hvl_kind, s.class_id)
                                                         : nullptr;
      }
      if (const auto sait = fb->static_arrays.find(id->name); sait != fb->static_arrays.end()) {
        return resolve_sim_arr(sait->second, depth);
      }
    }
    if (unqual && current_class_.IsValid()) {
      const ir::SimClassDef& cur = design_.classes[current_class_.Index()];
      if (const auto fit = cur.field_index.find(id->name); fit != cur.field_index.end()) {
        const auto& fm = cur.fields[fit->second];
        const size_t nd = fm.unpacked_dims.empty() ? 1u : fm.unpacked_dims.size();
        return (depth == nd) ? resolve_elem(fm.hvl_kind, fm.class_id) : nullptr;
      }
      if (const auto sfit = cur.static_fields.find(id->name); sfit != cur.static_fields.end()) {
        const ir::SimSignal& s = design_.signals[sfit->second.Index()];
        return (depth == sig_dim_count(sfit->second, s)) ? resolve_elem(s.hvl_kind, s.class_id)
                                                         : nullptr;
      }
    }
    if (!unqual) {
      if (const auto ssid = LookupScopedStaticHvlSignal(*id, sidx); ssid.has_value()) {
        const ir::SimSignal& s = design_.signals[ssid->Index()];
        return (depth == sig_dim_count(*ssid, s)) ? resolve_elem(s.hvl_kind, s.class_id) : nullptr;
      }
    }
    if (unqual && sidx.has_value()) {
      if (const auto aid = LookupFrameArray(*sidx, id->name, fb); aid.has_value()) {
        return resolve_sim_arr(*aid, depth);
      }
      if (const auto sid = LookupScopeSignal(*sidx, id->name); sid.has_value()) {
        const ir::SimSignal& s = design_.signals[sid->Index()];
        return (depth == sig_dim_count(*sid, s)) ? resolve_elem(s.hvl_kind, s.class_id) : nullptr;
      }
    }
    if (!HasInnerNonPackageBinding(*id, sidx, fb)) {
      if (const auto paid = LookupPackageArray(*id, sidx, fb); paid.has_value()) {
        return resolve_sim_arr(*paid, depth);
      }
      if (const auto psid = LookupPackageGlobalSignal(*id, sidx, fb, base->loc); psid.has_value()) {
        const ir::SimSignal& s = design_.signals[psid->Index()];
        return (depth == sig_dim_count(*psid, s)) ? resolve_elem(s.hvl_kind, s.class_id) : nullptr;
      }
    }
  } else if (const auto* mem = std::get_if<lang::MemberExpr>(&base->node);
             mem != nullptr && mem->base != nullptr) {
    const ir::SimClassDef* base_cls = ResolveExprClassDef(*mem->base, sidx, fb);
    if (base_cls == nullptr) {
      base_cls = InferClassDefOfExpr(*mem->base, sidx, fb);
    }
    if (base_cls != nullptr) {
      if (const auto fit = base_cls->field_index.find(mem->member);
          fit != base_cls->field_index.end()) {
        const auto& fm = base_cls->fields[fit->second];
        const size_t nd = fm.unpacked_dims.empty() ? 1u : fm.unpacked_dims.size();
        if (depth == nd) {
          if (const auto* c = resolve_elem(fm.hvl_kind, fm.class_id)) return c;
        }
      }
      if (const auto sfit = base_cls->static_fields.find(mem->member);
          sfit != base_cls->static_fields.end() && sfit->second.IsValid() &&
          sfit->second.Index() < design_.signals.size()) {
        const ir::SimSignal& s = design_.signals[sfit->second.Index()];
        if (depth == sig_dim_count(sfit->second, s)) {
          if (const auto* c = resolve_elem(s.hvl_kind, s.class_id)) return c;
        }
      }
    }
    if (auto chain = TryResolveStructMemberChain(*base, sidx, fb);
        chain.has_value() && chain->leaf_field != nullptr &&
        !chain->leaf_field->unpacked_dims.empty() &&
        depth == chain->leaf_field->unpacked_dims.size()) {
      StructArrayIndexHop hop{.field = chain->leaf_field};
      hop.indices.resize(depth, nullptr);
      chain->index_hops.push_back(std::move(hop));
      chain->width = chain->leaf_field->packed_elem_width;
      if (const StructLeafHandleInfo lh = ResolveStructChainLeafHandle(*base, *chain, sidx, fb);
          lh.hvl_kind == ir::HvlKind::kClassObject && lh.class_id.IsValid()) {
        return cls_by_id(lh.class_id);
      }
    }
  }
  return nullptr;
}

std::optional<Result<ir::IrLvalue>> Lowerer::TryLowerNestedHvlIndexLval(const lang::IndexExpr& ix,
                                                                        std::optional<size_t> sidx,
                                                                        LocalFrameBuilder* fb,
                                                                        SourceLoc loc) {
  if (!ix.base || !std::holds_alternative<lang::IndexExpr>(ix.base->node))
    return std::nullopt;
  size_t depth = 1u;
  const lang::Expr* root_e = ix.base.get();
  while (const auto* nix = root_e ? std::get_if<lang::IndexExpr>(&root_e->node) : nullptr) {
    if (!nix->base)
      break;
    ++depth;
    root_e = nix->base.get();
  }
  const auto* oid = root_e ? std::get_if<lang::IdentExpr>(&root_e->node) : nullptr;
  const auto* omem = root_e ? std::get_if<lang::MemberExpr>(&root_e->node) : nullptr;
  if (!oid && !(omem && omem->base != nullptr)) return std::nullopt;
  const bool unqual = oid != nullptr && oid->scope_chain.empty() && oid->package_scope.empty();
  ir::HvlKind nested_hk = ir::HvlKind::kNone, next_hk = ir::HvlKind::kNone;
  std::vector<ir::HvlKind> peeled_kinds;
  size_t total_udims = 0u;
  uint32_t ew = 32u;
  bool esg = true, e4 = false, estr = false, ereal = false, found = false;
  ClassId cid = ClassId::Invalid();
  auto from_meta = [&](const auto& m) {
    nested_hk = next_hk = m.hvl_elem_kind, ew = m.hvl_elem_width, esg = m.hvl_elem_signed;
    e4 = m.hvl_elem_four_state, estr = m.hvl_elem_is_string, ereal = m.hvl_elem_is_real;
    cid = m.class_id, found = true;
  };
  auto apply_dim_seq = [&](const lang::CompactVector<lang::RangeDim>* vd,
                           const lang::CompactVector<lang::RangeDim>* td,
                           const lang::ResolvedType* rt) {
    const size_t nv = vd ? vd->size() : 0u;
    const size_t nt_ast = td ? td->size() : 0u;
    const bool use_rt = (rt && rt->unpacked_dims.size() > nt_ast);
    const size_t nt = use_rt ? rt->unpacked_dims.size() : nt_ast;
    const size_t tot = nv + nt;
    if (tot == 0u) return;
    total_udims = std::max(total_udims, tot);
    auto kind_at = [&](size_t idx) -> ir::HvlKind {
      if (idx < nv) return RangeDimKindToHvlKind((*vd)[idx].kind);
      return use_rt ? RangeDimKindToHvlKind(rt->unpacked_dims[idx - nv].kind)
                    : RangeDimKindToHvlKind((*td)[idx - nv].kind);
    };
    peeled_kinds.clear();
    for (size_t i = 0u; i + 1u < depth && i < tot; ++i) peeled_kinds.push_back(kind_at(i));
    if (depth <= tot) nested_hk = kind_at(depth - 1u);
    if (depth < tot) next_hk = kind_at(depth);
  };
  auto find_local_decl = [&](const lang::CompactVector<lang::RangeDim>*& vdims,
                             const lang::DataType*& vdt) {
    if (oid == nullptr) return;
    std::vector<const lang::VarDecl*> decls;
    auto scan = [&]() {
      for (auto it = decls.rbegin(); it != decls.rend(); ++it)
        if ((*it)->name == oid->name) {
          vdims = &(*it)->unpacked_dims, vdt = &(*it)->type;
          return true;
        }
      return false;
    };
    if (fb->subprogram != nullptr) {
      for (const auto& st : fb->subprogram->body)
        if (CollectEnclosingLocalVarsForExpr(st.get(), &ix, decls)) break;
      if (scan()) return;
      for (const auto& lv : fb->subprogram->local_vars)
        if (lv.name == oid->name) {
          vdims = &lv.unpacked_dims, vdt = &lv.type;
          return;
        }
      for (const auto& arg : fb->subprogram->args)
        if (arg.name == oid->name) {
          vdims = &arg.unpacked_dims, vdt = &arg.type;
          return;
        }
    } else if (sidx && scopes_[*sidx].elab) {
      for (const auto* proc : scopes_[*sidx].elab->Processes())
        if (proc && CollectEnclosingLocalVarsForExpr(proc->body.get(), &ix, decls)) break;
      scan();
    }
  };
  auto apply_local = [&](const std::unordered_map<std::string, lang::ResolvedType>& tmap) {
    if (oid == nullptr || total_udims < 2u) return;
    const lang::CompactVector<lang::RangeDim>* vdims = nullptr;
    const lang::DataType* vdt = nullptr;
    find_local_decl(vdims, vdt);
    const auto tit = tmap.find(oid->name);
    apply_dim_seq(vdims, vdt ? LookupTypedefUnpackedDims(*vdt, sidx) : nullptr,
                  tit != tmap.end() ? &tit->second : nullptr);
  };
  auto apply_cfd = [&](const std::vector<ir::ClassFieldDim>& ud) {
    if (ud.empty()) return;
    total_udims = std::max(total_udims, ud.size()), peeled_kinds.clear();
    for (size_t i = 0u; i + 1u < depth && i < ud.size(); ++i) peeled_kinds.push_back(ud[i].kind);
    if (depth <= ud.size()) nested_hk = ud[depth - 1u].kind;
    if (depth < ud.size()) next_hk = ud[depth].kind;
  };
  auto from_sig = [&](SignalId sid) {
    from_meta(design_.signals[sid.Index()]);
    if (const auto d = sig_unpacked_dim_count_.find(sid.raw); d != sig_unpacked_dim_count_.end())
      total_udims = d->second;
    if (const auto uit = design_.signal_unpacked_dims.find(sid.raw);
        uit != design_.signal_unpacked_dims.end())
      apply_cfd(uit->second);
  };

  if (omem != nullptr) {
    const ir::SimClassDef* cdef = ResolveExprClassDef(*omem->base, sidx, fb);
    if (cdef == nullptr) cdef = InferClassDefOfExpr(*omem->base, sidx, fb);
    if (cdef == nullptr || cdef->field_index.contains(omem->member)) return std::nullopt;
    const auto sfit = cdef->static_fields.find(omem->member);
    if (sfit == cdef->static_fields.end() || !sfit->second.IsValid() ||
        sfit->second.Index() >= design_.signals.size()) {
      return std::nullopt;
    }
    const bool via_this = std::holds_alternative<lang::ThisExpr>(omem->base->node);
    if (auto acc = CheckFieldWriteAccess(*cdef, omem->member, via_this, fb, loc); !acc.has_value())
      return Result<ir::IrLvalue>(std::unexpected(std::move(acc).error()));
    from_sig(sfit->second);
  }
  if (oid != nullptr) {
    if (unqual && fb) {
      if (const auto lit = fb->slot_by_name.find(oid->name); lit != fb->slot_by_name.end()) {
        const auto& lm = (*fb->slots)[lit->second];
        from_meta(lm);
        if (const auto d = fb->slot_unpacked_dims.find(lit->second);
            d != fb->slot_unpacked_dims.end())
          total_udims = d->second;
        if (!lm.unpacked_dims.empty()) apply_cfd(lm.unpacked_dims);
        else apply_local(fb->type_by_name);
      } else if (const auto stit = fb->static_signals.find(oid->name);
                 stit != fb->static_signals.end()) {
        from_sig(stit->second);
        if (const auto d = fb->static_sig_unpacked_dims.find(stit->second.raw);
            d != fb->static_sig_unpacked_dims.end())
          total_udims = std::max<size_t>(total_udims, d->second);
        if (!design_.signal_unpacked_dims.contains(stit->second.raw))
          apply_local(fb->static_types);
      }
    }
    if (unqual && !found && current_class_.IsValid() &&
        current_class_.Index() < design_.classes.size()) {
      const auto& cdef = design_.classes[current_class_.Index()];
      if (cdef.field_index.contains(oid->name)) return std::nullopt;
      if (const auto sf = cdef.static_fields.find(oid->name); sf != cdef.static_fields.end()) {
        if (auto acc = CheckFieldWriteAccess(cdef, oid->name, true, fb, loc); !acc.has_value())
          return Result<ir::IrLvalue>(std::unexpected(std::move(acc).error()));
        from_sig(sf->second);
      }
    }
    if (!unqual && !found) {
      if (auto cs = CheckClassScope(*oid, sidx, root_e->loc); !cs.has_value())
        return Result<ir::IrLvalue>(std::unexpected(std::move(cs).error()));
      if (const auto ssid = LookupScopedStaticHvlSignal(*oid, sidx); ssid.has_value()) {
        if (const auto scid = ResolveScopedClassTarget(*oid, sidx, root_e->loc);
            scid.has_value() && scid->Index() < design_.classes.size()) {
          if (auto acc = CheckFieldWriteAccess(design_.classes[scid->Index()], oid->name, false, fb,
                                               loc);
              !acc.has_value()) {
            return Result<ir::IrLvalue>(std::unexpected(std::move(acc).error()));
          }
        }
        from_sig(*ssid);
      }
    }
    if (unqual && !found && sidx) {
      if (const auto sid = LookupScopeSignal(*sidx, oid->name); sid.has_value()) {
        const auto& sig = design_.signals[sid->Index()];
        from_sig(*sid);
        if (scopes_[*sidx].elab && !design_.signal_unpacked_dims.contains(sid->raw))
          for (const auto& es : scopes_[*sidx].elab->Signals())
            if (es.name == sig.name) {
              const size_t n1 = es.unpacked_dims.size(), n2 = es.type.unpacked_dims.size(),
                           tot = n1 + n2;
              total_udims = std::max(total_udims, tot), peeled_kinds.clear();
              auto k_at = [&](size_t i) {
                return RangeDimKindToHvlKind(i < n1 ? es.unpacked_dims[i].kind
                                                    : es.type.unpacked_dims[i - n1].kind);
              };
              for (size_t i = 0u; i + 1u < depth && i < tot; ++i) peeled_kinds.push_back(k_at(i));
              if (depth <= tot) nested_hk = k_at(depth - 1u);
              if (depth < tot) next_hk = k_at(depth);
              break;
            }
      }
    }
    if (!found && !HasInnerNonPackageBinding(*oid, sidx, fb))
      if (const auto psid = LookupPackageGlobalSignal(*oid, sidx, fb, loc); psid.has_value()) {
        from_sig(*psid);
        if (!design_.signal_unpacked_dims.contains(psid->raw)) {
          const lang::CompactVector<lang::RangeDim>* pdims = nullptr;
          const lang::DataType* pdt = nullptr;
          std::string pkg_nm;
          if (const auto pvit = pkg_var_ast_types_.find(psid->raw);
              pvit != pkg_var_ast_types_.end()) {
            pdt = pvit->second.first, pkg_nm = pvit->second.second;
            if (const auto pdit = elab_.packages.find(pkg_nm);
                pdit != elab_.packages.end() && pdit->second)
              for (const auto& it : pdit->second->items)
                if (const auto* vd = std::get_if<lang::VarDecl>(&it.node);
                    vd && vd->name == oid->name) {
                  pdims = &vd->unpacked_dims;
                  break;
                }
          }
          const ScopedPkgCtx pg(current_pkg_ctx_, !pkg_nm.empty() ? pkg_nm : current_pkg_ctx_);
          apply_dim_seq(pdims, pdt ? LookupTypedefUnpackedDims(*pdt, std::nullopt) : nullptr,
                        FindPkgSignalType(*psid));
        }
      }
  }
  if (!found || !IsContainerHvlKind(nested_hk) ||
      !((total_udims > 0u) ? (depth <= total_udims) : (depth == 2u))) {
    return std::nullopt;
  }
  auto he = LowerExpr(*ix.base, sidx, fb, nullptr, current_pkg_ctx_);
  if (!he) return Result<ir::IrLvalue>(std::unexpected(std::move(he).error()));
  PatchNestedHvlReadKinds(he->get(), peeled_kinds, nested_hk);
  auto ke = LowerExpr(*ix.index, sidx, fb, nullptr, current_pkg_ctx_);
  if (!ke) return Result<ir::IrLvalue>(std::unexpected(std::move(ke).error()));
  const bool more = (total_udims > depth), is_str = (nested_hk == ir::HvlKind::kString);
  const bool is_cls = !more && !is_str && cid.IsValid(), is_estr = !more && !is_str && estr;
  const bool is_hdl = more || is_cls || is_estr;
  const ir::HvlKind out_hk =
      is_str ? ir::HvlKind::kNone
             : (more ? next_hk
                     : (is_estr ? ir::HvlKind::kString
                                : (is_cls ? ir::HvlKind::kClassObject : ir::HvlKind::kNone)));
  return Result<ir::IrLvalue>(ir::IrLvalue{
      .target = std::make_unique<ir::HvlIndexLval>(
          ir::HvlIndexLval{.handle_expr = std::move(*he),
                           .kind = nested_hk,
                           .elem_is_real = !is_str && !more && ereal,
                           .key_expr = std::move(*ke)}),
      .width = is_str ? 8u : (is_hdl ? 64u : ew),
      .is_signed = !(is_str || is_hdl) && esg,
      .four_state = !(is_str || is_hdl) && e4,
      .is_real = !is_str && !more && ereal,
      .hvl_kind = out_hk,
      .class_id = is_cls ? cid : ClassId::Invalid()});
}

std::optional<Result<Lowerer::InoutAssignBitRange>> Lowerer::ResolveInoutAssignBitRange(
    size_t sidx, const lang::Expr& lhs, SourceLoc loc) const {
  const ScopeContext& ctx = scopes_[sidx];
  auto eval_packed_idx_chain =
      [&](const lang::Expr& e, const lang::IdentExpr*& out_root,
          int64_t& out_lo, uint32_t& out_w, size_t& out_depth) -> std::optional<Status> {
    std::vector<const lang::Expr*> idxs;
    const lang::Expr* cur = &e;
    while (const auto* ix = std::get_if<lang::IndexExpr>(&cur->node)) {
      if (ix->base == nullptr || ix->index == nullptr) return std::nullopt;
      idxs.push_back(ix->index.get());
      cur = ix->base.get();
    }
    const auto* rid = std::get_if<lang::IdentExpr>(&cur->node);
    if (rid == nullptr || !rid->package_scope.empty() || !rid->scope_chain.empty())
      return std::nullopt;
    const auto ait = ctx.inout_aliases.find(rid->name);
    if (ait == ctx.inout_aliases.end()) return std::nullopt;
    std::ranges::reverse(idxs);
    out_root = rid;
    out_depth = idxs.size();
    const lang::ResolvedType* rt = ctx.FindDirectSignalType(rid->name);
    uint32_t total_w = 0u;
    for (const InoutSlice& sl : ait->second) total_w += sl.width;
    out_lo = 0;
    out_w = total_w;
    for (size_t d = 0u; d < idxs.size(); ++d) {
      auto idx_v = EvalStaticI64(*idxs[d], sidx);
      if (!idx_v.has_value()) {
        return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                           "non-constant bit index on inout port continuous assign",
                                           loc));
      }
      const OuterPackedDim dim = (rt != nullptr) ? OuterPackedDimFromType(*rt, d)
                                                 : OuterPackedDim{};
      const int64_t off =
          SafePackedConstBitLsb(*idx_v, dim.dim_lsb, dim.dim_descending, dim.elem_width);
      if (off < 0 || off + static_cast<int64_t>(dim.elem_width) > static_cast<int64_t>(out_w)) {
        return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                           "out-of-range bit index on inout port continuous assign",
                                           loc));
      }
      out_lo += off;
      out_w = dim.elem_width;
    }
    return OkStatus();
  };

  if (const auto* id = std::get_if<lang::IdentExpr>(&lhs.node); id != nullptr) {
    if (!ctx.inout_aliases.contains(id->name)) return std::nullopt;
    return Result<InoutAssignBitRange>(InoutAssignBitRange{.port_name = id->name});
  }
  if (const auto* sl = std::get_if<lang::SliceExpr>(&lhs.node); sl != nullptr && sl->base != nullptr) {
    const lang::IdentExpr* rid = nullptr;
    int64_t base_lo = 0;
    uint32_t base_w = 0u;
    size_t base_depth = 0u;
    auto base_st = eval_packed_idx_chain(*sl->base, rid, base_lo, base_w, base_depth);
    if (!base_st.has_value()) return std::nullopt;
    if (!base_st->has_value()) return Result<InoutAssignBitRange>(std::unexpected(base_st->error()));
    const lang::ResolvedType* rt = ctx.FindDirectSignalType(rid->name);
    const OuterPackedDim dim =
        (rt != nullptr) ? OuterPackedDimFromType(*rt, base_depth) : OuterPackedDim{};
    int64_t lo = 0, hi = 0;
    uint32_t span = 1u;
    if (sl->kind == lang::SliceKind::kConstRange) {
      auto hi_v = EvalStaticI64(*sl->lhs, sidx);
      auto lo_v = EvalStaticI64(*sl->rhs, sidx);
      if (!hi_v.has_value() || !lo_v.has_value()) {
        return Result<InoutAssignBitRange>(std::unexpected(Error::Make(
            ErrorCode::kElaboration, "non-constant slice on inout port continuous assign", loc)));
      }
      lo = std::min(*hi_v, *lo_v);
      hi = std::max(*hi_v, *lo_v);
      span = static_cast<uint32_t>(hi - lo + 1);
    } else {
      auto base_i = EvalStaticI64(*sl->lhs, sidx);
      auto wi = IndexedPartWidth(*sl->rhs, sidx);
      if (!base_i.has_value() || !wi.has_value()) {
        return Result<InoutAssignBitRange>(std::unexpected(Error::Make(
            ErrorCode::kElaboration, "non-constant slice on inout port continuous assign", loc)));
      }
      span = *wi;
      const int64_t sp = static_cast<int64_t>(span) - 1;
      lo = (sl->kind == lang::SliceKind::kIndexedPlus) ? *base_i : (*base_i - sp);
      hi = (sl->kind == lang::SliceKind::kIndexedPlus) ? (*base_i + sp) : *base_i;
    }
    const int64_t sel_idx = dim.dim_descending ? lo : hi;
    const int64_t off =
        SafePackedConstBitLsb(sel_idx, dim.dim_lsb, dim.dim_descending, dim.elem_width);
    const uint64_t w64 = static_cast<uint64_t>(span) * dim.elem_width;
    if (off < 0 || off + static_cast<int64_t>(w64) > static_cast<int64_t>(base_w)) {
      return Result<InoutAssignBitRange>(std::unexpected(Error::Make(
          ErrorCode::kElaboration, "out-of-range slice on inout port continuous assign", loc)));
    }
    return Result<InoutAssignBitRange>(InoutAssignBitRange{
        .port_name = rid->name,
        .rel_lo = static_cast<uint32_t>(base_lo + off),
        .width = static_cast<uint32_t>(w64)});
  }
  if (std::holds_alternative<lang::IndexExpr>(lhs.node)) {
    const lang::IdentExpr* rid = nullptr;
    int64_t rel_lo = 0;
    uint32_t w = 0u;
    size_t depth = 0u;
    auto st = eval_packed_idx_chain(lhs, rid, rel_lo, w, depth);
    if (!st.has_value()) return std::nullopt;
    if (!st->has_value()) return Result<InoutAssignBitRange>(std::unexpected(st->error()));
    return Result<InoutAssignBitRange>(InoutAssignBitRange{
        .port_name = rid->name, .rel_lo = static_cast<uint32_t>(rel_lo), .width = w});
  }
  if (std::holds_alternative<lang::MemberExpr>(lhs.node)) {
    const auto chain = TryResolveStructMemberChain(lhs, sidx, nullptr);
    if (!chain.has_value() || chain->root_expr == nullptr || !chain->index_hops.empty())
      return std::nullopt;
    const lang::IdentExpr* rid = nullptr;
    int64_t base_lo = 0;
    uint32_t base_w = 0u;
    size_t base_depth = 0u;
    auto base_st = eval_packed_idx_chain(*chain->root_expr, rid, base_lo, base_w, base_depth);
    if (!base_st.has_value()) return std::nullopt;
    if (!base_st->has_value()) return Result<InoutAssignBitRange>(std::unexpected(base_st->error()));
    if (chain->static_oob || chain->lsb_offset + chain->width > base_w) {
      return Result<InoutAssignBitRange>(std::unexpected(Error::Make(
          ErrorCode::kElaboration, "out-of-range struct field on inout port continuous assign",
          loc)));
    }
    return Result<InoutAssignBitRange>(InoutAssignBitRange{
        .port_name = rid->name,
        .rel_lo = static_cast<uint32_t>(base_lo + chain->lsb_offset),
        .width = chain->width});
  }
  return std::nullopt;
}

}  // namespace svpp::frontend::detail
