/**
 * @file lower_crv.cpp
 * @brief CRV constraint-class IR construction, constraint item lowering, and `randomize()`
 * lowering.
 */
#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <unordered_set>

#include "elab_bind_gen.hpp"
#include "lower_internal.hpp"

namespace svpp::frontend::detail {

struct ResolvedCrvFieldChain {
  std::string dotted_name;
  const ir::ClassFieldMeta* leaf = nullptr;
};

std::optional<ResolvedCrvFieldChain> ResolveCrvFieldChain(
    const lang::Expr& expr, const ir::SimClassDef* root_cls,
    const std::vector<ir::SimClassDef>& classes);

const lang::Expr*& ActiveRandReceiverSlot() noexcept {
  thread_local const lang::Expr* receiver = nullptr;
  return receiver;
}

ir::CUnaryOp MapConstraintUnaryOp(lang::UnaryOp op) noexcept {
  using L = lang::UnaryOp;
  using C = ir::CUnaryOp;
  static constexpr std::pair<L, C> kMap[] = {
      {L::kMinus, C::kMinus},   {L::kBitNot, C::kBitNot},   {L::kLogNot, C::kLogNot},
      {L::kRedAnd, C::kRedAnd}, {L::kRedNand, C::kRedNand}, {L::kRedOr, C::kRedOr},
      {L::kRedNor, C::kRedNor}, {L::kRedXor, C::kRedXor},   {L::kRedXnor, C::kRedXnor},
  };
  for (const auto& [l, c] : kMap) {
    if (l == op)
      return c;
  }
  return C::kPlus;
}

ir::CBinaryOp MapConstraintBinaryOp(lang::BinaryOp op) noexcept {
  using L = lang::BinaryOp;
  using C = ir::CBinaryOp;
  static constexpr std::pair<L, C> kMap[] = {
      {L::kSub, C::kSub},       {L::kMul, C::kMul},         {L::kDiv, C::kDiv},
      {L::kMod, C::kMod},       {L::kBitAnd, C::kBitAnd},   {L::kBitOr, C::kBitOr},
      {L::kBitXor, C::kBitXor}, {L::kBitXnor, C::kBitXnor}, {L::kLogAnd, C::kLogAnd},
      {L::kLogOr, C::kLogOr},   {L::kImplies, C::kImplies}, {L::kIff, C::kIff},
      {L::kEq, C::kEq},         {L::kCaseEq, C::kEq},       {L::kWildEq, C::kEq},
      {L::kNeq, C::kNeq},       {L::kCaseNeq, C::kNeq},     {L::kWildNeq, C::kNeq},
      {L::kLt, C::kLt},         {L::kLe, C::kLe},           {L::kGt, C::kGt},
      {L::kGe, C::kGe},         {L::kShl, C::kShl},         {L::kShr, C::kShr},
      {L::kAShl, C::kAShl},     {L::kAShr, C::kAShr},
  };
  for (const auto& [l, c] : kMap) {
    if (l == op)
      return c;
  }
  return C::kAdd;
}

uint32_t InferConstraintExprWidth(const ir::ConstraintExpr& ce) noexcept {
  return std::visit(
      [](const auto& n) -> uint32_t {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, ir::CConstExpr>) {
          return std::max<uint32_t>(1u, n.value.Width());
        } else if constexpr (std::is_same_v<T, ir::CVarRefExpr>) {
          return std::max<uint32_t>(1u, n.width);
        } else if constexpr (std::is_same_v<T, ir::CArrayIndexExpr>) {
          return std::max<uint32_t>(1u, n.elem_width);
        } else if constexpr (std::is_same_v<T, ir::CArraySizeExpr>) {
          return 32u;
        } else if constexpr (std::is_same_v<T, ir::CArrayReduceExpr>) {
          return n.with_expr ? InferConstraintExprWidth(*n.with_expr)
                             : std::max<uint32_t>(1u, n.elem_width);
        } else if constexpr (std::is_same_v<T, ir::CSliceExpr>) {
          return (n.msb >= n.lsb) ? (n.msb - n.lsb + 1u) : 1u;
        } else if constexpr (std::is_same_v<T, ir::CCastExpr>) {
          return n.target_width > 0u ? n.target_width
                                     : (n.operand ? InferConstraintExprWidth(*n.operand) : 32u);
        } else if constexpr (std::is_same_v<T, ir::CUnaryExpr>) {
          return (n.op <= ir::CUnaryOp::kBitNot)
                     ? (n.operand ? InferConstraintExprWidth(*n.operand) : 32u)
                     : 1u;
        } else if constexpr (std::is_same_v<T, ir::CBinaryExpr>) {
          if (n.op >= ir::CBinaryOp::kLogAnd && n.op <= ir::CBinaryOp::kGe)
            return 1u;
          if (n.op >= ir::CBinaryOp::kShl)
            return n.lhs ? InferConstraintExprWidth(*n.lhs) : 32u;
          return std::max(n.lhs ? InferConstraintExprWidth(*n.lhs) : 1u,
                          n.rhs ? InferConstraintExprWidth(*n.rhs) : 1u);
        } else if constexpr (std::is_same_v<T, ir::CTernaryExpr>) {
          return std::max(n.then_expr ? InferConstraintExprWidth(*n.then_expr) : 1u,
                          n.else_expr ? InferConstraintExprWidth(*n.else_expr) : 1u);
        } else if constexpr (std::is_same_v<T, ir::CSysFuncExpr>) {
          if (n.kind == ir::CSysFunc::kOneHot || n.kind == ir::CSysFunc::kOneHot0)
            return 1u;
          if (n.kind == ir::CSysFunc::kSigned || n.kind == ir::CSysFunc::kUnsigned) {
            return n.arg ? InferConstraintExprWidth(*n.arg) : 32u;
          }
          return 32u;
        } else {
          return 1u;
        }
      },
      ce.node);
}

Result<ir::ConstraintExprPtr> BuildConstraintConcat(const std::vector<ir::ConstraintExprPtr>& elems,
                                                    SourceLoc loc) {
  auto make_node = [&](ir::ConstraintExprVariant v) -> ir::ConstraintExprPtr {
    return std::make_shared<ir::ConstraintExpr>(
        ir::ConstraintExpr{.node = std::move(v), .loc = loc});
  };
  if (elems.empty()) {
    return make_node(ir::CConstExpr{.value = Logic4::Zero(1u, false)});
  }
  std::vector<uint32_t> widths;
  widths.reserve(elems.size());
  uint64_t total_w64 = 0u;
  bool all_const = true;
  for (const ir::ConstraintExprPtr& e : elems) {
    const uint32_t w = std::max<uint32_t>(1u, InferConstraintExprWidth(*e));
    widths.push_back(w);
    total_w64 += w;
    if (!std::holds_alternative<ir::CConstExpr>(e->node)) {
      all_const = false;
    }
  }
  if (total_w64 == 0u || total_w64 > 4096u) {
    return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                       "concatenation width out of range in constraint", loc));
  }
  const auto total_w = static_cast<uint32_t>(total_w64);
  if (all_const) {
    Logic4 acc = Logic4::Zero(total_w, false);
    uint32_t shift = 0u;
    for (size_t k = elems.size(); k-- > 0u;) {
      const Logic4& cv = std::get<ir::CConstExpr>(elems[k]->node).value;
      for (uint32_t b = 0u; b < widths[k]; ++b) {
        acc.SetBit(shift + b, cv.Bit(b));
      }
      shift += widths[k];
    }
    return make_node(ir::CConstExpr{.value = std::move(acc)});
  }
  if (elems.size() == 1u) {
    return make_node(
        ir::CCastExpr{.target_width = widths[0], .target_signed = false, .operand = elems[0]});
  }
  ir::ConstraintExprPtr acc;
  uint32_t shift = 0u;
  for (size_t k = elems.size(); k-- > 0u;) {
    ir::ConstraintExprPtr part = make_node(
        ir::CCastExpr{.target_width = widths[k], .target_signed = false, .operand = elems[k]});
    if (total_w > widths[k]) {
      part = make_node(ir::CCastExpr{
          .target_width = total_w, .target_signed = false, .operand = std::move(part)});
    }
    if (shift > 0u) {
      auto sh_amt = make_node(ir::CConstExpr{.value = Logic4::FromU64(32u, shift, false)});
      part = make_node(ir::CBinaryExpr{
          .op = ir::CBinaryOp::kShl, .lhs = std::move(part), .rhs = std::move(sh_amt)});
    }
    acc = acc ? make_node(ir::CBinaryExpr{
                    .op = ir::CBinaryOp::kBitOr, .lhs = std::move(acc), .rhs = std::move(part)})
              : std::move(part);
    shift += widths[k];
  }
  return acc;
}

void Lowerer::CollectOutOfBlockConstraints(const lang::ElaboratedInstance& inst,
                                           std::vector<const lang::ConstraintDecl*>& out) const {
  for (const lang::ConstraintDecl* c : inst.OutOfBlockConstraints()) {
    out.push_back(c);
  }
  for (const lang::ElaboratedInstance& ch : inst.children) {
    CollectOutOfBlockConstraints(ch, out);
  }
}

void Lowerer::BuildAllConstraintClassIrs() {
  std::vector<const lang::ConstraintDecl*> out_of_block;
  out_of_block.reserve(elab_.unit_constraints.size());
  for (const lang::ConstraintDecl* c : elab_.unit_constraints) {
    out_of_block.push_back(c);
  }
  for (const auto& [pname, pdecl] : elab_.packages) {
    (void)pname;
    for (const lang::ModuleItem& item : pdecl->items) {
      if (const auto* c = std::get_if<lang::ConstraintDecl>(&item.node); c != nullptr) {
        out_of_block.push_back(c);
      }
    }
  }
  for (const lang::ElaboratedInstance& root : elab_.roots) {
    CollectOutOfBlockConstraints(root, out_of_block);
  }

  for (size_t i = 0; i < design_.classes.size(); ++i) {
    const ir::SimClassDef& def = design_.classes[i];
    std::vector<size_t> chain;
    size_t cur = i;
    for (size_t guard = 0; guard < 32; ++guard) {
      chain.push_back(cur);
      if (!design_.classes[cur].base_class.IsValid()) {
        break;
      }
      cur = design_.classes[cur].base_class.Index();
    }
    std::ranges::reverse(chain);

    bool has_crv = false;
    for (const ir::ClassFieldMeta& fm : def.fields) {
      if (fm.rand_qual != ir::RandQualifier::kNone) {
        has_crv = true;
        break;
      }
    }

    // Collect constraints in inheritance order (derived name overrides base name).
    std::vector<std::string> block_order;
    std::unordered_map<std::string, const lang::ConstraintDecl*> block_by_name;
    for (size_t ci : chain) {
      const lang::ClassDecl* cls_decl = class_ast_by_id_[ci];
      for (const lang::ConstraintDecl& cd : cls_decl->constraints) {
        if (cd.is_extern && cd.items.empty()) {
          continue;
        }
        if (!block_by_name.contains(cd.name)) {
          block_order.push_back(cd.name);
        }
        block_by_name[cd.name] = &cd;
        has_crv = true;
      }
      for (const lang::ConstraintDecl* oob : out_of_block) {
        if (oob->class_scope == cls_decl->name) {
          if (!block_by_name.contains(oob->name)) {
            block_order.push_back(oob->name);
          }
          block_by_name[oob->name] = oob;
          has_crv = true;
        }
      }
    }

    if (!has_crv) {
      continue;
    }

    ir::ConstraintClassIR ccir;
    ccir.class_id = def.id;
    ccir.name = def.name;
    for (const ir::ClassFieldMeta& fm : def.fields) {
      if (fm.hvl_kind == ir::HvlKind::kClassObject && fm.class_id.IsValid()) {
        // IEEE 1800-2023 §18.4: randomization never modifies class handles; reachable non-null
        // `rand` sub-objects are flattened dynamically by dynamic runtime class_id at solve time.
        continue;
      }
      const bool is_arr_or_q = fm.is_array || fm.hvl_kind == ir::HvlKind::kQueue ||
                               fm.hvl_kind == ir::HvlKind::kDynArray;
      const uint32_t ew = is_arr_or_q ? std::max<uint32_t>(1u, fm.elem_width) : fm.width;
      const bool is_handle_elem = fm.class_id.IsValid();
      ccir.fields.push_back(ir::RandFieldDecl{
          .name = fm.name,
          .field_index = fm.field_index,
          .width = ew,
          .is_signed = is_arr_or_q ? fm.elem_signed : fm.is_signed,
          .qual = is_handle_elem ? ir::RandQualifier::kNone : fm.rand_qual,
          .is_array = is_arr_or_q,
          .is_dynamic_array =
              fm.is_dynamic_array || (fm.hvl_kind == ir::HvlKind::kQueue && !is_handle_elem &&
                                      fm.rand_qual != ir::RandQualifier::kNone),
          .fixed_array_size = fm.fixed_array_size,
          .elem_width = ew,
          .elem_signed = fm.elem_signed,
          .loc = SourceLoc::Unknown(),
      });
    }

    current_class_ = def.id;
    const std::string cls_pkg = (i < class_pkg_by_id_.size()) ? class_pkg_by_id_[i] : std::string{};
    std::vector<std::pair<std::string, ir::IrExprPtr>> unused_captures;
    for (const std::string& bname : block_order) {
      const lang::ConstraintDecl* cd = block_by_name[bname];
      ir::ConstraintBlockIR blk;
      blk.name = cd->name;
      blk.is_soft = cd->is_soft;
      blk.enabled_by_default = true;
      blk.loc = cd->loc;
      std::unordered_map<std::string, std::pair<uint32_t, bool>> iter_vars;
      for (const lang::AstConstraintItem& item : cd->items) {
        if (auto lowered = LowerConstraintItem(item, &def, nullptr, std::nullopt, nullptr, cls_pkg,
                                               iter_vars, unused_captures);
            lowered.has_value()) {
          blk.items.push_back(std::move(*lowered));
        }
      }
      ccir.constraints.push_back(std::move(blk));
    }
    // IEEE 1800-2023 §6.19 / §18.5: Implicitly restrict active `rand`/`randc` enum fields
    // (and enum arrays) to their declared enum member values.
    ir::ConstraintBlockIR enum_blk;
    enum_blk.name = "__svpp_enum_domains";
    enum_blk.is_soft = false;
    enum_blk.enabled_by_default = true;
    for (const ir::ClassFieldMeta& fm : def.fields) {
      if (fm.rand_qual == ir::RandQualifier::kNone || fm.class_id.IsValid()) {
        continue;
      }
      const bool is_arr_or_q = fm.is_array || fm.hvl_kind == ir::HvlKind::kQueue ||
                               fm.hvl_kind == ir::HvlKind::kDynArray;
      const std::optional<uint32_t> eid = fm.enum_id;
      if (!eid.has_value() || *eid >= design_.enums.size() || design_.enums[*eid].members.empty()) {
        continue;
      }
      const ir::SimEnumDef& edef = design_.enums[*eid];
      std::vector<ir::CInsideRange> ranges;
      ranges.reserve(edef.members.size());
      for (const auto& [mname, mval] : edef.members) {
        (void)mname;
        auto cv = std::make_shared<ir::ConstraintExpr>(
            ir::ConstraintExpr{.node = ir::CConstExpr{.value = mval}, .loc = SourceLoc::Unknown()});
        ranges.push_back(ir::CInsideRange{.low = cv, .high = nullptr});
      }
      if (!is_arr_or_q) {
        auto target = std::make_shared<ir::ConstraintExpr>(ir::ConstraintExpr{
            .node = ir::CVarRefExpr{.name = fm.name, .width = fm.width, .is_signed = fm.is_signed},
            .loc = SourceLoc::Unknown()});
        auto ins = std::make_shared<ir::ConstraintExpr>(ir::ConstraintExpr{
            .node = ir::CInsideExpr{.value = std::move(target), .ranges = std::move(ranges)},
            .loc = SourceLoc::Unknown()});
        enum_blk.items.push_back(ir::ConstraintItem{
            .node = ir::ConstraintExprItem{.expr = std::move(ins), .is_soft = false},
            .loc = SourceLoc::Unknown()});
      } else {
        const std::string ivar = "__enum_i";
        auto idx_e = std::make_shared<ir::ConstraintExpr>(ir::ConstraintExpr{
            .node = ir::CVarRefExpr{.name = ivar, .width = 32u, .is_signed = true},
            .loc = SourceLoc::Unknown()});
        auto elem = std::make_shared<ir::ConstraintExpr>(ir::ConstraintExpr{
            .node = ir::CArrayIndexExpr{.array_name = fm.name,
                                        .index = std::move(idx_e),
                                        .elem_width = std::max<uint32_t>(1u, fm.elem_width),
                                        .elem_signed = fm.elem_signed},
            .loc = SourceLoc::Unknown()});
        auto ins = std::make_shared<ir::ConstraintExpr>(ir::ConstraintExpr{
            .node = ir::CInsideExpr{.value = std::move(elem), .ranges = std::move(ranges)},
            .loc = SourceLoc::Unknown()});
        ir::ForeachConstraintItem fe;
        fe.array_name = fm.name;
        fe.iter_var = ivar;
        fe.body.push_back(ir::ConstraintItem{
            .node = ir::ConstraintExprItem{.expr = std::move(ins), .is_soft = false},
            .loc = SourceLoc::Unknown()});
        enum_blk.items.push_back(
            ir::ConstraintItem{.node = std::move(fe), .loc = SourceLoc::Unknown()});
      }
    }
    if (!enum_blk.items.empty()) {
      ccir.constraints.push_back(std::move(enum_blk));
    }
    current_class_ = ClassId::Invalid();
    design_.constraint_classes.push_back(std::move(ccir));
  }
}

Result<ir::ConstraintItem> Lowerer::LowerConstraintItem(
    const lang::AstConstraintItem& item, const ir::SimClassDef* target_cls,
    const std::unordered_map<std::string, ir::RandFieldDecl>* adhoc_fields,
    std::optional<size_t> sidx, LocalFrameBuilder* fb, const std::string& pkg_ctx,
    std::unordered_map<std::string, std::pair<uint32_t, bool>>& iter_vars,
    std::vector<std::pair<std::string, ir::IrExprPtr>>& captures) {
  return std::visit(
      [&](const auto& node) -> Result<ir::ConstraintItem> {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, lang::AstConstraintExpr>) {
          SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr e,
                                LowerConstraintExpr(*node.expr, target_cls, adhoc_fields, sidx, fb,
                                                    pkg_ctx, iter_vars, captures));
          return ir::ConstraintItem{
              .node = ir::ConstraintExprItem{.expr = std::move(e),
                                             .is_soft = node.is_soft,
                                             .is_disable_soft = node.is_disable_soft},
              .loc = item.loc,
          };
        } else if constexpr (std::is_same_v<T, lang::AstDistConstraint>) {
          SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr tgt,
                                LowerConstraintExpr(*node.target, target_cls, adhoc_fields, sidx,
                                                    fb, pkg_ctx, iter_vars, captures));
          ir::DistConstraintItem dc;
          dc.target = std::move(tgt);
          dc.is_soft = node.is_soft;
          for (const lang::AstDistItem& di : node.items) {
            SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr lo,
                                  LowerConstraintExpr(*di.low, target_cls, adhoc_fields, sidx, fb,
                                                      pkg_ctx, iter_vars, captures));
            ir::ConstraintExprPtr hi;
            if (di.high != nullptr) {
              SVPP_ASSIGN_OR_RETURN(
                  hi, LowerConstraintExpr(*di.high, target_cls, adhoc_fields, sidx, fb, pkg_ctx,
                                          iter_vars, captures));
            }
            SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr w,
                                  LowerConstraintExpr(*di.weight, target_cls, adhoc_fields, sidx,
                                                      fb, pkg_ctx, iter_vars, captures));
            dc.items.push_back(ir::DistItemIR{
                .low = std::move(lo),
                .high = std::move(hi),
                .weight = std::move(w),
                .kind =
                    di.is_per_range ? ir::DistWeightKind::kPerRange : ir::DistWeightKind::kPerValue,
            });
          }
          return ir::ConstraintItem{.node = std::move(dc), .loc = item.loc};
        } else if constexpr (std::is_same_v<T, lang::AstSolveOrder>) {
          return ir::ConstraintItem{
              .node = ir::SolveOrderItem{.before = node.before, .after = node.after},
              .loc = item.loc,
          };
        } else if constexpr (std::is_same_v<T, lang::AstImplicationConstraint>) {
          SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr c,
                                LowerConstraintExpr(*node.cond, target_cls, adhoc_fields, sidx, fb,
                                                    pkg_ctx, iter_vars, captures));
          ir::ImplicationConstraintItem imp;
          imp.cond = std::move(c);
          for (const lang::AstConstraintItem& sub : node.body) {
            SVPP_ASSIGN_OR_RETURN(ir::ConstraintItem sub_ir,
                                  LowerConstraintItem(sub, target_cls, adhoc_fields, sidx, fb,
                                                      pkg_ctx, iter_vars, captures));
            imp.body.push_back(std::move(sub_ir));
          }
          return ir::ConstraintItem{.node = std::move(imp), .loc = item.loc};
        } else if constexpr (std::is_same_v<T, lang::AstIfElseConstraint>) {
          SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr c,
                                LowerConstraintExpr(*node.cond, target_cls, adhoc_fields, sidx, fb,
                                                    pkg_ctx, iter_vars, captures));
          ir::IfElseConstraintItem ie;
          ie.cond = std::move(c);
          for (const lang::AstConstraintItem& sub : node.then_body) {
            SVPP_ASSIGN_OR_RETURN(ir::ConstraintItem sub_ir,
                                  LowerConstraintItem(sub, target_cls, adhoc_fields, sidx, fb,
                                                      pkg_ctx, iter_vars, captures));
            ie.then_body.push_back(std::move(sub_ir));
          }
          for (const lang::AstConstraintItem& sub : node.else_body) {
            SVPP_ASSIGN_OR_RETURN(ir::ConstraintItem sub_ir,
                                  LowerConstraintItem(sub, target_cls, adhoc_fields, sidx, fb,
                                                      pkg_ctx, iter_vars, captures));
            ie.else_body.push_back(std::move(sub_ir));
          }
          return ir::ConstraintItem{.node = std::move(ie), .loc = item.loc};
        } else if constexpr (std::is_same_v<T, lang::AstUniqueConstraint>) {
          ir::UniqueConstraintItem uq;
          for (const lang::ExprPtr& t : node.targets) {
            SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr te,
                                  LowerConstraintExpr(*t, target_cls, adhoc_fields, sidx, fb,
                                                      pkg_ctx, iter_vars, captures));
            uq.targets.push_back(std::move(te));
          }
          return ir::ConstraintItem{.node = std::move(uq), .loc = item.loc};
        } else if constexpr (std::is_same_v<T, lang::AstForeachConstraint>) {
          ir::ForeachConstraintItem fe;
          fe.array_name = node.array_name;
          if (fe.array_name.starts_with("this.")) {
            fe.array_name.erase(0, 5u);
          }
          fe.iter_var = node.iter_var;
          const auto prev = iter_vars;
          iter_vars.insert_or_assign(node.iter_var, std::make_pair(32u, true));
          for (const lang::AstConstraintItem& sub : node.body) {
            SVPP_ASSIGN_OR_RETURN(ir::ConstraintItem sub_ir,
                                  LowerConstraintItem(sub, target_cls, adhoc_fields, sidx, fb,
                                                      pkg_ctx, iter_vars, captures));
            fe.body.push_back(std::move(sub_ir));
          }
          iter_vars = prev;
          return ir::ConstraintItem{.node = std::move(fe), .loc = item.loc};
        }
      },
      item.node);
}

const ir::SimClassDef* Lowerer::InferClassDefOfExpr(const lang::Expr& e, std::optional<size_t> sidx,
                                                    const LocalFrameBuilder* fb) const {
  if (const ir::SimClassDef* r = ResolveExprClassDef(e, sidx, fb); r != nullptr) {
    return r;
  }
  auto by_id = [&](ClassId cid) -> const ir::SimClassDef* {
    return (cid.IsValid() && cid.Index() < design_.classes.size()) ? &design_.classes[cid.Index()]
                                                                   : nullptr;
  };
  auto lookup_plain = [&](std::string_view n) -> const ir::SimClassDef* {
    if (n.empty())
      return nullptr;
    if (const auto cid = LookupClassByName(n, sidx))
      return by_id(*cid);
    const size_t sep = n.rfind("::");
    return (sep != std::string_view::npos && LookupClassByName(n.substr(sep + 2u), sidx))
               ? by_id(*LookupClassByName(n.substr(sep + 2u), sidx))
               : nullptr;
  };
  auto lookup_cls_env = [&](ClassId st, const std::string& k) -> const ir::SimClassDef* {
    for (uint32_t g = 0u; g < 32u && st.IsValid() && st.Index() < design_.classes.size();
         ++g, st = design_.classes[st.Index()].base_class) {
      if (st.Index() >= class_param_envs_.size())
        continue;
      const auto& pe = class_param_envs_[st.Index()];
      for (const auto* m : {&pe.type_params, &pe.typedefs})
        if (const auto it = m->find(k); it != m->end())
          if (const auto* r = lookup_plain(it->second.type_name))
            return r;
    }
    return nullptr;
  };
  auto lookup_pkg_td = [&](const std::string& p, const std::string& k) -> const ir::SimClassDef* {
    const auto pit = elab_.package_typedefs.find(p);
    if (pit == elab_.package_typedefs.end())
      return nullptr;
    const auto tit = pit->second.find(k);
    return (tit != pit->second.end()) ? lookup_plain(tit->second.type_name) : nullptr;
  };
  auto by_name = [&](std::string_view tn) -> const ir::SimClassDef* {
    if (const auto* r = lookup_plain(tn))
      return r;
    if (tn.empty())
      return nullptr;
    const std::string k(tn);
    if (const size_t sep = tn.rfind("::"); sep != std::string_view::npos)
      if (const auto* r = lookup_pkg_td(std::string(tn.substr(0, sep)), k.substr(sep + 2u)))
        return r;
    if (const auto* r = lookup_cls_env(current_class_, k))
      return r;
    if (const auto bit = block_typedefs_.find(k); bit != block_typedefs_.end())
      if (const auto* r = lookup_plain(bit->second.type_name))
        return r;
    if (!current_pkg_ctx_.empty())
      if (const auto* r = lookup_pkg_td(current_pkg_ctx_, k))
        return r;
    const ir::SimClassDef* imp_r = nullptr;
    if (ForEachLocalImportPkg(
            tn, [&](const std::string& p) { return (imp_r = lookup_pkg_td(p, k)) != nullptr; }, fb))
      return imp_r;
    const auto ait = all_package_typedefs_.find(k);
    return (ait != all_package_typedefs_.end()) ? lookup_plain(ait->second->type_name) : nullptr;
  };
  auto class_member = [&](const ir::SimClassDef* cls,
                          const std::string& nm) -> const ir::SimClassDef* {
    if (!cls)
      return nullptr;
    if (const auto fit = cls->field_index.find(nm); fit != cls->field_index.end()) {
      if (const auto* r = by_id(cls->fields[fit->second].class_id))
        return r;
      if (cls->id.Index() < class_field_types_.size())
        if (const auto tit = class_field_types_[cls->id.Index()].find(nm);
            tit != class_field_types_[cls->id.Index()].end())
          if (const auto* r = by_name(tit->second.type_name))
            return r;
    }
    for (ClassId w = cls->id; w.IsValid() && w.Index() < design_.classes.size();
         w = design_.classes[w.Index()].base_class)
      if (const auto sf = design_.classes[w.Index()].static_fields.find(nm);
          sf != design_.classes[w.Index()].static_fields.end())
        return by_id(design_.signals[sf->second.Index()].class_id);
    return nullptr;
  };
  if (const auto* id = std::get_if<lang::IdentExpr>(&e.node); id != nullptr) {
    if (fb != nullptr) {
      if (const auto it = fb->slot_by_name.find(id->name); it != fb->slot_by_name.end())
        if (const auto* r = by_id((*fb->slots)[it->second].class_id))
          return r;
      if (const auto sit = fb->static_signals.find(id->name); sit != fb->static_signals.end())
        if (const auto* r = by_id(design_.signals[sit->second.Index()].class_id))
          return r;
      if (const auto tit = fb->type_by_name.find(id->name); tit != fb->type_by_name.end())
        if (const auto* r = by_name(tit->second.type_name))
          return r;
      if (const auto stit = fb->static_types.find(id->name); stit != fb->static_types.end())
        if (const auto* r = by_name(stit->second.type_name))
          return r;
    }
    if (current_class_.IsValid())
      if (const auto* r = class_member(&design_.classes[current_class_.Index()], id->name))
        return r;
    if (sidx.has_value()) {
      const ScopeContext& sc = scopes_[*sidx];
      if (const auto it = sc.signals.find(id->name); it != sc.signals.end())
        if (const auto* r = by_id(design_.signals[it->second.Index()].class_id))
          return r;
      if (const auto tit = sc.signal_types.find(id->name); tit != sc.signal_types.end())
        if (const auto* r = by_name(tit->second.type_name))
          return r;
      if (const auto atit = sc.array_elem_types.find(id->name); atit != sc.array_elem_types.end())
        if (const auto* r = by_name(atit->second.type_name))
          return r;
    }
    for (const std::string& pname :
         {std::string(id->package_scope), current_pkg_ctx_, std::string("$unit")}) {
      if (pname.empty())
        continue;
      if (const auto pit = pkg_signals_.find(pname); pit != pkg_signals_.end())
        if (const auto sit = pit->second.find(id->name); sit != pit->second.end())
          if (const auto* r = by_id(design_.signals[sit->second.Index()].class_id))
            return r;
    }
    return nullptr;
  }
  if (const auto* mem = std::get_if<lang::MemberExpr>(&e.node);
      mem != nullptr && mem->base != nullptr) {
    return class_member(InferClassDefOfExpr(*mem->base, sidx, fb), mem->member);
  }
  if (const auto* ix = std::get_if<lang::IndexExpr>(&e.node);
      ix != nullptr && ix->base != nullptr) {
    return InferClassDefOfExpr(*ix->base, sidx, fb);
  }
  if (const auto* call = std::get_if<lang::CallExpr>(&e.node);
      call != nullptr && call->callee != nullptr) {
    auto ret_cls_of_sub = [&](uint32_t sub_id) -> const ir::SimClassDef* {
      if (sub_id < design_.subprograms.size()) {
        const ir::SimSubprogram& sub = design_.subprograms[sub_id];
        if (!sub.returns_void && sub.return_slot < sub.locals.size()) {
          if (const auto* r = by_id(sub.locals[sub.return_slot].class_id); r != nullptr) {
            return r;
          }
        }
      }
      for (const PendingSubprogram& ps : pending_subprograms_) {
        if (ps.id == sub_id && ps.decl != nullptr) {
          const auto& rt = ps.decl->return_type;
          if (const auto* r = lookup_cls_env(ps.owner_class, rt.type_name))
            return r;
          if (!rt.package_name.empty())
            if (const auto* r = lookup_pkg_td(rt.package_name, rt.type_name))
              return r;
          if (!ps.pkg_name.empty())
            if (const auto* r = lookup_pkg_td(ps.pkg_name, rt.type_name))
              return r;
          return by_name(rt.type_name);
        }
      }
      return nullptr;
    };
    if (const auto* cid = std::get_if<lang::IdentExpr>(&call->callee->node); cid != nullptr) {
      if (cid->name == "create" && cid->scope_chain.size() >= 2u &&
          cid->scope_chain.back().name == "type_id") {
        if (auto cloned = CloneAstExpr(call->callee.get()); cloned != nullptr) {
          if (auto* clid = std::get_if<lang::IdentExpr>(&cloned->node); clid != nullptr) {
            std::vector<lang::ScopeSegment> prefix;
            prefix.reserve(clid->scope_chain.size() - 1u);
            for (size_t i = 0; i + 1u < clid->scope_chain.size(); ++i) {
              prefix.push_back(std::move(clid->scope_chain[i]));
            }
            if (const auto scid = ResolveScopedClassChain(prefix, clid->package_scope, sidx);
                scid.has_value()) {
              return by_id(*scid);
            }
          }
        }
      }
      if (const auto sub_id = TryResolveScopedClassMethod(*cid, sidx); sub_id.has_value()) {
        return ret_cls_of_sub(*sub_id);
      }
      if (const auto sub_id =
              ResolveSubprogram(cid->package_scope, cid->name, sidx, current_pkg_ctx_);
          sub_id.has_value()) {
        return ret_cls_of_sub(*sub_id);
      }
      if (cid->package_scope.empty() && cid->scope_chain.empty() && current_class_.IsValid()) {
        const ir::SimClassDef& cur = design_.classes[current_class_.Index()];
        if (const auto mit = cur.vtable.find(cid->name); mit != cur.vtable.end()) {
          return ret_cls_of_sub(mit->second);
        }
      }
    } else if (const auto* mem = std::get_if<lang::MemberExpr>(&call->callee->node);
               mem != nullptr && mem->base != nullptr) {
      if (const ir::SimClassDef* bcls = InferClassDefOfExpr(*mem->base, sidx, fb);
          bcls != nullptr) {
        if (const auto mit = bcls->vtable.find(mem->member); mit != bcls->vtable.end()) {
          return ret_cls_of_sub(mit->second);
        }
        if (mem->member == "pop_front" || mem->member == "pop_back") {
          return bcls;
        }
      }
    }
  }
  return nullptr;
}

Result<ir::RandomizeIrExpr> Lowerer::LowerRandomizeCall(const lang::CallExpr& call,
                                                        std::optional<size_t> sidx,
                                                        LocalFrameBuilder* fb,
                                                        const std::string& pkg_ctx) {
  ir::RandomizeIrExpr re;
  const ir::SimClassDef* target_cls = nullptr;
  const lang::Expr* receiver_ast = nullptr;
  std::unordered_map<std::string, ir::RandFieldDecl> adhoc_map;

  if (const auto* id = std::get_if<lang::IdentExpr>(&call.callee->node);
      id != nullptr && id->name == "randomize") {
    if (id->package_scope == "std" || (!current_class_.IsValid() && !call.args.empty())) {
      re.is_std_randomize = true;
      for (size_t i = 0; i < call.args.size(); ++i) {
        SVPP_ASSIGN_OR_RETURN(ir::IrLvalue lv, LowerLvalue(*call.args[i], sidx, fb));
        std::string tname = fmt::format("__arg_{}", i);
        if (const auto* aid = std::get_if<lang::IdentExpr>(&call.args[i]->node); aid != nullptr) {
          tname = aid->name;
        }
        ir::RandFieldDecl decl{
            .name = tname,
            .field_index = static_cast<uint32_t>(i),
            .width = lv.width,
            .is_signed = lv.is_signed,
            .qual = ir::RandQualifier::kRand,
            .loc = call.args[i]->loc,
        };
        adhoc_map.emplace(tname, decl);
        re.std_targets.push_back(std::move(lv));
        re.std_target_names.push_back(tname);
        re.std_target_decls.push_back(std::move(decl));
      }
    } else {
      // Bare `randomize(...)` inside a class method -> `this.randomize(...)`.
      re.is_std_randomize = false;
      re.receiver = std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::ThisIrExpr{}, .loc = call.callee->loc});
      if (current_class_.IsValid()) {
        target_cls = &design_.classes[current_class_.Index()];
      }
    }
  } else if (const auto* mem = std::get_if<lang::MemberExpr>(&call.callee->node);
             mem != nullptr && mem->member == "randomize") {
    re.is_std_randomize = false;
    receiver_ast = mem->base.get();
    target_cls = InferClassDefOfExpr(*mem->base, sidx, fb);
    SVPP_ASSIGN_OR_RETURN(re.receiver, LowerExpr(*mem->base, sidx, fb, nullptr, pkg_ctx));
  }

  // IEEE 1800-2023 §18.11: `randomize(null)` checks constraints without randomizing;
  // `randomize(f1, f2)` (bare or via handle) randomizes only the named fields.
  if (!re.is_std_randomize) {
    if (call.args.size() == 1u && std::holds_alternative<lang::NullExpr>(call.args[0]->node)) {
      re.check_only = true;
    } else {
      for (const lang::ExprPtr& arg : call.args) {
        if (const auto* aid = std::get_if<lang::IdentExpr>(&arg->node); aid != nullptr) {
          re.only_fields.push_back(aid->name);
        }
      }
    }
  }

  if (call.has_with_clause) {
    struct ScopedRandReceiver {
      const lang::Expr*& slot;
      const lang::Expr* prev;
      ScopedRandReceiver(const lang::Expr*& s, const lang::Expr* next) noexcept : slot(s), prev(s) {
        slot = next;
      }
      ~ScopedRandReceiver() noexcept { slot = prev; }
    } recv_guard(ActiveRandReceiverSlot(), receiver_ast);

    ir::ConstraintBlockIR blk;
    blk.name = "__inline_with";
    blk.enabled_by_default = true;
    std::unordered_map<std::string, std::pair<uint32_t, bool>> iter_vars;
    for (const lang::AstConstraintItem& item : call.with_constraints) {
      SVPP_ASSIGN_OR_RETURN(
          ir::ConstraintItem ci,
          LowerConstraintItem(item, target_cls, re.is_std_randomize ? &adhoc_map : nullptr, sidx,
                              fb, pkg_ctx, iter_vars, re.captured_state));
      blk.items.push_back(std::move(ci));
    }
    re.inline_constraint = std::move(blk);
  }
  return re;
}

}  // namespace svpp::frontend::detail
