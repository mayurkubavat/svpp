/**
 * @file lower_array_foreach.cpp
 * @brief `foreach` loop lowering across fixed arrays, constant unpacked-array localparams,
 * HVL containers, associative arrays, class fields, and packed vectors (IEEE 1800-2023 §12.7.3).
 */
#include <fmt/format.h>

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

ir::IrExprPtr IndexLiteral(int64_t index, SourceLoc loc) {
  return std::make_unique<ir::IrExpr>(
      ir::IrExpr{.node = ir::ConstExpr{.value = Logic4::FromI64(32, index, true)}, .loc = loc});
}

bool IsPredefinedAtomType(lang::BaseTypeKind k) noexcept {
  return k == lang::BaseTypeKind::kByte || k == lang::BaseTypeKind::kShortint ||
         k == lang::BaseTypeKind::kInt || k == lang::BaseTypeKind::kLongint ||
         k == lang::BaseTypeKind::kInteger || k == lang::BaseTypeKind::kTime ||
         k == lang::BaseTypeKind::kReal || k == lang::BaseTypeKind::kString ||
         k == lang::BaseTypeKind::kChandle || k == lang::BaseTypeKind::kEvent ||
         k == lang::BaseTypeKind::kVirtualInterface || k == lang::BaseTypeKind::kVoid;
}

void AppendExplicitPackedBounds(const lang::ResolvedType* rt,
                                std::vector<std::pair<int64_t, int64_t>>& out) {
  if (rt == nullptr)
    return;
  if (!rt->packed_dims.empty()) {
    for (const auto& [msb, lsb] : rt->packed_dims)
      out.emplace_back(msb, lsb);
  } else if (!IsPredefinedAtomType(rt->kind) &&
             !(rt->kind == lang::BaseTypeKind::kNamed && !rt->is_packed &&
               rt->struct_fields.empty()) &&
             (rt->width > 1u || rt->msb != 0 || rt->lsb != 0)) {
    out.emplace_back(rt->msb, rt->lsb);
  }
}

void AppendStructFieldPackedBounds(const lang::ResolvedStructField& sf, size_t pskip,
                                   std::vector<std::pair<int64_t, int64_t>>& out) {
  const uint32_t ew =
      (!sf.unpacked_dims.empty() && sf.packed_elem_width > 0u) ? sf.packed_elem_width : sf.width;
  if (!sf.packed_dims.empty()) {
    for (size_t p = pskip; p < sf.packed_dims.size(); ++p)
      out.emplace_back(sf.packed_dims[p].first, sf.packed_dims[p].second);
    if (sf.is_packed && !sf.sub_fields.empty() && pskip <= sf.packed_dims.size()) {
      uint64_t prod = 1u;
      for (const auto& [hi, lo] : sf.packed_dims) {
        const uint64_t span =
            static_cast<uint64_t>((hi >= lo) ? (static_cast<int64_t>(hi) - lo)
                                             : (static_cast<int64_t>(lo) - hi)) + 1u;
        if (span == 0u || prod > static_cast<uint64_t>(ew) / span) { prod = 0u; break; }
        prod *= span;
      }
      if (prod > 0u && ew > prod && (ew % prod) == 0u)
        out.emplace_back(static_cast<int64_t>(ew / prod) - 1, 0);
    }
  } else if (sf.is_packed && !sf.is_real && !sf.is_void && !sf.is_string && pskip == 0u && ew > 1u)
    out.emplace_back(static_cast<int64_t>(ew) - 1, 0);
}

SignalId PeelSliceSignal(const ir::IrExpr* cur_ir, size_t depth) noexcept {
  for (size_t peeled = 0u; peeled < depth; ++peeled) {
    const auto* sl = cur_ir ? std::get_if<ir::SliceIrExpr>(&cur_ir->node) : nullptr;
    if (sl == nullptr || sl->base == nullptr)
      return SignalId::Invalid();
    cur_ir = sl->base.get();
  }
  const auto* sr = cur_ir ? std::get_if<ir::SignalReadExpr>(&cur_ir->node) : nullptr;
  return sr ? sr->signal : SignalId::Invalid();
}

bool CollectEnclosingLocalVars(const lang::Stmt* stmt, const lang::ForeachStmt* target,
                               std::vector<const lang::VarDecl*>& out) {
  if (stmt == nullptr)
    return false;
  auto visit_scoped = [&](const auto& vars, const auto& children) {
    const size_t saved = out.size();
    for (const lang::VarDecl& lv : vars)
      out.push_back(&lv);
    for (const lang::StmtPtr& s : children)
      if (CollectEnclosingLocalVars(s.get(), target, out))
        return true;
    out.resize(saved);
    return false;
  };
  return std::visit(
      [&](const auto& n) -> bool {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, lang::ForeachStmt>) {
          return (&n == target) || CollectEnclosingLocalVars(n.body.get(), target, out);
        } else if constexpr (std::is_same_v<T, lang::BlockStmt>) {
          return visit_scoped(n.local_vars, n.stmts);
        } else if constexpr (std::is_same_v<T, lang::ForkStmt>) {
          return visit_scoped(n.locals, n.branches);
        } else if constexpr (std::is_same_v<T, lang::IfStmt>) {
          return CollectEnclosingLocalVars(n.then_branch.get(), target, out) ||
                 CollectEnclosingLocalVars(n.else_branch.get(), target, out);
        } else if constexpr (std::is_same_v<T, lang::CaseStmt>) {
          return std::ranges::any_of(n.items, [&](const lang::CaseItem& ci) {
            return CollectEnclosingLocalVars(ci.body.get(), target, out);
          });
        } else if constexpr (std::is_same_v<T, lang::ForStmt>) {
          const size_t saved = out.size();
          for (const lang::VarDecl& iv : n.init_vars)
            out.push_back(&iv);
          if (CollectEnclosingLocalVars(n.body.get(), target, out))
            return true;
          out.resize(saved);
          return false;
        } else if constexpr (std::is_same_v<T, lang::WhileStmt> ||
                             std::is_same_v<T, lang::RepeatStmt> ||
                             std::is_same_v<T, lang::ForeverStmt> ||
                             std::is_same_v<T, lang::DelayStmt> ||
                             std::is_same_v<T, lang::EventCtrlStmt> ||
                             std::is_same_v<T, lang::WaitStmt> ||
                             std::is_same_v<T, lang::CycleDelayStmt>) {
          return CollectEnclosingLocalVars(n.body.get(), target, out);
        } else if constexpr (std::is_same_v<T, lang::ImmediateAssertStmt> ||
                             std::is_same_v<T, lang::ExpectStmt> ||
                             std::is_same_v<T, lang::WaitOrderStmt>) {
          return CollectEnclosingLocalVars(n.pass_stmt.get(), target, out) ||
                 CollectEnclosingLocalVars(n.fail_stmt.get(), target, out);
        } else {
          return false;
        }
      },
      stmt->node);
}

}  // namespace

Result<ir::IrStmtPtr> Lowerer::LowerForeachStmt(const lang::ForeachStmt& node,
                                                std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                                const std::string& pkg_ctx, SourceLoc loc) {
  if (node.array_expr == nullptr || node.loop_vars.empty() || fb == nullptr) {
    return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = ir::NopStmt{}, .loc = loc});
  }
  SVPP_RETURN_IF_ERROR(ValidateForeachTargetDims(node, sidx, fb, pkg_ctx, loc));
  size_t effective_ndims = node.loop_vars.size();
  while (effective_ndims > 0u && node.loop_vars[effective_ndims - 1u].empty()) {
    --effective_ndims;
  }
  if (effective_ndims == 0u) {
    return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = ir::NopStmt{}, .loc = loc});
  }
  struct FrameScopeGuard {
    LocalFrameBuilder* fb;
    decltype(fb->slot_by_name) slots;
    decltype(fb->type_by_name) types;
    bool active = true;
    void Restore() {
      if (active) {
        fb->slot_by_name = std::move(slots);
        fb->type_by_name = std::move(types);
        active = false;
      }
    }
    ~FrameScopeGuard() { Restore(); }
  };
  FrameScopeGuard frame_guard{fb, fb->slot_by_name, fb->type_by_name};

  auto mk_lv = [](uint32_t slot) {
    return ir::IrLvalue{.target = ir::LocalLval{.slot = slot, .width = 32, .is_signed = true},
                        .width = 32,
                        .is_signed = true};
  };
  auto mk_rd = [&](uint32_t slot) {
    return std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::LocalReadExpr{.slot = slot, .width = 32, .is_signed = true}, .loc = loc});
  };
  auto build_fixed_for = [&](uint32_t slot, int64_t left, int64_t right,
                             ir::IrStmtPtr inner_body) -> ir::IrStmtPtr {
    const bool asc = (left <= right);
    ir::ForIrStmt fs;
    fs.init.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
        .node = ir::AssignIrStmt{.lhs = mk_lv(slot), .rhs = IndexLiteral(left, loc)}, .loc = loc}));
    fs.cond = std::make_unique<ir::IrExpr>(
        ir::IrExpr{.node = ir::BinaryIrExpr{.op = asc ? ir::IrBinaryOp::kLe : ir::IrBinaryOp::kGe,
                                            .lhs = mk_rd(slot),
                                            .rhs = IndexLiteral(right, loc)},
                   .loc = loc});
    fs.step.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
        .node = ir::AssignIrStmt{.lhs = mk_lv(slot),
                                 .rhs = std::make_unique<ir::IrExpr>(ir::IrExpr{
                                     .node = ir::BinaryIrExpr{.op = asc ? ir::IrBinaryOp::kAdd
                                                                        : ir::IrBinaryOp::kSub,
                                                              .lhs = mk_rd(slot),
                                                              .rhs = IndexLiteral(1, loc)},
                                     .loc = loc})},
        .loc = loc}));
    fs.body = std::move(inner_body);
    return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(fs), .loc = loc});
  };
  auto build_index_for = [&](uint32_t slot, ir::IrExprPtr coll_e,
                             ir::IrStmtPtr inner_body) -> ir::IrStmtPtr {
    ir::ForIrStmt fs;
    fs.init.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
        .node = ir::AssignIrStmt{.lhs = mk_lv(slot), .rhs = IndexLiteral(0, loc)}, .loc = loc}));
    fs.cond = std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node =
            ir::BinaryIrExpr{
                .op = ir::IrBinaryOp::kLt,
                .lhs = mk_rd(slot),
                .rhs = std::make_unique<ir::IrExpr>(ir::IrExpr{
                    .node = std::make_unique<ir::HvlMethodCallIrExpr>(ir::HvlMethodCallIrExpr{
                        .receiver = std::move(coll_e), .method = "__foreach_size"}),
                    .loc = loc})},
        .loc = loc});
    fs.step.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
        .node = ir::AssignIrStmt{.lhs = mk_lv(slot),
                                 .rhs = std::make_unique<ir::IrExpr>(ir::IrExpr{
                                     .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kAdd,
                                                              .lhs = mk_rd(slot),
                                                              .rhs = IndexLiteral(1, loc)},
                                     .loc = loc})},
        .loc = loc}));
    fs.body = std::move(inner_body);
    return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(fs), .loc = loc});
  };

  lang::ResolvedType int_rt;
  int_rt.kind = lang::BaseTypeKind::kInt;
  int_rt.width = 32;
  int_rt.is_signed = true;

  size_t prefix_depth = 0u;
  const lang::Expr* root_e = node.array_expr.get();
  while (const auto* ix = std::get_if<lang::IndexExpr>(&root_e->node)) {
    if (ix->base == nullptr) {
      break;
    }
    ++prefix_depth;
    root_e = ix->base.get();
  }

  auto lower_fixed_bounds = [&](const std::vector<std::pair<int64_t, int64_t>>& bounds,
                                size_t start_dim) -> Result<ir::IrStmtPtr> {
    const size_t avail = (bounds.size() > start_dim) ? (bounds.size() - start_dim) : 0u;
    const size_t ndims = std::min(effective_ndims, avail);
    std::vector<std::optional<uint32_t>> dim_slots(ndims, std::nullopt);
    for (size_t d = 0u; d < ndims; ++d) {
      if (!node.loop_vars[d].empty()) {
        dim_slots[d] = fb->AddSlot(node.loop_vars[d], int_rt, Logic4::Zero(32, true));
      }
    }
    SVPP_ASSIGN_OR_RETURN(ir::IrStmtPtr cur_body, LowerStmt(*node.body, sidx, fb, pkg_ctx));
    frame_guard.Restore();
    for (size_t rd = ndims; rd > 0u; --rd) {
      const size_t d = rd - 1u;
      if (dim_slots[d].has_value()) {
        cur_body = build_fixed_for(*dim_slots[d], bounds[start_dim + d].first,
                                   bounds[start_dim + d].second, std::move(cur_body));
      }
    }
    return cur_body;
  };

  // Constant unpacked-array `localparam`/`parameter` target (class, package, `$unit`, or module).
  if (const auto* id = std::get_if<lang::IdentExpr>(&root_e->node); id != nullptr) {
    std::vector<std::pair<int64_t, int64_t>> bounds;
    if (TryResolveConstArrayForeachDims(*id, sidx, fb, pkg_ctx, bounds)) {
      return lower_fixed_bounds(bounds, prefix_depth);
    }
  }

  auto lower_sim_array = [&](ArrayId aid, size_t start_dim,
                             const lang::ResolvedType* elem_rt) -> Result<ir::IrStmtPtr> {
    const ir::SimArray& sim_arr = design_.arrays[aid.Index()];
    std::vector<std::pair<int64_t, int64_t>> bounds;
    bounds.reserve(sim_arr.dims.size() + 2u);
    for (const ir::ArrayDimInfo& d : sim_arr.dims) {
      bounds.emplace_back(d.left, d.right);
    }
    if (elem_rt == nullptr) {
      elem_rt = FindArrayElemType(aid);
    }
    AppendExplicitPackedBounds(elem_rt, bounds);
    return lower_fixed_bounds(bounds, start_dim);
  };

  // IEEE 1800-2023 §12.7.3: Fixed-size unpacked arrays (`SimArray`), including sub-indexed
  // `foreach (mat[0][j])` and trailing packed element dimensions `foreach (arr[i, j, b])`.
  if (const auto* rid = std::get_if<lang::IdentExpr>(&root_e->node);
      rid != nullptr && rid->scope_chain.empty() && rid->package_scope.empty() &&
      sidx.has_value()) {
    const bool local_non_arr =
        fb->slot_by_name.contains(rid->name) ||
        (fb->static_signals.contains(rid->name) && !fb->static_arrays.contains(rid->name));
    if (!local_non_arr) {
      if (const auto aid = LookupFrameArray(*sidx, rid->name, fb); aid.has_value()) {
        const lang::ResolvedType* elem_rt = nullptr;
        if (fb->static_arrays.contains(rid->name)) {
          if (const auto tit = fb->static_types.find(rid->name); tit != fb->static_types.end()) {
            elem_rt = &tit->second;
          }
        } else if (const auto* art = LookupScopeArrayElemType(*sidx, rid->name)) {
          elem_rt = art;
        }
        return lower_sim_array(*aid, prefix_depth, elem_rt);
      }
    }
  }
  if (const auto* rid = std::get_if<lang::IdentExpr>(&root_e->node);
      rid != nullptr && !HasInnerNonPackageBinding(*rid, sidx, fb)) {
    if (const auto paid = LookupPackageArray(*rid, sidx, fb); paid.has_value()) {
      const auto pit = pkg_array_elem_types_.find(paid->raw);
      return lower_sim_array(*paid, prefix_depth,
                             (pit != pkg_array_elem_types_.end()) ? pit->second : nullptr);
    }
  }

  SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr arr_e,
                        LowerExpr(*node.array_expr, sidx, fb, nullptr, pkg_ctx));
  if (const auto* ar = std::get_if<ir::ArrayReadExpr>(&arr_e->node);
      ar != nullptr && ar->array.IsValid() && ar->array.Index() < design_.arrays.size()) {
    const ir::SimArray& sim_arr = design_.arrays[ar->array.Index()];
    if (ar->indices.size() <= sim_arr.dims.size()) {
      return lower_sim_array(ar->array, ar->indices.size(), nullptr);
    }
  }

  // General N-dimensional HVL / class-field / associative-array / packed-element `foreach`.
  struct ForeachDimSpec {
    ir::HvlKind kind = ir::HvlKind::kNone;
    bool has_fixed_bounds = false;
    int64_t left = 0;
    int64_t right = 0;
    bool key_is_string = false;
    uint32_t key_width = 0u;
    bool key_signed = true;
    ClassId key_class_id = ClassId::Invalid();
    std::optional<uint32_t> key_enum_id;
  };
  auto set_fixed_bounds = [](ForeachDimSpec& ds, uint32_t sz, int64_t lo, bool desc) {
    if (sz > 0u) {
      ds.has_fixed_bounds = true;
      const int64_t hi = lo + static_cast<int64_t>(sz) - 1;
      ds.left = desc ? hi : lo;
      ds.right = desc ? lo : hi;
    }
  };
  std::vector<ForeachDimSpec> dim_specs;
  auto push_packed_dims = [&](const lang::ResolvedType* rt, size_t skip = 0u) {
    std::vector<std::pair<int64_t, int64_t>> pbounds;
    AppendExplicitPackedBounds(rt, pbounds);
    for (size_t p = skip; p < pbounds.size(); ++p) {
      dim_specs.push_back(ForeachDimSpec{.kind = ir::HvlKind::kNone,
                                         .has_fixed_bounds = true,
                                         .left = pbounds[p].first,
                                         .right = pbounds[p].second});
    }
  };
  auto push_resolved_udim = [&](const lang::ResolvedUnpackedDim& rd) {
    if (rd.kind == lang::RangeDim::Kind::kQueue) {
      dim_specs.push_back(ForeachDimSpec{.kind = ir::HvlKind::kQueue});
    } else if (rd.kind == lang::RangeDim::Kind::kDynamic) {
      dim_specs.push_back(ForeachDimSpec{.kind = ir::HvlKind::kDynArray});
    } else if (rd.kind == lang::RangeDim::Kind::kAssociative) {
      lang::RangeDim tmp;
      tmp.kind = lang::RangeDim::Kind::kAssociative;
      tmp.assoc_key_type = rd.assoc_key_type;
      const auto aki = TryResolveAssocKeyDim(tmp, sidx);
      dim_specs.push_back(
          ForeachDimSpec{.kind = ir::HvlKind::kAssocArray,
                         .key_is_string = aki.has_value() ? aki->is_string : false,
                         .key_width = aki.has_value() ? aki->key_width : 0u,
                         .key_signed = aki.has_value() ? aki->key_signed : true,
                         .key_class_id = aki.has_value() ? aki->key_class_id : ClassId::Invalid(),
                         .key_enum_id = aki.has_value() ? aki->key_enum_id : std::nullopt});
    } else {
      dim_specs.push_back(ForeachDimSpec{.kind = ir::HvlKind::kDynArray,
                                         .has_fixed_bounds = (rd.count > 0u),
                                         .left = rd.left,
                                         .right = rd.right});
    }
  };
  auto push_ast_udim = [&](const lang::RangeDim& ud) {
    if (ud.kind == lang::RangeDim::Kind::kQueue) {
      dim_specs.push_back(ForeachDimSpec{.kind = ir::HvlKind::kQueue});
    } else if (ud.kind == lang::RangeDim::Kind::kDynamic) {
      dim_specs.push_back(ForeachDimSpec{.kind = ir::HvlKind::kDynArray});
    } else if (const auto aki = TryResolveAssocKeyDim(ud, sidx); aki.has_value()) {
      dim_specs.push_back(ForeachDimSpec{.kind = ir::HvlKind::kAssocArray,
                                         .key_is_string = aki->is_string,
                                         .key_width = aki->key_width,
                                         .key_signed = aki->key_signed,
                                         .key_class_id = aki->key_class_id,
                                         .key_enum_id = aki->key_enum_id});
    } else {
      ForeachDimSpec ds{.kind = ir::HvlKind::kDynArray};
      const size_t eval_sc = sidx.value_or(scopes_.size());
      if (ud.kind == lang::RangeDim::Kind::kSize && ud.msb != nullptr) {
        if (const auto sz = EvalStaticI64(*ud.msb, eval_sc, fb); sz.has_value() && *sz > 0) {
          ds.has_fixed_bounds = true;
          ds.left = 0;
          ds.right = *sz - 1;
        }
      } else if (ud.msb != nullptr && ud.lsb != nullptr) {
        const auto hi = EvalStaticI64(*ud.msb, eval_sc, fb);
        const auto lo = EvalStaticI64(*ud.lsb, eval_sc, fb);
        if (hi.has_value() && lo.has_value()) {
          ds.has_fixed_bounds = true;
          ds.left = *hi;
          ds.right = *lo;
        }
      }
      dim_specs.push_back(std::move(ds));
    }
  };
  auto try_push_local_ast_udims = [&](std::string_view vname,
                                      const lang::ResolvedType* rt) -> bool {
    const lang::CompactVector<lang::RangeDim>* vdims = nullptr;
    const lang::DataType* vdt = nullptr;
    std::vector<const lang::VarDecl*> found_vars;
    if (fb->subprogram != nullptr) {
      for (const lang::StmtPtr& st : fb->subprogram->body) {
        if (CollectEnclosingLocalVars(st.get(), &node, found_vars)) {
          break;
        }
      }
      for (auto it = found_vars.rbegin(); it != found_vars.rend(); ++it) {
        if ((*it)->name == vname) {
          vdims = &(*it)->unpacked_dims;
          vdt = &(*it)->type;
          break;
        }
      }
      if (vdims == nullptr) {
        for (const lang::VarDecl& lv : fb->subprogram->local_vars) {
          if (lv.name == vname) {
            vdims = &lv.unpacked_dims;
            vdt = &lv.type;
            break;
          }
        }
      }
      if (vdims == nullptr) {
        for (const lang::SubprogramArg& arg : fb->subprogram->args) {
          if (arg.name == vname) {
            vdims = &arg.unpacked_dims;
            vdt = &arg.type;
            break;
          }
        }
      }
    } else if (sidx.has_value() && scopes_[*sidx].elab != nullptr) {
      for (const lang::ProcessDecl* proc : scopes_[*sidx].elab->Processes()) {
        if (proc != nullptr && CollectEnclosingLocalVars(proc->body.get(), &node, found_vars)) {
          break;
        }
      }
      for (auto it = found_vars.rbegin(); it != found_vars.rend(); ++it) {
        if ((*it)->name == vname) {
          vdims = &(*it)->unpacked_dims;
          vdt = &(*it)->type;
          break;
        }
      }
    }
    const lang::CompactVector<lang::RangeDim>* td_ast_dims =
        (vdt != nullptr) ? LookupTypedefUnpackedDims(*vdt, sidx) : nullptr;
    const size_t n_var = (vdims != nullptr) ? vdims->size() : 0u;
    const size_t n_td_ast = (td_ast_dims != nullptr) ? td_ast_dims->size() : 0u;
    const size_t n_td_res = (rt != nullptr && n_td_ast == 0u) ? rt->unpacked_dims.size() : 0u;
    const size_t total_u = n_var + n_td_ast + n_td_res;
    if (total_u == 0u) {
      return false;
    }
    for (size_t d = prefix_depth; d < total_u; ++d) {
      if (d < n_var) {
        push_ast_udim((*vdims)[d]);
      } else if (d < n_var + n_td_ast) {
        push_ast_udim((*td_ast_dims)[d - n_var]);
      } else {
        push_resolved_udim(rt->unpacked_dims[d - n_var - n_td_ast]);
      }
    }
    push_packed_dims(rt, (prefix_depth > total_u) ? (prefix_depth - total_u) : 0u);
    return true;
  };

  const ir::ClassFieldMeta* fm = nullptr;
  const ir::SimClassDef* fm_owner = nullptr;
  if (const auto* id = std::get_if<lang::IdentExpr>(&root_e->node);
      id != nullptr && id->scope_chain.empty() && id->package_scope.empty()) {
    const bool shadowed = fb->slot_by_name.contains(id->name) ||
                          fb->static_signals.contains(id->name) ||
                          fb->static_arrays.contains(id->name);
    if (!shadowed && current_class_.IsValid() && current_class_.Index() < design_.classes.size()) {
      const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
      if (!cdef.static_fields.contains(id->name)) {
        if (const auto fit = cdef.field_index.find(id->name); fit != cdef.field_index.end()) {
          fm = &cdef.fields[fit->second];
          fm_owner = &cdef;
        }
      }
    }
  } else if (const auto* mem = std::get_if<lang::MemberExpr>(&root_e->node);
             mem != nullptr && mem->base != nullptr) {
    const ir::SimClassDef* cdef = ResolveExprClassDef(*mem->base, sidx, fb);
    if (cdef == nullptr) {
      cdef = InferClassDefOfExpr(*mem->base, sidx, fb);
    }
    if (cdef != nullptr) {
      if (const auto fit = cdef->field_index.find(mem->member); fit != cdef->field_index.end()) {
        fm = &cdef->fields[fit->second];
        fm_owner = cdef;
      }
    }
  }
  auto push_hvl_dim = [&](ir::HvlKind hk, uint32_t sz, int64_t lo, bool desc, bool kstr,
                          uint32_t kw, bool ksgn, ClassId kcid, std::optional<uint32_t> keid,
                          ir::HvlKind elem_hk) {
    ForeachDimSpec ds{.kind = hk,
                      .key_is_string = kstr,
                      .key_width = kw,
                      .key_signed = ksgn,
                      .key_class_id = kcid,
                      .key_enum_id = keid};
    if (hk == ir::HvlKind::kDynArray)
      set_fixed_bounds(ds, sz, lo, desc);
    dim_specs.push_back(std::move(ds));
    if (IsContainerHvlKind(elem_hk))
      dim_specs.push_back(ForeachDimSpec{.kind = elem_hk});
  };
  auto push_hvl_or_packed = [&](ir::HvlKind hk, uint32_t sz, int64_t lo, bool desc, bool kstr,
                                uint32_t kw, bool ksgn, ClassId kcid, std::optional<uint32_t> keid,
                                ir::HvlKind elem_hk, const lang::ResolvedType* rt, uint32_t w,
                                int32_t msb, int32_t lsb, std::string_view local_name = {}) {
    if (hk != ir::HvlKind::kNone) {
      if (!local_name.empty() && try_push_local_ast_udims(local_name, rt))
        return;
      if (prefix_depth == 0u)
        push_hvl_dim(hk, sz, lo, desc, kstr, kw, ksgn, kcid, keid, elem_hk);
      else if (prefix_depth == 1u && IsContainerHvlKind(elem_hk))
        dim_specs.push_back(ForeachDimSpec{.kind = elem_hk});
      const size_t nu = IsContainerHvlKind(elem_hk) ? 2u : 1u;
      push_packed_dims(rt, (prefix_depth > nu) ? (prefix_depth - nu) : 0u);
    } else if (rt != nullptr)
      push_packed_dims(rt, prefix_depth);
    else if (prefix_depth == 0u && (w > 1u || msb != 0 || lsb != 0))
      dim_specs.push_back(ForeachDimSpec{
          .kind = ir::HvlKind::kNone, .has_fixed_bounds = true, .left = msb, .right = lsb});
  };
  auto push_sig_dims = [&](const ir::SimSignal& s, const lang::ResolvedType* srt,
                           std::string_view local_name = {}) {
    push_hvl_or_packed(s.hvl_kind, s.fixed_array_size, s.fixed_array_lo, s.fixed_array_descending,
                       s.hvl_key_is_string, s.hvl_key_width, s.hvl_key_signed, s.hvl_key_class_id,
                       s.hvl_key_enum_id, s.hvl_elem_kind, srt, s.width, s.msb, s.lsb, local_name);
  };
  bool resolved_dims = false;
  if (fm != nullptr) {
    resolved_dims = true;
    size_t n_unpacked = fm->unpacked_dims.size();
    if (!fm->unpacked_dims.empty()) {
      for (size_t d = prefix_depth; d < fm->unpacked_dims.size(); ++d) {
        const ir::ClassFieldDim& fd = fm->unpacked_dims[d];
        push_hvl_dim(fd.kind, fd.fixed_size, fd.fixed_lo, fd.fixed_descending, fd.key_is_string,
                     fd.key_width, fd.key_signed, fd.key_class_id, fd.key_enum_id,
                     ir::HvlKind::kNone);
      }
    } else if (fm->is_array || fm->hvl_kind == ir::HvlKind::kQueue ||
               fm->hvl_kind == ir::HvlKind::kDynArray || fm->hvl_kind == ir::HvlKind::kAssocArray ||
               fm->hvl_kind == ir::HvlKind::kString) {
      n_unpacked = IsContainerHvlKind(fm->hvl_elem_kind) ? 2u : 1u;
      if (prefix_depth == 0u)
        push_hvl_dim(fm->is_array ? ir::HvlKind::kDynArray : fm->hvl_kind, fm->fixed_array_size,
                     fm->fixed_array_lo, fm->fixed_array_descending, fm->hvl_key_is_string,
                     fm->hvl_key_width, fm->hvl_key_signed, fm->hvl_key_class_id,
                     fm->hvl_key_enum_id, fm->hvl_elem_kind);
      else if (prefix_depth == 1u && IsContainerHvlKind(fm->hvl_elem_kind))
        dim_specs.push_back(ForeachDimSpec{.kind = fm->hvl_elem_kind});
    }
    if (fm->packed_dim_count > 0u) {
      const lang::ResolvedType* field_rt = nullptr;
      if (fm_owner != nullptr) {
        for (ClassId w = fm_owner->id; w.IsValid() && w.Index() < class_field_types_.size();
             w = (w.Index() < design_.classes.size()) ? design_.classes[w.Index()].base_class
                                                      : ClassId::Invalid()) {
          if (const auto tit = class_field_types_[w.Index()].find(fm->name);
              tit != class_field_types_[w.Index()].end()) {
            field_rt = &tit->second;
            break;
          }
        }
      }
      const size_t packed_skip = (prefix_depth > n_unpacked) ? (prefix_depth - n_unpacked) : 0u;
      if (field_rt != nullptr && !field_rt->packed_dims.empty())
        push_packed_dims(field_rt, packed_skip);
      else if (packed_skip == 0u)
        dim_specs.push_back(ForeachDimSpec{.kind = ir::HvlKind::kNone,
                                           .has_fixed_bounds = true,
                                           .left = fm->elem_msb,
                                           .right = fm->elem_lsb});
    }
  } else if (const auto chain = TryResolveStructMemberChain(*root_e, sidx, fb);
             chain.has_value() && chain->leaf_field != nullptr) {
    resolved_dims = true;
    const lang::ResolvedStructField& lf = *chain->leaf_field;
    for (size_t d = prefix_depth; d < lf.unpacked_dims.size(); ++d)
      push_resolved_udim(lf.unpacked_dims[d]);
    if (lf.unpacked_dims.empty() && lf.is_string && prefix_depth == 0u)
      dim_specs.push_back(ForeachDimSpec{.kind = ir::HvlKind::kString});
    const size_t nu = lf.unpacked_dims.size();
    std::vector<std::pair<int64_t, int64_t>> sbounds;
    AppendStructFieldPackedBounds(lf, (prefix_depth > nu) ? (prefix_depth - nu) : 0u, sbounds);
    for (const auto& [l, r] : sbounds)
      dim_specs.push_back(
          ForeachDimSpec{.kind = ir::HvlKind::kNone, .has_fixed_bounds = true, .left = l, .right = r});
  } else if (const auto* id = std::get_if<lang::IdentExpr>(&root_e->node);
             id != nullptr && id->scope_chain.empty() && id->package_scope.empty()) {
    if (const auto lit = fb->slot_by_name.find(id->name);
        lit != fb->slot_by_name.end() && lit->second < fb->slots->size()) {
      resolved_dims = true;
      const ir::LocalSlotMeta& lm = (*fb->slots)[lit->second];
      const auto tit = fb->type_by_name.find(id->name);
      push_hvl_or_packed(lm.hvl_kind, lm.fixed_array_size, lm.fixed_array_lo,
                         lm.fixed_array_descending, lm.hvl_key_is_string, lm.hvl_key_width,
                         lm.hvl_key_signed, lm.hvl_key_class_id, lm.hvl_key_enum_id,
                         lm.hvl_elem_kind, (tit != fb->type_by_name.end()) ? &tit->second : nullptr,
                         lm.width, static_cast<int32_t>(lm.width) - 1, 0, id->name);
    } else if (const auto stit = fb->static_signals.find(id->name);
               stit != fb->static_signals.end() && stit->second.Index() < design_.signals.size()) {
      resolved_dims = true;
      const auto tit = fb->static_types.find(id->name);
      push_sig_dims(design_.signals[stit->second.Index()],
                    (tit != fb->static_types.end()) ? &tit->second : nullptr, id->name);
    } else if (sidx.has_value()) {
      if (const auto sig = LookupScopeSignal(*sidx, id->name); sig.has_value()) {
        resolved_dims = true;
        const ir::SimSignal& s = design_.signals[sig->Index()];
        const lang::ElaboratedSignal* es_ptr = nullptr;
        if (scopes_[*sidx].elab != nullptr) {
          for (const auto& es : scopes_[*sidx].elab->Signals())
            if (es.name == s.name) {
              es_ptr = &es;
              break;
            }
        }
        const lang::ResolvedType* srt =
            es_ptr ? &es_ptr->type : LookupScopeSignalType(*sidx, id->name);
        if (es_ptr != nullptr && !es_ptr->unpacked_dims.empty()) {
          for (size_t d = prefix_depth; d < es_ptr->unpacked_dims.size(); ++d)
            push_resolved_udim(es_ptr->unpacked_dims[d]);
          const size_t nu = es_ptr->unpacked_dims.size();
          push_packed_dims(srt, (prefix_depth > nu) ? (prefix_depth - nu) : 0u);
        } else {
          push_sig_dims(s, srt);
        }
      }
    }
  }
  if (!resolved_dims) {
    if (const auto* mem = std::get_if<lang::MemberExpr>(&root_e->node);
        mem != nullptr && mem->base != nullptr) {
      if (const ScopeBinding b = ResolveHierOrIfaceMemberBinding(*mem->base, mem->member, sidx, fb);
          b.signal.has_value()) {
        const lang::ResolvedType* bt = b.type ? b.type : FindSignalType(*b.signal);
        push_sig_dims(design_.signals[b.signal->Index()], bt);
        resolved_dims = true;
      }
    }
  }
  if (!resolved_dims) {
    if (const auto assoc = TryResolveAssocArrayExpr(*node.array_expr, sidx, fb, pkg_ctx);
        assoc.has_value()) {
      push_hvl_dim(ir::HvlKind::kAssocArray, 0u, 0, false, assoc->is_string, assoc->key_width,
                   assoc->key_signed, assoc->key_class_id, assoc->key_enum_id, assoc->elem_kind);
    } else if (const auto* sr = std::get_if<ir::SignalReadExpr>(&arr_e->node);
               sr != nullptr && sr->signal.IsValid() &&
               sr->signal.Index() < design_.signals.size()) {
      push_sig_dims(design_.signals[sr->signal.Index()], FindSignalType(sr->signal));
    } else if (const auto* sl_ir = std::get_if<ir::SliceIrExpr>(&arr_e->node); sl_ir != nullptr) {
      if (sl_ir->is_string) {
        dim_specs.push_back(ForeachDimSpec{.kind = ir::HvlKind::kString});
      } else {
        const SignalId bsig =
            (prefix_depth > 0u) ? PeelSliceSignal(arr_e.get(), prefix_depth) : SignalId::Invalid();
        const lang::ResolvedType* bsrt = bsig.IsValid() ? FindSignalType(bsig) : nullptr;
        if (bsrt != nullptr && bsrt->packed_dims.size() > prefix_depth)
          push_packed_dims(bsrt, prefix_depth);
        else if (!sl_ir->is_real && sl_ir->width > 1u)
          dim_specs.push_back(ForeachDimSpec{.kind = ir::HvlKind::kNone,
                                             .has_fixed_bounds = true,
                                             .left = static_cast<int64_t>(sl_ir->width) - 1,
                                             .right = 0});
      }
    } else if (const auto* lr = std::get_if<ir::LocalReadExpr>(&arr_e->node);
               lr != nullptr && lr->slot < fb->slots->size()) {
      const ir::LocalSlotMeta& lm = (*fb->slots)[lr->slot];
      const auto tit = fb->type_by_name.find(lm.name);
      push_hvl_or_packed(lm.hvl_kind, lm.fixed_array_size, lm.fixed_array_lo,
                         lm.fixed_array_descending, lm.hvl_key_is_string, lm.hvl_key_width,
                         lm.hvl_key_signed, lm.hvl_key_class_id, lm.hvl_key_enum_id,
                         lm.hvl_elem_kind, (tit != fb->type_by_name.end()) ? &tit->second : nullptr,
                         lm.width, static_cast<int32_t>(lm.width) - 1, 0);
    }
  }
  if (dim_specs.size() < effective_ndims) {
    if (dim_specs.empty()) {
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration,
          "foreach target is not an array or iterable type (IEEE 1800-2023 §12.7.3)", loc));
    }
    return std::unexpected(Error::Make(
        ErrorCode::kElaboration,
        fmt::format("foreach specifies {} loop variables, exceeding array's {} dimension(s) "
                    "(IEEE 1800-2023 §12.7.3)",
                    effective_ndims, dim_specs.size()),
        loc));
  }

  constexpr std::string_view kOmitDynErr =
      "cannot omit outer foreach loop variable before dynamically-sized inner dimension "
      "(IEEE 1800-2023 §12.7.3)";
  bool saw_omitted = false;
  for (size_t d = 0u; d < effective_ndims; ++d) {
    if (node.loop_vars[d].empty()) {
      saw_omitted = true;
    } else if (saw_omitted && !dim_specs[d].has_fixed_bounds) {
      return std::unexpected(Error::Make(ErrorCode::kElaboration, std::string(kOmitDynErr), loc));
    }
  }

  std::vector<std::optional<uint32_t>> dim_slots(effective_ndims, std::nullopt);
  std::vector<uint32_t> slot_widths(effective_ndims, 32u);
  std::vector<bool> slot_signed(effective_ndims, true);
  std::vector<ir::HvlKind> slot_hk(effective_ndims, ir::HvlKind::kNone);
  std::vector<ClassId> slot_cid(effective_ndims, ClassId::Invalid());
  for (size_t d = 0u; d < effective_ndims; ++d) {
    if (node.loop_vars[d].empty()) {
      continue;
    }
    const std::string& vname = node.loop_vars[d];
    const ForeachDimSpec& ds = dim_specs[d];
    if (ds.kind == ir::HvlKind::kAssocArray) {
      lang::ResolvedType krt;
      ir::HvlKind khk = ir::HvlKind::kNone;
      ClassId kcid = ClassId::Invalid();
      uint32_t kw = 64u;
      bool ksgn = true;
      if (ds.key_is_string) {
        krt.kind = lang::BaseTypeKind::kString;
        krt.width = 64u, krt.is_signed = false, khk = ir::HvlKind::kString, ksgn = false;
      } else if (ds.key_class_id.IsValid() && ds.key_class_id.Index() < design_.classes.size()) {
        krt.kind = lang::BaseTypeKind::kNamed;
        krt.type_name = design_.classes[ds.key_class_id.Index()].name;
        krt.width = 64u, krt.is_signed = false, khk = ir::HvlKind::kClassObject;
        kcid = ds.key_class_id, ksgn = false;
      } else {
        kw = (ds.key_width > 0u) ? ds.key_width : 64u;
        ksgn = (ds.key_width > 0u) ? ds.key_signed : true;
        krt.kind = (kw == 64u) ? lang::BaseTypeKind::kLongint : lang::BaseTypeKind::kInt;
        krt.width = kw, krt.is_signed = ksgn;
      }
      dim_slots[d] = fb->AddSlot(vname, krt, Logic4::Zero(kw, ksgn), khk, kcid, ds.key_enum_id);
      slot_widths[d] = kw, slot_signed[d] = ksgn, slot_hk[d] = khk, slot_cid[d] = kcid;
    } else {
      dim_slots[d] = fb->AddSlot(vname, int_rt, Logic4::Zero(32u, true));
    }
  }
  SVPP_ASSIGN_OR_RETURN(ir::IrStmtPtr cur_body, LowerStmt(*node.body, sidx, fb, pkg_ctx));
  frame_guard.Restore();

  auto build_coll_at = [&](size_t depth) -> Result<ir::IrExprPtr> {
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr coll,
                          LowerExpr(*node.array_expr, sidx, fb, nullptr, pkg_ctx));
    for (size_t k = 0u; k < depth; ++k) {
      if (!dim_slots[k].has_value()) {
        return std::unexpected(Error::Make(ErrorCode::kElaboration, std::string(kOmitDynErr), loc));
      }
      const ir::HvlKind kk =
          (dim_specs[k].kind != ir::HvlKind::kNone) ? dim_specs[k].kind : ir::HvlKind::kDynArray;
      const ir::HvlKind nk =
          (k + 1u < dim_specs.size()) ? dim_specs[k + 1u].kind : ir::HvlKind::kNone;
      coll = std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::HvlIndexReadIrExpr{.handle_expr = std::move(coll),
                                         .kind = kk,
                                         .elem_kind = nk,
                                         .key_expr = std::make_unique<ir::IrExpr>(ir::IrExpr{
                                             .node = ir::LocalReadExpr{.slot = *dim_slots[k],
                                                                       .width = slot_widths[k],
                                                                       .is_signed = slot_signed[k],
                                                                       .four_state = false},
                                             .loc = loc})},
          .loc = loc});
    }
    return coll;
  };

  for (size_t rd = effective_ndims; rd > 0u; --rd) {
    const size_t d = rd - 1u;
    if (!dim_slots[d].has_value()) {
      continue;
    }
    const uint32_t slot = *dim_slots[d];
    const ForeachDimSpec& ds = dim_specs[d];
    if (ds.kind == ir::HvlKind::kAssocArray) {
      auto mk_iter = [&](std::string method) -> Result<ir::IrExprPtr> {
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr coll, build_coll_at(d));
        ir::HvlMethodCallIrExpr mc;
        mc.receiver = std::move(coll);
        mc.method = std::move(method);
        mc.args.push_back(std::make_unique<ir::IrExpr>(
            ir::IrExpr{.node = ir::LocalReadExpr{.slot = slot,
                                                 .width = slot_widths[d],
                                                 .is_signed = slot_signed[d],
                                                 .four_state = false},
                       .loc = loc}));
        mc.arg_lvals.emplace_back(ir::IrLvalue{.target = ir::LocalLval{.slot = slot,
                                                                       .width = slot_widths[d],
                                                                       .is_signed = slot_signed[d],
                                                                       .four_state = false},
                                               .width = slot_widths[d],
                                               .is_signed = slot_signed[d],
                                               .hvl_kind = slot_hk[d],
                                               .class_id = slot_cid[d]});
        return std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = std::make_unique<ir::HvlMethodCallIrExpr>(std::move(mc)), .loc = loc});
      };
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr first_call, mk_iter("first"));
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr next_call, mk_iter("next"));
      auto loop = std::make_unique<ir::IrStmt>(ir::IrStmt{
          .node =
              ir::WhileIrStmt{
                  .is_do_while = true, .cond = std::move(next_call), .body = std::move(cur_body)},
          .loc = loc});
      cur_body = std::make_unique<ir::IrStmt>(ir::IrStmt{
          .node = ir::IfIrStmt{.cond = std::move(first_call), .then_branch = std::move(loop)},
          .loc = loc});
    } else if (ds.has_fixed_bounds) {
      cur_body = build_fixed_for(slot, ds.left, ds.right, std::move(cur_body));
    } else {
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr coll, build_coll_at(d));
      cur_body = build_index_for(slot, std::move(coll), std::move(cur_body));
    }
  }
  return cur_body;
}

}  // namespace svpp::frontend::detail
