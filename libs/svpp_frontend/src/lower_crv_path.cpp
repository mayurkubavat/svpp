/**
 * @file lower_crv_path.cpp
 * @brief Indexed object-array CRV path lowering (`foreach`, element indexing, `.size()`) and
 *        class static property / static array lowering helpers.
 */
#include <fmt/format.h>

#include <algorithm>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "lower_crv_assoc.hpp"
#include "lower_crv_util.hpp"

namespace svpp::frontend::detail {

const lang::Expr*& ActiveRandReceiverSlot() noexcept;
bool MatchesRandReceiver(const lang::Expr& e, const lang::Expr* recv,
                         const ir::SimClassDef* root_cls) noexcept;
std::pair<const lang::Expr*, std::vector<const lang::Expr*>> UnwindIndexExprChain(
    const lang::Expr& expr);
bool IsAllFixedMultiDim(std::span<const ir::ClassFieldDim> udims) noexcept;
bool IsAllFixedDims(std::span<const ir::ClassFieldDim> udims) noexcept;
ir::ConstraintExprPtr BuildFlattenedMultiDimIndexExpr(
    std::span<const ir::ClassFieldDim> udims, std::vector<ir::ConstraintExprPtr> lowered_idxs,
    SourceLoc loc);
std::optional<std::pair<const lang::ResolvedStructField*, uint32_t>> LookupPackedStructTail(
    const lang::ResolvedType& rt, const std::vector<std::string>& rev_tail) noexcept;

namespace {

struct PathStep {
  bool is_index = false;
  std::string member;
  std::vector<const lang::Expr*> idxs;
};

struct ParsedCrvPathHop {
  std::string array_name;
  const ir::ClassFieldMeta* field = nullptr;
  std::vector<const lang::Expr*> idxs;
  std::string member_suffix;
};

struct ResolvedCrvIndexedPath {
  std::vector<ParsedCrvPathHop> outer_hops;
  std::string logical_name;
  const ir::ClassFieldMeta* leaf = nullptr;
  const ir::SimClassDef* leaf_owner = nullptr;
  std::vector<const lang::Expr*> leaf_idxs;
  std::vector<std::string> packed_tail;
};

[[nodiscard]] ir::ConstraintExprPtr MkNode(ir::ConstraintExprVariant v, SourceLoc loc) {
  return std::make_shared<ir::ConstraintExpr>(ir::ConstraintExpr{.node = std::move(v), .loc = loc});
}

[[nodiscard]] std::optional<ResolvedCrvIndexedPath> ParseCrvIndexedPath(
    const lang::Expr& expr, const ir::SimClassDef* root_cls,
    const std::vector<ir::SimClassDef>& classes) {
  if (root_cls == nullptr) {
    return std::nullopt;
  }
  const lang::Expr* recv = ActiveRandReceiverSlot();
  std::vector<PathStep> steps;
  const lang::Expr* cur = &expr;
  bool rooted = false;
  bool saw_index = false;
  for (size_t d = 0u; d < 48u && cur != nullptr; ++d) {
    if (!steps.empty() && MatchesRandReceiver(*cur, recv, root_cls)) {
      rooted = true;
      break;
    }
    if (const auto* mem = std::get_if<lang::MemberExpr>(&cur->node); mem != nullptr) {
      steps.push_back(PathStep{.is_index = false, .member = mem->member, .idxs = {}});
      cur = mem->base.get();
    } else if (std::holds_alternative<lang::IndexExpr>(cur->node)) {
      auto [base, idxs] = UnwindIndexExprChain(*cur);
      if (base == nullptr || idxs.empty()) {
        return std::nullopt;
      }
      saw_index = true;
      steps.push_back(PathStep{.is_index = true, .member = {}, .idxs = std::move(idxs)});
      cur = base;
    } else if (std::holds_alternative<lang::ThisExpr>(cur->node)) {
      rooted = true;
      break;
    } else if (const auto* id = std::get_if<lang::IdentExpr>(&cur->node);
               id != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
      steps.push_back(PathStep{.is_index = false, .member = id->name, .idxs = {}});
      rooted = true;
      break;
    } else {
      return std::nullopt;
    }
  }
  if (!rooted || !saw_index || steps.empty()) {
    return std::nullopt;
  }
  std::ranges::reverse(steps);

  const ir::SimClassDef* cur_cls = root_cls;
  const ir::ClassFieldMeta* cur_fm = nullptr;
  const ir::SimClassDef* cur_fm_owner = nullptr;
  std::string cur_dotted;
  std::string logical_name;
  std::vector<ParsedCrvPathHop> hops;
  std::vector<const lang::Expr*> leaf_idxs;
  std::vector<std::string> packed_tail;

  for (const PathStep& st : steps) {
    if (!st.is_index) {
      if (cur_fm != nullptr && !cur_fm->class_id.IsValid()) {
        packed_tail.push_back(st.member);
        continue;
      }
      if (cur_fm != nullptr) {
        if (cur_fm->hvl_kind != ir::HvlKind::kClassObject || !cur_fm->class_id.IsValid() ||
            cur_fm->class_id.Index() >= classes.size()) {
          return std::nullopt;
        }
        cur_cls = &classes[cur_fm->class_id.Index()];
      }
      if (cur_cls == nullptr) {
        return std::nullopt;
      }
      const auto fit = cur_cls->field_index.find(st.member);
      if (fit == cur_cls->field_index.end() || fit->second >= cur_cls->fields.size()) {
        return std::nullopt;
      }
      cur_fm_owner = cur_cls;
      cur_fm = &cur_cls->fields[fit->second];
      if (!cur_dotted.empty()) {
        cur_dotted.push_back('.');
      }
      cur_dotted.append(cur_fm->name);
      if (!logical_name.empty()) {
        logical_name.push_back('.');
      }
      logical_name.append(cur_fm->name);
    } else {
      if (cur_fm == nullptr || !packed_tail.empty() || !leaf_idxs.empty()) {
        return std::nullopt;
      }
      if (!IsCrvArrayLikeField(*cur_fm)) {
        return std::nullopt;
      }
      const auto& udims = cur_fm->unpacked_dims;
      if (st.idxs.size() != 1u && !(st.idxs.size() == udims.size() && IsAllFixedMultiDim(udims))) {
        return std::nullopt;
      }
      if (cur_fm->class_id.IsValid() && cur_fm->class_id.Index() < classes.size()) {
        hops.push_back(ParsedCrvPathHop{
            .array_name = std::move(cur_dotted),
            .field = cur_fm,
            .idxs = st.idxs,
            .member_suffix = {},
        });
        cur_cls = &classes[cur_fm->class_id.Index()];
        cur_fm = nullptr;
        cur_fm_owner = nullptr;
        cur_dotted.clear();
      } else {
        if (hops.empty()) {
          return std::nullopt;
        }
        hops.back().member_suffix = std::move(cur_dotted);
        cur_dotted.clear();
        leaf_idxs = st.idxs;
      }
    }
  }

  if (hops.empty() || cur_fm == nullptr) {
    return std::nullopt;
  }
  if (leaf_idxs.empty() && !cur_dotted.empty()) {
    hops.back().member_suffix = std::move(cur_dotted);
  }
  return ResolvedCrvIndexedPath{
      .outer_hops = std::move(hops),
      .logical_name = std::move(logical_name),
      .leaf = cur_fm,
      .leaf_owner = cur_fm_owner,
      .leaf_idxs = std::move(leaf_idxs),
      .packed_tail = std::move(packed_tail),
  };
}

[[nodiscard]] Result<ir::ConstraintExprPtr> LowerAndNormalizeIdxs(
    const ir::ClassFieldMeta& fm, const std::vector<const lang::Expr*>& idxs,
    const CrvLowerSubExprFn& lower_sub, SourceLoc loc) {
  std::vector<ir::ConstraintExprPtr> lowered;
  lowered.reserve(idxs.size());
  for (const lang::Expr* idx_ast : idxs) {
    SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr ie, lower_sub(*idx_ast));
    lowered.push_back(std::move(ie));
  }
  const auto& udims = fm.unpacked_dims;
  if (idxs.size() == udims.size() && IsAllFixedDims(udims)) {
    return BuildFlattenedMultiDimIndexExpr(udims, std::move(lowered), loc);
  }
  if (idxs.size() == 1u && !fm.is_dynamic_array && fm.hvl_kind != ir::HvlKind::kQueue &&
      fm.hvl_kind != ir::HvlKind::kAssocArray && fm.fixed_array_size > 0u) {
    return NormalizeFixedArrayIdx(fm.fixed_array_size, fm.fixed_array_lo, fm.fixed_array_descending,
                                  std::move(lowered[0]), loc);
  }
  return std::move(lowered[0]);
}

[[nodiscard]] Result<std::vector<ir::CIndexedPathHop>> LowerParsedHops(
    const std::vector<ParsedCrvPathHop>& parsed_hops, const CrvLowerSubExprFn& lower_sub,
    SourceLoc loc) {
  std::vector<ir::CIndexedPathHop> out;
  out.reserve(parsed_hops.size());
  for (const ParsedCrvPathHop& ph : parsed_hops) {
    SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr idx_e,
                          LowerAndNormalizeIdxs(*ph.field, ph.idxs, lower_sub, loc));
    out.push_back(ir::CIndexedPathHop{
        .array_name = ph.array_name,
        .index = std::move(idx_e),
        .member_suffix = ph.member_suffix,
    });
  }
  return out;
}

[[nodiscard]] std::optional<std::string> FormatPackedForeachDim(const lang::ResolvedType& rt,
                                                                size_t pdim) {
  if (!rt.is_packed || rt.width == 0u || rt.width > 4096u) {
    return std::nullopt;
  }
  int64_t pmsb = 0;
  int64_t plsb = 0;
  if (pdim < rt.packed_dims.size()) {
    pmsb = rt.packed_dims[pdim].first;
    plsb = rt.packed_dims[pdim].second;
  } else if (pdim == 0u) {
    const int64_t hi = std::max<int64_t>(rt.msb, rt.lsb);
    const int64_t lo = std::min<int64_t>(rt.msb, rt.lsb);
    pmsb = (hi - lo + 1 == static_cast<int64_t>(rt.width)) ? rt.msb
                                                           : static_cast<int64_t>(rt.width) - 1;
    plsb = (hi - lo + 1 == static_cast<int64_t>(rt.width)) ? rt.lsb : 0;
  } else {
    return std::nullopt;
  }
  const int64_t lo = std::min(pmsb, plsb);
  const uint64_t sz = static_cast<uint64_t>(std::max(pmsb, plsb) - lo + 1);
  return fmt::format("__fixed:{}:{}:{}", lo, sz, pmsb >= plsb ? 1 : 0);
}

[[nodiscard]] bool IsStaticArraySignal(const ir::SimSignal& sig) noexcept {
  return sig.hvl_kind == ir::HvlKind::kDynArray || sig.hvl_kind == ir::HvlKind::kQueue ||
         sig.hvl_kind == ir::HvlKind::kAssocArray;
}

}  // namespace

std::optional<Result<ir::ConstraintItem>> TryLowerCrvIndexedForeach(
    const lang::Expr& array_expr, const std::vector<std::pair<size_t, std::string>>& vars,
    std::vector<ir::ConstraintItem> body, const ir::SimClassDef* target_cls,
    const std::vector<ir::SimClassDef>& classes,
    const std::vector<std::unordered_map<std::string, lang::ResolvedType>>& class_field_types,
    const CrvLowerSubExprFn& lower_sub, SourceLoc loc) {
  auto parsed = ParseCrvIndexedPath(array_expr, target_cls, classes);
  if (!parsed.has_value() || !parsed->leaf_idxs.empty() || !parsed->packed_tail.empty() ||
      parsed->leaf == nullptr) {
    return std::nullopt;
  }
  auto hops_res = LowerParsedHops(parsed->outer_hops, lower_sub, loc);
  if (!hops_res.has_value()) {
    return Result<ir::ConstraintItem>(std::unexpected(std::move(hops_res).error()));
  }
  std::vector<ir::CIndexedPathHop> lowered_hops = std::move(*hops_res);
  if (vars.empty()) {
    return Result<ir::ConstraintItem>(ir::ConstraintItem{
        .node = ir::ForeachConstraintItem{.array_name = parsed->logical_name,
                                          .iter_var = {},
                                          .body = std::move(body),
                                          .outer_hops = std::move(lowered_hops)},
        .loc = loc,
    });
  }
  std::optional<lang::ResolvedType> packed_rt;
  const ir::ClassFieldMeta* fm = parsed->leaf;
  if (fm->owner_class.IsValid() && fm->owner_class.Index() < class_field_types.size()) {
    if (const auto tit = class_field_types[fm->owner_class.Index()].find(fm->name);
        tit != class_field_types[fm->owner_class.Index()].end()) {
      packed_rt = tit->second;
    }
  } else if (parsed->leaf_owner != nullptr &&
             parsed->leaf_owner->id.Index() < class_field_types.size()) {
    if (const auto tit = class_field_types[parsed->leaf_owner->id.Index()].find(fm->name);
        tit != class_field_types[parsed->leaf_owner->id.Index()].end()) {
      packed_rt = tit->second;
    }
  }

  ir::ConstraintItem cur;
  for (size_t k = vars.size(); k-- > 0u;) {
    const auto& [dim_idx, var_name] = vars[k];
    ir::ForeachConstraintItem fe;
    if (dim_idx < fm->unpacked_dims.size() &&
        fm->unpacked_dims[dim_idx].kind == ir::HvlKind::kDynArray &&
        fm->unpacked_dims[dim_idx].fixed_size > 0u) {
      const auto& ud = fm->unpacked_dims[dim_idx];
      fe.array_name =
          fmt::format("__fixed:{}:{}:{}", ud.fixed_lo, ud.fixed_size, ud.fixed_descending ? 1 : 0);
    } else if (dim_idx >= fm->unpacked_dims.size() && packed_rt.has_value()) {
      if (auto pstr = FormatPackedForeachDim(*packed_rt, dim_idx - fm->unpacked_dims.size())) {
        fe.array_name = std::move(*pstr);
      } else {
        fe.array_name = parsed->logical_name;
        fe.outer_hops = lowered_hops;
      }
    } else if (dim_idx == 0u && !fm->is_dynamic_array && fm->hvl_kind != ir::HvlKind::kQueue &&
               fm->hvl_kind != ir::HvlKind::kAssocArray && fm->fixed_array_size > 0u) {
      fe.array_name = fmt::format("__fixed:{}:{}:{}", fm->fixed_array_lo, fm->fixed_array_size,
                                  fm->fixed_array_descending ? 1 : 0);
    } else {
      fe.array_name = parsed->logical_name;
      fe.outer_hops = lowered_hops;
    }
    fe.iter_var = var_name;
    if (k + 1u == vars.size()) {
      fe.body = std::move(body);
    } else {
      fe.body.push_back(std::move(cur));
    }
    cur = ir::ConstraintItem{.node = std::move(fe), .loc = loc};
  }
  return Result<ir::ConstraintItem>(std::move(cur));
}

std::optional<Result<ir::ConstraintExprPtr>> TryLowerCrvIndexedMemberOrElem(
    const lang::Expr& expr, const ir::SimClassDef* target_cls,
    const std::vector<ir::SimClassDef>& classes,
    const std::vector<std::unordered_map<std::string, lang::ResolvedType>>& class_field_types,
    const CrvLowerSubExprFn& lower_sub, SourceLoc loc) {
  auto parsed = ParseCrvIndexedPath(expr, target_cls, classes);
  if (!parsed.has_value() || parsed->leaf == nullptr) {
    return std::nullopt;
  }

  // Case 1: Array-member indexing on an indexed object-array element (`grid[i][j].cfg.vals[k]`,
  // `nodes[i].vals[k]`, `grid[i][j].cfg.mat[r][c]`, or packed-struct tail `...pkts[k].addr`).
  if (!parsed->leaf_idxs.empty()) {
    auto hops_res = LowerParsedHops(parsed->outer_hops, lower_sub, loc);
    if (!hops_res.has_value()) {
      return Result<ir::ConstraintExprPtr>(std::unexpected(std::move(hops_res).error()));
    }
    auto idx_res = LowerAndNormalizeIdxs(*parsed->leaf, parsed->leaf_idxs, lower_sub, loc);
    if (!idx_res.has_value()) {
      return Result<ir::ConstraintExprPtr>(std::unexpected(std::move(idx_res).error()));
    }
    auto elem_node = MkNode(
        ir::CArrayIndexExpr{
            .array_name = parsed->logical_name,
            .index = std::move(*idx_res),
            .elem_width = std::max<uint32_t>(1u, parsed->leaf->elem_width),
            .elem_signed = parsed->leaf->elem_signed,
            .field_suffix = {},
            .outer_hops = std::move(*hops_res),
        },
        loc);
    if (parsed->packed_tail.empty()) {
      return Result<ir::ConstraintExprPtr>(std::move(elem_node));
    }
    if (parsed->leaf_owner != nullptr &&
        parsed->leaf_owner->id.Index() < class_field_types.size()) {
      if (const auto tit = class_field_types[parsed->leaf_owner->id.Index()].find(
              parsed->leaf->name);
          tit != class_field_types[parsed->leaf_owner->id.Index()].end()) {
        std::vector<std::string> rev_tail(parsed->packed_tail.rbegin(), parsed->packed_tail.rend());
        if (const auto sf = LookupPackedStructTail(tit->second, rev_tail); sf.has_value()) {
          auto sl = MkNode(
              ir::CSliceExpr{std::move(elem_node), sf->second + sf->first->width - 1u, sf->second},
              loc);
          return Result<ir::ConstraintExprPtr>(
              sf->first->is_signed ? MkNode(ir::CCastExpr{0u, true, std::move(sl)}, loc) : sl);
        }
      }
    }
    return std::nullopt;
  }

  // Case 2: Multi-hop object array member (`a[i].b[j].x` or `a[i].b[j].hdr.f`).
  // Single-hop `arr[i].x` is left to `TryLowerConstraintObjArrayMember` for legacy IR shape.
  if (parsed->outer_hops.size() >= 2u && !parsed->leaf->class_id.IsValid()) {
    const ParsedCrvPathHop last_hop = parsed->outer_hops.back();
    std::vector<ParsedCrvPathHop> prefix_hops(parsed->outer_hops.begin(),
                                              parsed->outer_hops.end() - 1);
    prefix_hops.back().member_suffix = last_hop.array_name;
    auto hops_res = LowerParsedHops(prefix_hops, lower_sub, loc);
    if (!hops_res.has_value()) {
      return Result<ir::ConstraintExprPtr>(std::unexpected(std::move(hops_res).error()));
    }
    auto idx_res = LowerAndNormalizeIdxs(*last_hop.field, last_hop.idxs, lower_sub, loc);
    if (!idx_res.has_value()) {
      return Result<ir::ConstraintExprPtr>(std::unexpected(std::move(idx_res).error()));
    }
    auto base_node = MkNode(
        ir::CArrayIndexExpr{
            .array_name = last_hop.array_name,
            .index = std::move(*idx_res),
            .elem_width = std::max<uint32_t>(1u, parsed->leaf->width),
            .elem_signed = parsed->leaf->is_signed,
            .field_suffix = last_hop.member_suffix,
            .outer_hops = std::move(*hops_res),
        },
        loc);
    if (parsed->packed_tail.empty()) {
      return Result<ir::ConstraintExprPtr>(std::move(base_node));
    }
    if (parsed->leaf_owner != nullptr &&
        parsed->leaf_owner->id.Index() < class_field_types.size()) {
      if (const auto tit = class_field_types[parsed->leaf_owner->id.Index()].find(
              parsed->leaf->name);
          tit != class_field_types[parsed->leaf_owner->id.Index()].end()) {
        std::vector<std::string> rev_tail(parsed->packed_tail.rbegin(), parsed->packed_tail.rend());
        if (const auto sf = LookupPackedStructTail(tit->second, rev_tail); sf.has_value()) {
          auto sl = MkNode(
              ir::CSliceExpr{std::move(base_node), sf->second + sf->first->width - 1u, sf->second},
              loc);
          return Result<ir::ConstraintExprPtr>(
              sf->first->is_signed ? MkNode(ir::CCastExpr{0u, true, std::move(sl)}, loc) : sl);
        }
      }
    }
    return std::nullopt;
  }

  return std::nullopt;
}

std::optional<Result<ir::ConstraintExprPtr>> TryLowerCrvIndexedArraySize(
    const lang::Expr& base_expr, bool assoc_only, const ir::SimClassDef* target_cls,
    const std::vector<ir::SimClassDef>& classes, const CrvLowerSubExprFn& lower_sub,
    SourceLoc loc) {
  auto parsed = ParseCrvIndexedPath(base_expr, target_cls, classes);
  if (!parsed.has_value() || !parsed->leaf_idxs.empty() || !parsed->packed_tail.empty() ||
      parsed->leaf == nullptr || !IsCrvArrayLikeField(*parsed->leaf)) {
    return std::nullopt;
  }
  if (assoc_only && parsed->leaf->hvl_kind != ir::HvlKind::kAssocArray) {
    return std::nullopt;
  }
  auto hops_res = LowerParsedHops(parsed->outer_hops, lower_sub, loc);
  if (!hops_res.has_value()) {
    return Result<ir::ConstraintExprPtr>(std::unexpected(std::move(hops_res).error()));
  }
  return Result<ir::ConstraintExprPtr>(
      MkNode(ir::CArraySizeExpr{.array_name = std::move(parsed->logical_name),
                                .outer_hops = std::move(*hops_res)},
             loc));
}

ir::ConstraintExprPtr LowerCrvStaticSignalVar(
    SignalId sid, const ir::SimDesign& design, std::string_view local_name,
    bool use_local_name_in_class_block, bool capture_mode,
    std::vector<std::pair<std::string, ir::IrExprPtr>>& captures, SourceLoc loc) {
  const ir::SimSignal& sig = design.signals[sid.Index()];
  const uint32_t w = std::max<uint32_t>(1u, sig.width);
  if (capture_mode) {
    const std::string ck = fmt::format("__cap_{}_{}", captures.size(), local_name);
    captures.emplace_back(ck, std::make_unique<ir::IrExpr>(ir::IrExpr{
                                  .node = ir::SignalReadExpr{.signal = sid}, .loc = loc}));
    return MkNode(ir::CVarRefExpr{.name = ck, .width = w, .is_signed = sig.is_signed}, loc);
  }
  std::string key = use_local_name_in_class_block ? std::string(local_name)
                                                  : fmt::format("__svpp_static_sig_{}", sid.raw);
  return MkNode(ir::CVarRefExpr{.name = std::move(key), .width = w, .is_signed = sig.is_signed},
                loc);
}

std::optional<ir::ConstraintExprPtr> TryLowerCrvStaticArraySize(
    SignalId sid, const ir::SimDesign& design, std::string_view local_name,
    bool use_local_name_in_class_block, bool assoc_only, SourceLoc loc) {
  if (!sid.IsValid() || sid.Index() >= design.signals.size()) {
    return std::nullopt;
  }
  const ir::SimSignal& sig = design.signals[sid.Index()];
  if (!IsStaticArraySignal(sig) || (assoc_only && sig.hvl_kind != ir::HvlKind::kAssocArray)) {
    return std::nullopt;
  }
  std::string key = use_local_name_in_class_block ? std::string(local_name)
                                                  : fmt::format("__svpp_static_sig_{}", sid.raw);
  return MkNode(ir::CArraySizeExpr{.array_name = std::move(key)}, loc);
}

std::optional<Result<ir::ConstraintExprPtr>> TryLowerCrvStaticArrayIndex(
    SignalId sid, const ir::SimDesign& design, std::string_view local_name,
    bool use_local_name_in_class_block, const lang::Expr& idx_ast,
    const CrvLowerSubExprFn& lower_sub, SourceLoc loc) {
  if (!sid.IsValid() || sid.Index() >= design.signals.size()) {
    return std::nullopt;
  }
  const ir::SimSignal& sig = design.signals[sid.Index()];
  if (!IsStaticArraySignal(sig)) {
    return std::nullopt;
  }
  auto idx_res = lower_sub(idx_ast);
  if (!idx_res.has_value()) {
    return Result<ir::ConstraintExprPtr>(std::unexpected(std::move(idx_res).error()));
  }
  ir::ConstraintExprPtr ie = std::move(*idx_res);
  if (sig.hvl_kind == ir::HvlKind::kDynArray && sig.fixed_array_size > 0u) {
    ie = NormalizeFixedArrayIdx(sig.fixed_array_size, sig.fixed_array_lo,
                                sig.fixed_array_descending, std::move(ie), loc);
  }
  std::string key = use_local_name_in_class_block ? std::string(local_name)
                                                  : fmt::format("__svpp_static_sig_{}", sid.raw);
  return Result<ir::ConstraintExprPtr>(MkNode(
      ir::CArrayIndexExpr{
          .array_name = std::move(key),
          .index = std::move(ie),
          .elem_width = std::max<uint32_t>(1u, sig.hvl_elem_width),
          .elem_signed = sig.hvl_elem_signed,
          .field_suffix = {},
      },
      loc));
}

Result<ir::ConstraintExprPtr> BuildConstraintConcat(const std::vector<ir::ConstraintExprPtr>& elems,
                                                    SourceLoc loc);

std::optional<ir::ConstraintExprPtr> TryLowerCrvStaticInsideArray(
    SignalId sid, const ir::SimDesign& design, std::string_view local_name,
    bool use_local_name_in_class_block, SourceLoc loc) {
  if (!sid.IsValid() || sid.Index() >= design.signals.size()) {
    return std::nullopt;
  }
  const ir::SimSignal& s = design.signals[sid.Index()];
  if (!IsStaticArraySignal(s)) {
    return std::nullopt;
  }
  std::string key = use_local_name_in_class_block ? std::string(local_name)
                                                  : fmt::format("__svpp_static_sig_{}", sid.raw);
  return MkNode(
      ir::CVarRefExpr{std::move(key), std::max<uint32_t>(1u, s.hvl_elem_width), s.hvl_elem_signed},
      loc);
}

Result<ir::ConstraintExprPtr> LowerCrvConcatElements(const std::vector<lang::ExprPtr>& elements,
                                                     int64_t repeat_count,
                                                     const CrvLowerSubExprFn& lower_sub,
                                                     SourceLoc loc) {
  std::vector<ir::ConstraintExprPtr> unit_elems;
  unit_elems.reserve(elements.size());
  for (const lang::ExprPtr& el : elements) {
    SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr ce, lower_sub(*el));
    unit_elems.push_back(std::move(ce));
  }
  if (repeat_count == 1) {
    return BuildConstraintConcat(unit_elems, loc);
  }
  std::vector<ir::ConstraintExprPtr> expanded;
  expanded.reserve(static_cast<size_t>(repeat_count) * unit_elems.size());
  for (int64_t c = 0; c < repeat_count; ++c) {
    expanded.insert(expanded.end(), unit_elems.begin(), unit_elems.end());
  }
  return BuildConstraintConcat(expanded, loc);
}

}  // namespace svpp::frontend::detail
