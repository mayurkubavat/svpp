/**
 * @file lower_array_foreach.cpp
 * @brief `foreach` loop lowering across fixed arrays, constant unpacked-array localparams,
 * HVL containers, associative arrays, class fields, and packed vectors (IEEE 1800-2023 §12.7.3).
 */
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
        .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kLt,
                                 .lhs = mk_rd(slot),
                                 .rhs = std::make_unique<ir::IrExpr>(ir::IrExpr{
                                     .node = ir::HvlMethodCallIrExpr{.receiver = std::move(coll_e),
                                                                     .method = "__foreach_size"},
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

  // Constant unpacked-array `localparam`/`parameter` target (class, package, `$unit`, or module).
  if (const auto* id = std::get_if<lang::IdentExpr>(&node.array_expr->node); id != nullptr) {
    int64_t left = 0;
    int64_t right = 0;
    if (TryResolveConstArrayForeachBounds(*id, sidx, fb, pkg_ctx, left, right)) {
      std::optional<uint32_t> dim_slot;
      if (!node.loop_vars[0].empty()) {
        dim_slot = fb->AddSlot(node.loop_vars[0], int_rt, Logic4::Zero(32, true));
      }
      SVPP_ASSIGN_OR_RETURN(ir::IrStmtPtr cur_body, LowerStmt(*node.body, sidx, fb, pkg_ctx));
      frame_guard.Restore();
      return dim_slot.has_value() ? build_fixed_for(*dim_slot, left, right, std::move(cur_body))
                                  : std::move(cur_body);
    }
  }

  SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr arr_e,
                        LowerExpr(*node.array_expr, sidx, fb, nullptr, pkg_ctx));
  // IEEE 1800-2023 §12.7.3: Fixed-size unpacked arrays (`SimArray`) iterate each dimension from
  // `left` to `right` inclusive (ascending `+1` or descending `-1`), supporting multi-dim
  // `foreach`.
  if (const auto* ar = std::get_if<ir::ArrayReadExpr>(&arr_e->node);
      ar != nullptr && ar->indices.empty() && ar->array.IsValid() &&
      ar->array.Index() < design_.arrays.size()) {
    const ir::SimArray& sim_arr = design_.arrays[ar->array.Index()];
    const size_t ndims = std::min(effective_ndims, sim_arr.dims.size());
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
        cur_body = build_fixed_for(*dim_slots[d], sim_arr.dims[d].left, sim_arr.dims[d].right,
                                   std::move(cur_body));
      }
    }
    return cur_body;
  }

  // General N-dimensional HVL / class-field / associative-array / packed-element `foreach`.
  struct ForeachDimSpec {
    ir::HvlKind kind = ir::HvlKind::kNone;
    bool has_fixed_bounds = false;
    int64_t left = 0;
    int64_t right = 0;
    bool key_is_string = false;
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
  size_t prefix_depth = 0u;
  const lang::Expr* root_e = node.array_expr.get();
  while (const auto* ix = std::get_if<lang::IndexExpr>(&root_e->node)) {
    ++prefix_depth;
    root_e = ix->base.get();
  }
  const ir::ClassFieldMeta* fm = nullptr;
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
      }
    }
  }
  auto push_hvl_dim = [&](ir::HvlKind hk, uint32_t sz, int64_t lo, bool desc, bool kstr,
                          ClassId kcid, std::optional<uint32_t> keid, ir::HvlKind elem_hk) {
    ForeachDimSpec ds{.kind = hk, .key_is_string = kstr, .key_class_id = kcid, .key_enum_id = keid};
    if (hk == ir::HvlKind::kDynArray) {
      set_fixed_bounds(ds, sz, lo, desc);
    }
    dim_specs.push_back(std::move(ds));
    if (elem_hk != ir::HvlKind::kNone) {
      dim_specs.push_back(ForeachDimSpec{.kind = elem_hk});
    }
  };
  if (fm != nullptr) {
    if (!fm->unpacked_dims.empty()) {
      for (size_t d = prefix_depth; d < fm->unpacked_dims.size(); ++d) {
        const ir::ClassFieldDim& fd = fm->unpacked_dims[d];
        push_hvl_dim(fd.kind, fd.fixed_size, fd.fixed_lo, fd.fixed_descending, fd.key_is_string,
                     fd.key_class_id, fd.key_enum_id, ir::HvlKind::kNone);
      }
    } else if (prefix_depth == 0u &&
               (fm->is_array || fm->hvl_kind == ir::HvlKind::kQueue ||
                fm->hvl_kind == ir::HvlKind::kDynArray ||
                fm->hvl_kind == ir::HvlKind::kAssocArray || fm->hvl_kind == ir::HvlKind::kString)) {
      push_hvl_dim(fm->is_array ? ir::HvlKind::kDynArray : fm->hvl_kind, fm->fixed_array_size,
                   fm->fixed_array_lo, fm->fixed_array_descending, fm->hvl_key_is_string,
                   fm->hvl_key_class_id, fm->hvl_key_enum_id, fm->hvl_elem_kind);
    }
    if (fm->packed_dim_count > 0u) {
      dim_specs.push_back(ForeachDimSpec{.kind = ir::HvlKind::kNone,
                                         .has_fixed_bounds = true,
                                         .left = fm->elem_msb,
                                         .right = fm->elem_lsb});
    }
  } else if (const auto assoc = TryResolveAssocArrayExpr(*node.array_expr, sidx, fb, pkg_ctx);
             assoc.has_value()) {
    push_hvl_dim(ir::HvlKind::kAssocArray, 0u, 0, false, assoc->is_string, assoc->key_class_id,
                 assoc->key_enum_id, assoc->elem_kind);
  } else if (const auto* sr = std::get_if<ir::SignalReadExpr>(&arr_e->node);
             sr != nullptr && sr->signal.IsValid() && sr->signal.Index() < design_.signals.size()) {
    const ir::SimSignal& s = design_.signals[sr->signal.Index()];
    if (s.hvl_kind != ir::HvlKind::kNone) {
      push_hvl_dim(s.hvl_kind, s.fixed_array_size, s.fixed_array_lo, s.fixed_array_descending,
                   s.hvl_key_is_string, s.hvl_key_class_id, s.hvl_key_enum_id, s.hvl_elem_kind);
    } else if (s.width > 1u || s.msb != 0 || s.lsb != 0) {
      dim_specs.push_back(ForeachDimSpec{
          .kind = ir::HvlKind::kNone, .has_fixed_bounds = true, .left = s.msb, .right = s.lsb});
    }
  } else if (const auto* lr = std::get_if<ir::LocalReadExpr>(&arr_e->node);
             lr != nullptr && lr->slot < fb->slots->size()) {
    const ir::LocalSlotMeta& lm = (*fb->slots)[lr->slot];
    if (lm.hvl_kind != ir::HvlKind::kNone) {
      push_hvl_dim(lm.hvl_kind, lm.fixed_array_size, lm.fixed_array_lo, lm.fixed_array_descending,
                   lm.hvl_key_is_string, lm.hvl_key_class_id, lm.hvl_key_enum_id, lm.hvl_elem_kind);
    }
  }
  while (dim_specs.size() < effective_ndims) {
    dim_specs.push_back(
        ForeachDimSpec{.kind = dim_specs.empty() ? ir::HvlKind::kDynArray : ir::HvlKind::kQueue});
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
      bool ksgn = true;
      if (ds.key_is_string) {
        krt.kind = lang::BaseTypeKind::kString;
        krt.width = 64u;
        krt.is_signed = false;
        khk = ir::HvlKind::kString;
        ksgn = false;
      } else if (ds.key_class_id.IsValid() && ds.key_class_id.Index() < design_.classes.size()) {
        krt.kind = lang::BaseTypeKind::kNamed;
        krt.type_name = design_.classes[ds.key_class_id.Index()].name;
        krt.width = 64u;
        krt.is_signed = false;
        khk = ir::HvlKind::kClassObject;
        kcid = ds.key_class_id;
        ksgn = false;
      } else {
        krt.kind = lang::BaseTypeKind::kInt;
        krt.width = 64u;
        krt.is_signed = true;
      }
      dim_slots[d] = fb->AddSlot(vname, krt, Logic4::Zero(64u, ksgn), khk, kcid, ds.key_enum_id);
      slot_widths[d] = 64u;
      slot_signed[d] = ksgn;
      slot_hk[d] = khk;
      slot_cid[d] = kcid;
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
        return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(mc), .loc = loc});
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
