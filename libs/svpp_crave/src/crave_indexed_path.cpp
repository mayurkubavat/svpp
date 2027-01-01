// =============================================================================
// crave_indexed_path.cpp — Indexed Object-Array Path Resolution & Lowering
// =============================================================================

/// @file crave_indexed_path.cpp
/// @brief Resolves and lowers CRV expressions and `foreach` items carrying
///        `outer_hops` (`grid[i][j].cfg.vals[k]`, `obj_arr[i].sub.dyn_arr.size()`,
///        `foreach (obj_arr[i][j].sub.dyn_arr[k])`), plus `dist` target lookup.

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

#include "crave_internal.hpp"

namespace svpp::crave_adapter::detail {

namespace {

[[nodiscard]] size_t LookupArrayLen(
    const std::string& arr_name, const std::unordered_map<std::string, size_t>& array_sizes,
    const std::unordered_map<std::string, std::vector<Logic4>>* array_values) noexcept {
  if (const auto it = array_sizes.find(arr_name); it != array_sizes.end()) {
    return it->second;
  }
  if (array_values != nullptr) {
    if (const auto ait = array_values->find(arr_name); ait != array_values->end()) {
      return ait->second.size();
    }
  }
  return 0u;
}

[[nodiscard]] bool ConsumeElemIndexDigits(std::string_view s, size_t& pos) noexcept {
  constexpr std::string_view kElem = "__elem_";
  if (pos + kElem.size() > s.size() || s.substr(pos, kElem.size()) != kElem) {
    return false;
  }
  pos += kElem.size();
  const size_t start = pos;
  while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') {
    ++pos;
  }
  return pos > start;
}

[[nodiscard]] bool MatchHopsPrefix(std::string_view fname,
                                   const std::vector<ir::CIndexedPathHop>& hops, size_t hop_count,
                                   size_t& out_pos) noexcept {
  size_t pos = 0u;
  for (size_t hi = 0u; hi < hop_count; ++hi) {
    const ir::CIndexedPathHop& hop = hops[hi];
    if (hi > 0u) {
      if (pos >= fname.size() || fname[pos] != '.') {
        return false;
      }
      ++pos;
    }
    if (pos + hop.array_name.size() > fname.size() ||
        fname.substr(pos, hop.array_name.size()) != hop.array_name) {
      return false;
    }
    pos += hop.array_name.size();
    if (!ConsumeElemIndexDigits(fname, pos)) {
      return false;
    }
    if (!hop.member_suffix.empty()) {
      if (pos >= fname.size() || fname[pos] != '.') {
        return false;
      }
      ++pos;
      if (pos + hop.member_suffix.size() > fname.size() ||
          fname.substr(pos, hop.member_suffix.size()) != hop.member_suffix) {
        return false;
      }
      pos += hop.member_suffix.size();
    }
  }
  out_pos = pos;
  return true;
}

[[nodiscard]] size_t LookupKeyedArrayLen(LowerContext& lc, const std::string& arr_name) noexcept {
  if (const auto it = lc.array_sizes.find(arr_name); it != lc.array_sizes.end()) {
    return it->second;
  }
  if (lc.state_refs != nullptr) {
    if (lc.req.array_values.contains(arr_name)) {
      lc.state_refs->unsupported = true;
    }
    return 0u;
  }
  if (const auto ait = lc.req.array_values.find(arr_name); ait != lc.req.array_values.end()) {
    return ait->second.size();
  }
  return 0u;
}

[[nodiscard]] Result<crave::NodePtr> LowerLeafArraySize(LowerContext& lc,
                                                        const std::string& arr_key) {
  if (lc.array_size_vars != nullptr) {
    if (const auto svit = lc.array_size_vars->find(arr_key); svit != lc.array_size_vars->end()) {
      return svit->second.node;
    }
  }
  const size_t sz = LookupKeyedArrayLen(lc, arr_key);
  return crave::NodePtr(new crave::Constant(static_cast<uint64_t>(sz), 32u, true));
}

[[nodiscard]] Result<crave::NodePtr> LowerIndexedSizeRec(LowerContext& lc,
                                                         const ir::CArraySizeExpr& node,
                                                         size_t hop_idx,
                                                         const std::string& cur_prefix) {
  if (hop_idx >= node.outer_hops.size()) {
    return LowerLeafArraySize(lc, cur_prefix);
  }
  const ir::CIndexedPathHop& hop = node.outer_hops[hop_idx];
  const std::string hop_arr =
      cur_prefix.empty() ? hop.array_name : (cur_prefix + "." + hop.array_name);
  const size_t hop_sz = LookupKeyedArrayLen(lc, hop_arr);
  if (hop_sz == 0u || !hop.index) {
    return crave::NodePtr(new crave::Constant(0u, 32u, true));
  }
  static const std::unordered_map<std::string, Logic4> kEmptyState;
  const auto& fold_state = (lc.state_refs != nullptr) ? kEmptyState : lc.req.state_values;
  auto make_next = [&](size_t idx) -> std::string {
    std::string next = ArrayElemKey(hop_arr, idx);
    if (!hop.member_suffix.empty()) {
      next.push_back('.');
      next.append(hop.member_suffix);
    }
    return next;
  };
  if (const auto cidx =
          TryEvalConstI64(*hop.index, fold_state, lc.iter_env, lc.array_sizes, &lc.vars);
      cidx.has_value()) {
    if (*cidx < 0 || static_cast<size_t>(*cidx) >= hop_sz) {
      return crave::NodePtr(new crave::Constant(0u, 32u, true));
    }
    return LowerIndexedSizeRec(lc, node, hop_idx + 1u, make_next(static_cast<size_t>(*cidx)));
  }
  SVPP_ASSIGN_OR_RETURN(crave::NodePtr idx_node, LowerConstraintExpr(lc, *hop.index));
  const bool idx_signed = crave::expr_signed_ir_node(*idx_node, true);
  crave::NodePtr acc(new crave::Constant(0u, 32u, true));
  for (size_t k = hop_sz; k > 0u; --k) {
    const size_t i = k - 1u;
    SVPP_ASSIGN_OR_RETURN(crave::NodePtr sub,
                          LowerIndexedSizeRec(lc, node, hop_idx + 1u, make_next(i)));
    crave::NodePtr cond(new crave::EqualOpr(
        idx_node, new crave::Constant(static_cast<uint64_t>(i), 32u, idx_signed)));
    acc = crave::NodePtr(new crave::IfThenElse(cond, sub, acc));
  }
  return acc;
}

[[nodiscard]] Result<crave::NodePtr> LowerLeafArrayElem(LowerContext& lc,
                                                        const std::string& arr_key,
                                                        const ir::CArrayIndexExpr& node) {
  const uint32_t ew = std::max<uint32_t>(1u, node.elem_width);
  const auto avit = lc.req.array_values.find(arr_key);
  const size_t sz = LookupKeyedArrayLen(lc, arr_key);
  if (sz == 0u || !node.index) {
    return crave::NodePtr(new crave::Constant(0u, ew, (ew > 1u) && node.elem_signed));
  }
  auto lookup_elem = [&](size_t idx) -> crave::NodePtr {
    std::string ename = ArrayElemKey(arr_key, idx);
    if (!node.field_suffix.empty()) {
      ename.push_back('.');
      ename.append(node.field_suffix);
    }
    if (const auto vit = lc.vars.find(ename); vit != lc.vars.end()) {
      return vit->second.node;
    }
    if (lc.state_refs != nullptr) {
      if (node.field_suffix.empty() && lc.array_sizes.contains(arr_key)) {
        return lc.state_refs->GetOrCreateArrayElem(lc.vcon, lc.ctx, ename, arr_key, idx, ew,
                                                   node.elem_signed);
      }
      return lc.state_refs->GetOrCreate(lc.vcon, lc.ctx, ename, ew, node.elem_signed);
    }
    if (const auto sit = lc.req.state_values.find(ename); sit != lc.req.state_values.end()) {
      return MakeCraveConstant(sit->second.Resize(ew, node.elem_signed));
    }
    if (node.field_suffix.empty() && avit != lc.req.array_values.end() &&
        idx < avit->second.size()) {
      return MakeCraveConstant(avit->second[idx].Resize(ew, node.elem_signed));
    }
    return crave::NodePtr(new crave::Constant(0u, ew, node.elem_signed));
  };
  static const std::unordered_map<std::string, Logic4> kEmptyState;
  const auto& fold_state = (lc.state_refs != nullptr) ? kEmptyState : lc.req.state_values;
  if (const auto cidx =
          TryEvalConstI64(*node.index, fold_state, lc.iter_env, lc.array_sizes, &lc.vars);
      cidx.has_value()) {
    if (*cidx >= 0 && static_cast<size_t>(*cidx) < sz) {
      return lookup_elem(static_cast<size_t>(*cidx));
    }
    return crave::NodePtr(new crave::Constant(0u, ew, node.elem_signed));
  }
  SVPP_ASSIGN_OR_RETURN(crave::NodePtr idx_node, LowerConstraintExpr(lc, *node.index));
  const bool idx_signed = crave::expr_signed_ir_node(*idx_node, true);
  crave::NodePtr acc(new crave::Constant(0u, ew, node.elem_signed));
  for (size_t k = sz; k > 0u; --k) {
    const size_t i = k - 1u;
    crave::NodePtr cond(new crave::EqualOpr(
        idx_node, new crave::Constant(static_cast<uint64_t>(i), 32u, idx_signed)));
    acc = crave::NodePtr(new crave::IfThenElse(cond, lookup_elem(i), acc));
  }
  return acc;
}

[[nodiscard]] Result<crave::NodePtr> LowerIndexedElemRec(LowerContext& lc,
                                                         const ir::CArrayIndexExpr& node,
                                                         size_t hop_idx,
                                                         const std::string& cur_prefix) {
  if (hop_idx >= node.outer_hops.size()) {
    return LowerLeafArrayElem(lc, cur_prefix, node);
  }
  const uint32_t ew = std::max<uint32_t>(1u, node.elem_width);
  const ir::CIndexedPathHop& hop = node.outer_hops[hop_idx];
  const std::string hop_arr =
      cur_prefix.empty() ? hop.array_name : (cur_prefix + "." + hop.array_name);
  const size_t hop_sz = LookupKeyedArrayLen(lc, hop_arr);
  if (hop_sz == 0u || !hop.index) {
    return crave::NodePtr(new crave::Constant(0u, ew, (ew > 1u) && node.elem_signed));
  }
  static const std::unordered_map<std::string, Logic4> kEmptyState;
  const auto& fold_state = (lc.state_refs != nullptr) ? kEmptyState : lc.req.state_values;
  auto make_next = [&](size_t idx) -> std::string {
    std::string next = ArrayElemKey(hop_arr, idx);
    if (!hop.member_suffix.empty()) {
      next.push_back('.');
      next.append(hop.member_suffix);
    }
    return next;
  };
  if (const auto cidx =
          TryEvalConstI64(*hop.index, fold_state, lc.iter_env, lc.array_sizes, &lc.vars);
      cidx.has_value()) {
    if (*cidx < 0 || static_cast<size_t>(*cidx) >= hop_sz) {
      return crave::NodePtr(new crave::Constant(0u, ew, node.elem_signed));
    }
    return LowerIndexedElemRec(lc, node, hop_idx + 1u, make_next(static_cast<size_t>(*cidx)));
  }
  SVPP_ASSIGN_OR_RETURN(crave::NodePtr idx_node, LowerConstraintExpr(lc, *hop.index));
  const bool idx_signed = crave::expr_signed_ir_node(*idx_node, true);
  crave::NodePtr acc(new crave::Constant(0u, ew, node.elem_signed));
  for (size_t k = hop_sz; k > 0u; --k) {
    const size_t i = k - 1u;
    SVPP_ASSIGN_OR_RETURN(crave::NodePtr sub,
                          LowerIndexedElemRec(lc, node, hop_idx + 1u, make_next(i)));
    crave::NodePtr cond(new crave::EqualOpr(
        idx_node, new crave::Constant(static_cast<uint64_t>(i), 32u, idx_signed)));
    acc = crave::NodePtr(new crave::IfThenElse(cond, sub, acc));
  }
  return acc;
}

}  // namespace

bool MatchOuterHopsFieldName(std::string_view fname, const std::vector<ir::CIndexedPathHop>& hops,
                             std::string_view extra_suffix) noexcept {
  if (hops.empty()) {
    return false;
  }
  size_t pos = 0u;
  if (!MatchHopsPrefix(fname, hops, hops.size(), pos)) {
    return false;
  }
  if (!extra_suffix.empty()) {
    if (!ConsumeElemIndexDigits(fname, pos)) {
      return false;
    }
    if (pos >= fname.size() || fname[pos] != '.') {
      return false;
    }
    ++pos;
    if (pos + extra_suffix.size() > fname.size() ||
        fname.substr(pos, extra_suffix.size()) != extra_suffix) {
      return false;
    }
    pos += extra_suffix.size();
  }
  return pos == fname.size();
}

bool MatchSingleHopFieldName(std::string_view fname, std::string_view arr_name,
                             std::string_view field_suffix) noexcept {
  if (field_suffix.empty() || !fname.starts_with(arr_name)) {
    return false;
  }
  size_t pos = arr_name.size();
  if (!ConsumeElemIndexDigits(fname, pos) || pos >= fname.size() || fname[pos] != '.') {
    return false;
  }
  return fname.substr(pos + 1u) == field_suffix;
}

std::optional<std::string> ResolveConcreteIndexedPath(
    const std::vector<ir::CIndexedPathHop>& hops,
    const std::unordered_map<std::string, Logic4>& state_values,
    const std::unordered_map<std::string, int64_t>& iter_env,
    const std::unordered_map<std::string, size_t>& array_sizes,
    const std::unordered_map<std::string, VarInfo>* active_vars,
    const std::unordered_map<std::string, std::vector<Logic4>>* array_values) {
  std::string cur;
  for (const ir::CIndexedPathHop& hop : hops) {
    if (!hop.index) {
      return std::nullopt;
    }
    const std::string hop_arr = cur.empty() ? hop.array_name : (cur + "." + hop.array_name);
    const auto cidx = TryEvalConstI64(*hop.index, state_values, iter_env, array_sizes, active_vars);
    if (!cidx.has_value()) {
      return std::nullopt;
    }
    const size_t hop_sz = LookupArrayLen(hop_arr, array_sizes, array_values);
    if (*cidx < 0 || static_cast<size_t>(*cidx) >= hop_sz) {
      return std::string{};
    }
    cur = ArrayElemKey(hop_arr, static_cast<size_t>(*cidx));
    if (!hop.member_suffix.empty()) {
      cur.push_back('.');
      cur.append(hop.member_suffix);
    }
  }
  return cur;
}

std::optional<std::string> ResolveConcreteArrayKeyFromIndexExpr(
    const ir::CArrayIndexExpr& node, const std::unordered_map<std::string, Logic4>& state_values,
    const std::unordered_map<std::string, int64_t>& iter_env,
    const std::unordered_map<std::string, size_t>& array_sizes,
    const std::unordered_map<std::string, VarInfo>* active_vars,
    const std::unordered_map<std::string, std::vector<Logic4>>* array_values) {
  if (node.field_suffix.empty() || !node.index) {
    return std::nullopt;
  }
  std::string arr_key = node.array_name;
  if (!node.outer_hops.empty()) {
    const auto p = ResolveConcreteIndexedPath(node.outer_hops, state_values, iter_env, array_sizes,
                                              active_vars, array_values);
    if (!p.has_value() || p->empty()) {
      return p;
    }
    arr_key = *p;
  }
  const auto cidx = TryEvalConstI64(*node.index, state_values, iter_env, array_sizes, active_vars);
  if (!cidx.has_value()) {
    return std::nullopt;
  }
  const size_t sz = LookupArrayLen(arr_key, array_sizes, array_values);
  if (*cidx < 0 || static_cast<size_t>(*cidx) >= sz) {
    return std::string{};
  }
  std::string out = ArrayElemKey(arr_key, static_cast<size_t>(*cidx));
  out.push_back('.');
  out.append(node.field_suffix);
  return out;
}

std::optional<size_t> TryEvalArraySizeConst(
    const ir::CArraySizeExpr& node, const std::unordered_map<std::string, Logic4>& state_values,
    const std::unordered_map<std::string, int64_t>& iter_env,
    const std::unordered_map<std::string, size_t>& array_sizes,
    const std::unordered_map<std::string, VarInfo>* active_vars) {
  if (node.outer_hops.empty()) {
    if (const auto it = array_sizes.find(node.array_name); it != array_sizes.end()) {
      return it->second;
    }
    return std::nullopt;
  }
  const auto concrete =
      ResolveConcreteIndexedPath(node.outer_hops, state_values, iter_env, array_sizes, active_vars);
  if (!concrete.has_value()) {
    return std::nullopt;
  }
  if (concrete->empty()) {
    return size_t{0};
  }
  if (const auto it = array_sizes.find(*concrete); it != array_sizes.end()) {
    return it->second;
  }
  return std::nullopt;
}

ForeachIterRange ResolveForeachItemRange(LowerContext& lc, const ir::ForeachConstraintItem& node) {
  if (node.outer_hops.empty()) {
    if (!node.array_name.starts_with("__fixed:") && !lc.array_sizes.contains(node.array_name)) {
      if (lc.state_refs != nullptr) {
        if (lc.req.array_values.contains(node.array_name)) {
          lc.state_refs->unsupported = true;
        }
        return {};
      }
      if (const auto avit = lc.req.array_values.find(node.array_name);
          avit != lc.req.array_values.end()) {
        return ForeachIterRange{.start = 0, .step = 1, .count = avit->second.size()};
      }
    }
    return ResolveForeachRange(node.array_name, lc.array_sizes);
  }
  if (lc.state_refs != nullptr) {
    static const std::unordered_map<std::string, Logic4> kEmptyState;
    std::string cur;
    for (const ir::CIndexedPathHop& hop : node.outer_hops) {
      const std::string hop_arr = cur.empty() ? hop.array_name : (cur + "." + hop.array_name);
      if (!lc.array_sizes.contains(hop_arr) && lc.req.array_values.contains(hop_arr)) {
        lc.state_refs->unsupported = true;
        return {};
      }
      if (!hop.index) {
        lc.state_refs->unsupported = true;
        return {};
      }
      const auto cidx =
          TryEvalConstI64(*hop.index, kEmptyState, lc.iter_env, lc.array_sizes, &lc.vars);
      if (!cidx.has_value()) {
        lc.state_refs->unsupported = true;
        return {};
      }
      const size_t hop_sz = LookupKeyedArrayLen(lc, hop_arr);
      if (*cidx < 0 || static_cast<size_t>(*cidx) >= hop_sz) {
        return {};
      }
      cur = ArrayElemKey(hop_arr, static_cast<size_t>(*cidx));
      if (!hop.member_suffix.empty()) {
        cur.push_back('.');
        cur.append(hop.member_suffix);
      }
    }
    const size_t sz = LookupKeyedArrayLen(lc, cur);
    return ForeachIterRange{.start = 0, .step = 1, .count = sz};
  }
  const auto concrete = ResolveConcreteIndexedPath(node.outer_hops, lc.req.state_values,
                                                   lc.iter_env, lc.array_sizes, &lc.vars,
                                                   &lc.req.array_values);
  if (!concrete.has_value() || concrete->empty()) {
    return {};
  }
  const size_t sz = LookupArrayLen(*concrete, lc.array_sizes, &lc.req.array_values);
  return ForeachIterRange{.start = 0, .step = 1, .count = sz};
}

Result<crave::NodePtr> LowerIndexedPathArraySize(LowerContext& lc, const ir::CArraySizeExpr& node) {
  return LowerIndexedSizeRec(lc, node, 0u, {});
}

Result<crave::NodePtr> LowerIndexedPathArrayIndex(LowerContext& lc,
                                                  const ir::CArrayIndexExpr& node) {
  return LowerIndexedElemRec(lc, node, 0u, {});
}

const VarInfo* ResolveDistTargetVar(LowerContext& lc, const ir::ConstraintExpr& target) {
  if (const auto* vref = std::get_if<ir::CVarRefExpr>(&target.node);
      vref != nullptr && lc.vars.contains(vref->name) && lc.vars.at(vref->name).is_rand) {
    return &lc.vars.at(vref->name);
  }
  static const std::unordered_map<std::string, Logic4> kEmptyState;
  const auto& fold_state = (lc.state_refs != nullptr) ? kEmptyState : lc.req.state_values;
  const auto* arr_vals = (lc.state_refs != nullptr) ? nullptr : &lc.req.array_values;
  if (const auto* szref = std::get_if<ir::CArraySizeExpr>(&target.node);
      szref != nullptr && lc.array_size_vars != nullptr) {
    std::string key = szref->array_name;
    if (!szref->outer_hops.empty()) {
      const auto p = ResolveConcreteIndexedPath(szref->outer_hops, fold_state, lc.iter_env,
                                                lc.array_sizes, &lc.vars, arr_vals);
      if (!p.has_value()) {
        if (lc.state_refs != nullptr) {
          lc.state_refs->unsupported = true;
        }
        return nullptr;
      }
      if (p->empty()) {
        return nullptr;
      }
      key = *p;
    }
    if (const auto it = lc.array_size_vars->find(key);
        it != lc.array_size_vars->end() && it->second.is_rand) {
      return &it->second;
    }
    return nullptr;
  }
  if (const auto* idxref = std::get_if<ir::CArrayIndexExpr>(&target.node);
      idxref != nullptr && idxref->index != nullptr) {
    std::string arr_key = idxref->array_name;
    if (!idxref->outer_hops.empty()) {
      const auto p = ResolveConcreteIndexedPath(idxref->outer_hops, fold_state, lc.iter_env,
                                                lc.array_sizes, &lc.vars, arr_vals);
      if (!p.has_value()) {
        if (lc.state_refs != nullptr) {
          lc.state_refs->unsupported = true;
        }
        return nullptr;
      }
      if (p->empty()) {
        return nullptr;
      }
      arr_key = *p;
    }
    const auto cidx =
        TryEvalConstI64(*idxref->index, fold_state, lc.iter_env, lc.array_sizes, &lc.vars);
    if (!cidx.has_value()) {
      if (lc.state_refs != nullptr) {
        lc.state_refs->unsupported = true;
      }
      return nullptr;
    }
    if (*cidx < 0) {
      return nullptr;
    }
    const size_t sz = LookupKeyedArrayLen(lc, arr_key);
    if (static_cast<size_t>(*cidx) >= sz) {
      return nullptr;
    }
    std::string ename = ArrayElemKey(arr_key, static_cast<size_t>(*cidx));
    if (!idxref->field_suffix.empty()) {
      ename.push_back('.');
      ename.append(idxref->field_suffix);
    }
    if (const auto vit = lc.vars.find(ename); vit != lc.vars.end() && vit->second.is_rand) {
      return &vit->second;
    }
  }
  return nullptr;
}

void CollectOuterHopsReferencedFields(const std::vector<ir::CIndexedPathHop>& hops,
                                      std::string_view extra_suffix,
                                      const std::vector<ir::RandFieldDecl>& fields,
                                      std::unordered_set<std::string>& out_names) {
  if (hops.empty()) {
    return;
  }
  out_names.insert(hops[0].array_name);
  for (const ir::RandFieldDecl& f : fields) {
    if (MatchOuterHopsFieldName(f.name, hops, extra_suffix)) {
      out_names.insert(f.name);
      continue;
    }
    // Also mark intermediate object arrays (e.g. `a__elem_0.b` in `a[i].b[j].vals[k]`).
    for (size_t k = 1u; k < hops.size(); ++k) {
      size_t pos = 0u;
      if (MatchHopsPrefix(f.name, hops, k, pos) && pos < f.name.size() && f.name[pos] == '.' &&
          f.name.substr(pos + 1u) == hops[k].array_name) {
        out_names.insert(f.name);
        break;
      }
    }
  }
}

ForeachIterRange ResolveForeachRange(std::string_view array_name,
                                     const std::unordered_map<std::string, size_t>& array_sizes) {
  constexpr std::string_view kFixedPfx = "__fixed:";
  if (array_name.starts_with(kFixedPfx)) {
    std::string_view rest = array_name.substr(kFixedPfx.size());
    const size_t c1 = rest.find(':');
    const size_t c2 = (c1 != std::string_view::npos) ? rest.find(':', c1 + 1u) : c1;
    if (c1 != std::string_view::npos && c2 != std::string_view::npos) {
      int64_t lo = 0;
      uint64_t sz = 0u;
      int desc = 0;
      const auto p1 = rest.substr(0u, c1);
      const auto p2 = rest.substr(c1 + 1u, c2 - c1 - 1u);
      const auto p3 = rest.substr(c2 + 1u);
      auto r1 = std::from_chars(p1.data(), p1.data() + p1.size(), lo);
      auto r2 = std::from_chars(p2.data(), p2.data() + p2.size(), sz);
      auto r3 = std::from_chars(p3.data(), p3.data() + p3.size(), desc);
      if (r1.ec == std::errc{} && r2.ec == std::errc{} && r3.ec == std::errc{}) {
        const size_t cnt = static_cast<size_t>(std::min<uint64_t>(sz, 65536u));
        if (desc != 0 && cnt > 0u) {
          return ForeachIterRange{
              .start = lo + static_cast<int64_t>(cnt - 1u), .step = -1, .count = cnt};
        }
        return ForeachIterRange{.start = lo, .step = 1, .count = cnt};
      }
    }
    return {};
  }
  const size_t sz =
      array_sizes.contains(std::string(array_name)) ? array_sizes.at(std::string(array_name)) : 0u;
  return ForeachIterRange{.start = 0, .step = 1, .count = sz};
}

void CollectExprNonSizeRefs(const ir::ConstraintExpr& expr, std::unordered_set<std::string>& out,
                            const std::vector<std::string>* candidate_names) {
  auto sub = [&](const ir::ConstraintExprPtr& p) {
    if (p) {
      CollectExprNonSizeRefs(*p, out, candidate_names);
    }
  };
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::CVarRefExpr>) {
          out.insert(node.name);
        } else if constexpr (std::is_same_v<T, ir::CArrayIndexExpr>) {
          out.insert(node.array_name);
          if (!node.outer_hops.empty()) {
            if (candidate_names != nullptr) {
              for (const std::string& cand : *candidate_names) {
                if (MatchOuterHopsFieldName(cand, node.outer_hops, node.field_suffix)) {
                  out.insert(cand);
                }
              }
            }
            for (const ir::CIndexedPathHop& hop : node.outer_hops) {
              out.insert(hop.array_name);
              sub(hop.index);
            }
          } else if (!node.field_suffix.empty() && candidate_names != nullptr) {
            for (const std::string& cand : *candidate_names) {
              if (MatchSingleHopFieldName(cand, node.array_name, node.field_suffix)) {
                out.insert(cand);
              }
            }
          }
          sub(node.index);
        } else if constexpr (std::is_same_v<T, ir::CArraySizeExpr>) {
          for (const ir::CIndexedPathHop& hop : node.outer_hops) {
            sub(hop.index);
          }
        } else if constexpr (std::is_same_v<T, ir::CArrayReduceExpr>) {
          out.insert(node.array_name);
          sub(node.with_expr);
        } else if constexpr (std::is_same_v<T, ir::CUnaryExpr> ||
                             std::is_same_v<T, ir::CCastExpr>) {
          sub(node.operand);
        } else if constexpr (std::is_same_v<T, ir::CBinaryExpr>) {
          sub(node.lhs);
          sub(node.rhs);
        } else if constexpr (std::is_same_v<T, ir::CTernaryExpr>) {
          sub(node.cond);
          sub(node.then_expr);
          sub(node.else_expr);
        } else if constexpr (std::is_same_v<T, ir::CSliceExpr>) {
          sub(node.base);
        } else if constexpr (std::is_same_v<T, ir::CSysFuncExpr>) {
          sub(node.arg);
        } else if constexpr (std::is_same_v<T, ir::CInsideExpr>) {
          sub(node.value);
          for (const ir::CInsideRange& r : node.ranges) {
            sub(r.low);
            sub(r.high);
          }
        } else if constexpr (std::is_same_v<T, ir::CLoopFoldExpr>) {
          sub(node.init_expr);
          sub(node.limit_expr);
          sub(node.step_expr);
          sub(node.init_acc);
          sub(node.body_expr);
        }
      },
      expr.node);
}

void CollectItemNonSizeRefs(const ir::ConstraintItem& item, std::unordered_set<std::string>& out,
                            const std::vector<std::string>* candidate_names) {
  auto sub_e = [&](const ir::ConstraintExprPtr& p) {
    if (p) {
      CollectExprNonSizeRefs(*p, out, candidate_names);
    }
  };
  auto sub_i = [&](const std::vector<ir::ConstraintItem>& items) {
    for (const ir::ConstraintItem& s : items) {
      CollectItemNonSizeRefs(s, out, candidate_names);
    }
  };
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::ConstraintExprItem>) {
          sub_e(node.expr);
        } else if constexpr (std::is_same_v<T, ir::DistConstraintItem>) {
          sub_e(node.target);
          for (const ir::DistItemIR& di : node.items) {
            sub_e(di.low);
            sub_e(di.high);
            sub_e(di.weight);
          }
        } else if constexpr (std::is_same_v<T, ir::SolveOrderItem>) {
          out.insert(node.before.begin(), node.before.end());
          out.insert(node.after.begin(), node.after.end());
          for (const auto& e : node.before_exprs) {
            sub_e(e);
          }
          for (const auto& e : node.after_exprs) {
            sub_e(e);
          }
        } else if constexpr (std::is_same_v<T, ir::ImplicationConstraintItem>) {
          sub_e(node.cond);
          sub_i(node.body);
        } else if constexpr (std::is_same_v<T, ir::IfElseConstraintItem>) {
          sub_e(node.cond);
          sub_i(node.then_body);
          sub_i(node.else_body);
        } else if constexpr (std::is_same_v<T, ir::UniqueConstraintItem>) {
          for (const auto& t : node.targets) {
            sub_e(t);
          }
        } else if constexpr (std::is_same_v<T, ir::ForeachConstraintItem>) {
          if (!node.array_name.starts_with("__fixed:")) {
            out.insert(node.array_name);
          }
          if (!node.outer_hops.empty()) {
            if (candidate_names != nullptr) {
              for (const std::string& cand : *candidate_names) {
                if (MatchOuterHopsFieldName(cand, node.outer_hops)) {
                  out.insert(cand);
                }
              }
            }
            for (const ir::CIndexedPathHop& hop : node.outer_hops) {
              out.insert(hop.array_name);
              sub_e(hop.index);
            }
          }
          sub_i(node.body);
        }
      },
      item.node);
}

}  // namespace svpp::crave_adapter::detail
