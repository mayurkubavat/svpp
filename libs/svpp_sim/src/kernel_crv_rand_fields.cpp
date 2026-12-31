// =============================================================================
// kernel_crv_rand_fields.cpp — CRV Array Snapshot, Writeback & Sparse Assoc Key Rewriter
// =============================================================================

/// @file kernel_crv_rand_fields.cpp
/// @brief Implements deterministic sorted-key associative-array snapshotting,
///        in-place writeback, and sparse integer-key constraint rewriting for
///        both OOP `obj.randomize()` and `std::randomize(...)`.

#include "kernel_crv_rand_fields.hpp"

#include <algorithm>
#include <limits>
#include <memory>
#include <ranges>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <variant>

namespace svpp::sim::detail {

namespace {

[[nodiscard]] ir::ConstraintExprPtr MkConstI32(int64_t v, SourceLoc loc) {
  return std::make_shared<const ir::ConstraintExpr>(
      ir::ConstraintExpr{.node = ir::CConstExpr{.value = Logic4::FromI64(32u, v, true)},
                         .loc = loc});
}

struct RewriteState {
  const AssocKeyMap& sparse_keys;
  std::unordered_map<std::string, int64_t> iter_subst;
  std::unordered_map<std::string, std::unordered_set<std::string>> dense_reduce_vars;
  std::unordered_map<std::string, const std::vector<int64_t>*> reduce_key_maps;
};

[[nodiscard]] ir::ConstraintExprVariant BuildDenseToSparseKeyMux(const ir::CVarRefExpr& idx_var,
                                                                 const std::vector<int64_t>& keys,
                                                                 SourceLoc loc) {
  const bool any_i64 = std::ranges::any_of(keys, [](int64_t kv) noexcept {
    return kv < std::numeric_limits<int32_t>::min() || kv > std::numeric_limits<int32_t>::max();
  });
  const uint32_t res_w =
      any_i64 ? std::max<uint32_t>(idx_var.width, 64u) : std::max<uint32_t>(1u, idx_var.width);
  const bool res_sgn = any_i64 ? true : idx_var.is_signed;
  if (keys.size() == 1u) {
    return ir::CConstExpr{.value = Logic4::FromI64(res_w, keys[0], res_sgn)};
  }
  auto mk_key = [&](int64_t kv) {
    return std::make_shared<const ir::ConstraintExpr>(ir::ConstraintExpr{
        .node = ir::CConstExpr{.value = Logic4::FromI64(res_w, kv, res_sgn)},
        .loc = loc,
    });
  };
  auto idx_ref = std::make_shared<const ir::ConstraintExpr>(
      ir::ConstraintExpr{.node = idx_var, .loc = loc});
  ir::ConstraintExprPtr acc = mk_key(keys.back());
  for (size_t i = keys.size() - 1u; i-- > 0u;) {
    auto cond = std::make_shared<const ir::ConstraintExpr>(ir::ConstraintExpr{
        .node = ir::CBinaryExpr{.op = ir::CBinaryOp::kEq,
                                .lhs = idx_ref,
                                .rhs = MkConstI32(static_cast<int64_t>(i), loc)},
        .loc = loc,
    });
    acc = std::make_shared<const ir::ConstraintExpr>(ir::ConstraintExpr{
        .node = ir::CTernaryExpr{.cond = std::move(cond),
                                 .then_expr = mk_key(keys[i]),
                                 .else_expr = std::move(acc)},
        .loc = loc,
    });
  }
  return acc->node;
}

[[nodiscard]] bool IsDenseReduceIndex(const RewriteState& st, const std::string& arr_name,
                                      const ir::ConstraintExprPtr& idx_expr) noexcept {
  if (!idx_expr) {
    return false;
  }
  const auto* vr = std::get_if<ir::CVarRefExpr>(&idx_expr->node);
  if (vr == nullptr) {
    return false;
  }
  const auto it = st.dense_reduce_vars.find(arr_name);
  return it != st.dense_reduce_vars.end() && it->second.contains(vr->name);
}

[[nodiscard]] ir::ConstraintExprPtr RemapAssocIndexExpr(const ir::ConstraintExprPtr& idx_expr,
                                                        const std::vector<int64_t>& keys,
                                                        SourceLoc loc) {
  if (!idx_expr) {
    return nullptr;
  }
  if (const auto* ce = std::get_if<ir::CConstExpr>(&idx_expr->node);
      ce != nullptr && ce->value.IsKnown()) {
    const int64_t kv =
        static_cast<int64_t>(ce->value.Resize(64u, ce->value.IsSigned()).ToU64().value_or(0u));
    const auto it = std::ranges::lower_bound(keys, kv);
    if (it != keys.end() && *it == kv) {
      return MkConstI32(static_cast<int64_t>(it - keys.begin()), loc);
    }
    return MkConstI32(static_cast<int64_t>(keys.size()), loc);
  }
  ir::ConstraintExprPtr acc = MkConstI32(static_cast<int64_t>(keys.size()), loc);
  for (size_t i = keys.size(); i-- > 0u;) {
    const int64_t kv = keys[i];
    // Use 64-bit signed constants for negative or >INT32_MAX keys so unsigned 32-bit indices
    // (e.g. `32'hFFFF_FFFF`) zero-extend to 64 bits and never alias negative keys like `-1`.
    const bool fits_nonneg_i32 = (kv >= 0 && kv <= std::numeric_limits<int32_t>::max());
    auto key_c = std::make_shared<const ir::ConstraintExpr>(ir::ConstraintExpr{
        .node = ir::CConstExpr{.value = Logic4::FromI64(fits_nonneg_i32 ? 32u : 64u, kv, true)},
        .loc = loc,
    });
    auto cond = std::make_shared<const ir::ConstraintExpr>(ir::ConstraintExpr{
        .node = ir::CBinaryExpr{.op = ir::CBinaryOp::kEq,
                                .lhs = idx_expr,
                                .rhs = std::move(key_c)},
        .loc = loc,
    });
    acc = std::make_shared<const ir::ConstraintExpr>(ir::ConstraintExpr{
        .node = ir::CTernaryExpr{.cond = std::move(cond),
                                 .then_expr = MkConstI32(static_cast<int64_t>(i), loc),
                                 .else_expr = std::move(acc)},
        .loc = loc,
    });
  }
  return acc;
}

[[nodiscard]] ir::ConstraintExprPtr RewriteExpr(const ir::ConstraintExprPtr& expr,
                                                RewriteState& st) {
  if (!expr) {
    return nullptr;
  }
  ir::ConstraintExprVariant out_node = std::visit(
      [&](const auto& node) -> ir::ConstraintExprVariant {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::CConstExpr> || std::is_same_v<T, ir::CArraySizeExpr>) {
          return node;
        } else if constexpr (std::is_same_v<T, ir::CVarRefExpr>) {
          if (const auto it = st.iter_subst.find(node.name); it != st.iter_subst.end()) {
            const int64_t kv = it->second;
            const bool needs_i64 = (kv < std::numeric_limits<int32_t>::min() ||
                                    kv > std::numeric_limits<int32_t>::max());
            const uint32_t w = needs_i64 ? std::max<uint32_t>(node.width, 64u)
                                         : std::max<uint32_t>(1u, node.width);
            const bool is_sgn = needs_i64 ? true : node.is_signed;
            return ir::CConstExpr{.value = Logic4::FromI64(w, kv, is_sgn)};
          }
          if (const auto rit = st.reduce_key_maps.find(node.name);
              rit != st.reduce_key_maps.end() && rit->second != nullptr && !rit->second->empty()) {
            return BuildDenseToSparseKeyMux(node, *rit->second, expr->loc);
          }
          return node;
        } else if constexpr (std::is_same_v<T, ir::CArrayIndexExpr>) {
          if (IsDenseReduceIndex(st, node.array_name, node.index)) {
            return node;
          }
          ir::ConstraintExprPtr idx = RewriteExpr(node.index, st);
          if (const auto kit = st.sparse_keys.find(node.array_name); kit != st.sparse_keys.end()) {
            idx = RemapAssocIndexExpr(idx, kit->second, expr->loc);
          }
          return ir::CArrayIndexExpr{
              .array_name = node.array_name,
              .index = std::move(idx),
              .elem_width = node.elem_width,
              .elem_signed = node.elem_signed,
              .field_suffix = node.field_suffix,
          };
        } else if constexpr (std::is_same_v<T, ir::CArrayReduceExpr>) {
          const auto saved_iter = st.iter_subst;
          const auto saved_rmaps = st.reduce_key_maps;
          if (!node.item_var.empty()) {
            st.iter_subst.erase(node.item_var);
            st.reduce_key_maps.erase(node.item_var);
          }
          if (!node.index_var.empty()) {
            st.iter_subst.erase(node.index_var);
            st.reduce_key_maps.erase(node.index_var);
          }
          bool inserted_dense = false;
          if (!node.index_var.empty()) {
            inserted_dense = st.dense_reduce_vars[node.array_name].insert(node.index_var).second;
            if (const auto kit = st.sparse_keys.find(node.array_name);
                kit != st.sparse_keys.end() && !kit->second.empty()) {
              st.reduce_key_maps.insert_or_assign(node.index_var, &kit->second);
            }
          }
          ir::ConstraintExprPtr we = RewriteExpr(node.with_expr, st);
          if (inserted_dense) {
            st.dense_reduce_vars[node.array_name].erase(node.index_var);
          }
          st.reduce_key_maps = saved_rmaps;
          st.iter_subst = saved_iter;
          return ir::CArrayReduceExpr{
              .array_name = node.array_name,
              .op = node.op,
              .with_expr = std::move(we),
              .item_var = node.item_var,
              .index_var = node.index_var,
              .elem_width = node.elem_width,
              .elem_signed = node.elem_signed,
              .is_obj_array = node.is_obj_array,
          };
        } else if constexpr (std::is_same_v<T, ir::CUnaryExpr>) {
          return ir::CUnaryExpr{.op = node.op, .operand = RewriteExpr(node.operand, st)};
        } else if constexpr (std::is_same_v<T, ir::CBinaryExpr>) {
          return ir::CBinaryExpr{
              .op = node.op,
              .lhs = RewriteExpr(node.lhs, st),
              .rhs = RewriteExpr(node.rhs, st),
          };
        } else if constexpr (std::is_same_v<T, ir::CTernaryExpr>) {
          return ir::CTernaryExpr{
              .cond = RewriteExpr(node.cond, st),
              .then_expr = RewriteExpr(node.then_expr, st),
              .else_expr = RewriteExpr(node.else_expr, st),
          };
        } else if constexpr (std::is_same_v<T, ir::CSliceExpr>) {
          return ir::CSliceExpr{
              .base = RewriteExpr(node.base, st),
              .msb = node.msb,
              .lsb = node.lsb,
          };
        } else if constexpr (std::is_same_v<T, ir::CCastExpr>) {
          return ir::CCastExpr{
              .target_width = node.target_width,
              .target_signed = node.target_signed,
              .operand = RewriteExpr(node.operand, st),
          };
        } else if constexpr (std::is_same_v<T, ir::CSysFuncExpr>) {
          return ir::CSysFuncExpr{.kind = node.kind, .arg = RewriteExpr(node.arg, st)};
        } else if constexpr (std::is_same_v<T, ir::CInsideExpr>) {
          ir::CInsideExpr out;
          out.value = RewriteExpr(node.value, st);
          out.ranges.reserve(node.ranges.size());
          for (const ir::CInsideRange& r : node.ranges) {
            out.ranges.push_back(ir::CInsideRange{
                .low = RewriteExpr(r.low, st),
                .high = RewriteExpr(r.high, st),
                .is_tol_plus_minus = r.is_tol_plus_minus,
                .is_tol_plus_pct = r.is_tol_plus_pct,
            });
          }
          return out;
        } else if constexpr (std::is_same_v<T, ir::CLoopFoldExpr>) {
          ir::CLoopFoldExpr out;
          out.iter_var = node.iter_var;
          out.iter_width = node.iter_width;
          out.iter_signed = node.iter_signed;
          out.init_expr = RewriteExpr(node.init_expr, st);
          out.limit_expr = RewriteExpr(node.limit_expr, st);
          out.cond_op = node.cond_op;
          out.cond_signed = node.cond_signed;
          out.cmp_width = node.cmp_width;
          out.step_expr = RewriteExpr(node.step_expr, st);
          out.acc_var = node.acc_var;
          out.result_width = node.result_width;
          out.result_signed = node.result_signed;
          out.reverse_fold = node.reverse_fold;
          out.init_acc = RewriteExpr(node.init_acc, st);
          out.max_iters = node.max_iters;
          const auto saved_iter = st.iter_subst;
          const auto saved_rmaps = st.reduce_key_maps;
          if (!node.iter_var.empty()) {
            st.iter_subst.erase(node.iter_var);
            st.reduce_key_maps.erase(node.iter_var);
          }
          if (!node.acc_var.empty()) {
            st.iter_subst.erase(node.acc_var);
            st.reduce_key_maps.erase(node.acc_var);
          }
          out.body_expr = RewriteExpr(node.body_expr, st);
          st.reduce_key_maps = saved_rmaps;
          st.iter_subst = saved_iter;
          return out;
        }
      },
      expr->node);
  return std::make_shared<const ir::ConstraintExpr>(
      ir::ConstraintExpr{.node = std::move(out_node), .loc = expr->loc});
}

void RewriteItems(const std::vector<ir::ConstraintItem>& items, RewriteState& st,
                  std::vector<ir::ConstraintItem>& out) {
  for (const ir::ConstraintItem& item : items) {
    std::visit(
        [&](const auto& node) {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, ir::ConstraintExprItem>) {
            out.push_back(ir::ConstraintItem{
                .node = ir::ConstraintExprItem{.expr = RewriteExpr(node.expr, st),
                                               .is_soft = node.is_soft,
                                               .is_disable_soft = node.is_disable_soft},
                .loc = item.loc,
            });
          } else if constexpr (std::is_same_v<T, ir::DistConstraintItem>) {
            ir::DistConstraintItem dc;
            dc.target = RewriteExpr(node.target, st);
            dc.is_soft = node.is_soft;
            dc.items.reserve(node.items.size());
            for (const ir::DistItemIR& di : node.items) {
              dc.items.push_back(ir::DistItemIR{
                  .low = RewriteExpr(di.low, st),
                  .high = RewriteExpr(di.high, st),
                  .weight = RewriteExpr(di.weight, st),
                  .kind = di.kind,
              });
            }
            out.push_back(ir::ConstraintItem{.node = std::move(dc), .loc = item.loc});
          } else if constexpr (std::is_same_v<T, ir::SolveOrderItem>) {
            ir::SolveOrderItem so;
            so.before = node.before;
            so.after = node.after;
            so.before_exprs.reserve(node.before_exprs.size());
            for (const ir::ConstraintExprPtr& e : node.before_exprs) {
              so.before_exprs.push_back(RewriteExpr(e, st));
            }
            so.after_exprs.reserve(node.after_exprs.size());
            for (const ir::ConstraintExprPtr& e : node.after_exprs) {
              so.after_exprs.push_back(RewriteExpr(e, st));
            }
            out.push_back(ir::ConstraintItem{.node = std::move(so), .loc = item.loc});
          } else if constexpr (std::is_same_v<T, ir::ImplicationConstraintItem>) {
            ir::ImplicationConstraintItem imp;
            imp.cond = RewriteExpr(node.cond, st);
            RewriteItems(node.body, st, imp.body);
            out.push_back(ir::ConstraintItem{.node = std::move(imp), .loc = item.loc});
          } else if constexpr (std::is_same_v<T, ir::IfElseConstraintItem>) {
            ir::IfElseConstraintItem ie;
            ie.cond = RewriteExpr(node.cond, st);
            RewriteItems(node.then_body, st, ie.then_body);
            RewriteItems(node.else_body, st, ie.else_body);
            out.push_back(ir::ConstraintItem{.node = std::move(ie), .loc = item.loc});
          } else if constexpr (std::is_same_v<T, ir::UniqueConstraintItem>) {
            ir::UniqueConstraintItem uq;
            uq.targets.reserve(node.targets.size());
            for (const ir::ConstraintExprPtr& t : node.targets) {
              uq.targets.push_back(RewriteExpr(t, st));
            }
            out.push_back(ir::ConstraintItem{.node = std::move(uq), .loc = item.loc});
          } else if constexpr (std::is_same_v<T, ir::ForeachConstraintItem>) {
            const auto saved_iter = st.iter_subst;
            const auto saved_rmaps = st.reduce_key_maps;
            if (!node.iter_var.empty()) {
              st.reduce_key_maps.erase(node.iter_var);
            }
            if (const auto kit = st.sparse_keys.find(node.array_name);
                kit != st.sparse_keys.end()) {
              for (int64_t kv : kit->second) {
                if (!node.iter_var.empty()) {
                  st.iter_subst.insert_or_assign(node.iter_var, kv);
                }
                RewriteItems(node.body, st, out);
              }
            } else {
              if (!node.iter_var.empty()) {
                st.iter_subst.erase(node.iter_var);
              }
              ir::ForeachConstraintItem fe;
              fe.array_name = node.array_name;
              fe.iter_var = node.iter_var;
              RewriteItems(node.body, st, fe.body);
              out.push_back(ir::ConstraintItem{.node = std::move(fe), .loc = item.loc});
            }
            st.reduce_key_maps = saved_rmaps;
            st.iter_subst = saved_iter;
          }
        },
        item.node);
  }
}

}  // namespace

uint32_t ComputeCrvFlatFixedSize(const ir::ClassFieldMeta& fm) noexcept {
  if (fm.hvl_kind == ir::HvlKind::kAssocArray) {
    return 0u;
  }
  uint32_t sz = fm.fixed_array_size;
  if (fm.unpacked_dims.size() >= 2u && !fm.is_dynamic_array) {
    uint64_t prod = 1u;
    bool all_fixed = true;
    for (const ir::ClassFieldDim& ud : fm.unpacked_dims) {
      all_fixed &= (ud.kind == ir::HvlKind::kDynArray && ud.fixed_size > 0u);
      prod = all_fixed ? std::min<uint64_t>(prod * ud.fixed_size, 65536u) : 0u;
    }
    if (all_fixed && prod > 0u) {
      sz = static_cast<uint32_t>(prod);
    }
  }
  return sz;
}

std::vector<Logic4> SnapshotAssocArrayValues(const HvlHeap& heap, uint32_t dh, uint32_t elem_width,
                                             bool elem_signed, const std::string& field_key,
                                             AssocKeyMap* sparse_assoc_keys) {
  std::vector<Logic4> elems;
  const uint32_t ew = std::max<uint32_t>(1u, elem_width);
  const auto* aa = heap.GetAssocArray(dh);
  if (aa == nullptr) {
    return elems;
  }
  if (aa->key_is_string) {
    elems.reserve(aa->str_map.size());
    for (const auto& [k, ev] : aa->str_map) {
      (void)k;
      elems.push_back(ev.bits.Resize(ew, elem_signed));
    }
    return elems;
  }
  elems.reserve(aa->int_map.size());
  std::vector<int64_t> keys;
  if (sparse_assoc_keys != nullptr) {
    keys.reserve(aa->int_map.size());
  }
  bool is_sparse = false;
  int64_t expected_dense = 0;
  for (const auto& [k, ev] : aa->int_map) {
    elems.push_back(ev.bits.Resize(ew, elem_signed));
    if (sparse_assoc_keys != nullptr) {
      keys.push_back(k);
      if (k != expected_dense) {
        is_sparse = true;
      }
      ++expected_dense;
    }
  }
  if (sparse_assoc_keys != nullptr && is_sparse && !keys.empty()) {
    sparse_assoc_keys->insert_or_assign(field_key, std::move(keys));
  }
  return elems;
}

void RecordAssocHandleSparseKeys(const HvlHeap& heap, uint32_t dh, const std::string& field_key,
                                 AssocKeyMap& sparse_assoc_keys) {
  const auto* aa = heap.GetAssocArray(dh);
  if (aa == nullptr || aa->key_is_string || aa->int_map.empty()) {
    return;
  }
  std::vector<int64_t> keys;
  keys.reserve(aa->int_map.size());
  bool is_sparse = false;
  int64_t expected_dense = 0;
  for (const auto& [k, ev] : aa->int_map) {
    (void)ev;
    keys.push_back(k);
    if (k != expected_dense) {
      is_sparse = true;
    }
    ++expected_dense;
  }
  if (is_sparse) {
    sparse_assoc_keys.insert_or_assign(field_key, std::move(keys));
  }
}

void WriteAssocArrayValues(HvlHeap& heap, uint32_t dh, uint32_t elem_width, bool elem_signed,
                           const std::vector<Logic4>& vals) {
  auto* aa = (dh != 0u) ? heap.GetAssocArray(dh) : nullptr;
  if (aa == nullptr) {
    return;
  }
  const uint32_t ew = std::max<uint32_t>(1u, elem_width);
  size_t k = 0u;
  if (aa->key_is_string) {
    for (auto& [key, ev] : aa->str_map) {
      (void)key;
      if (k >= vals.size()) {
        break;
      }
      ev = HvlValue::FromLogic(vals[k++].Resize(ew, elem_signed).ToTwoState());
    }
  } else {
    for (auto& [key, ev] : aa->int_map) {
      (void)key;
      if (k >= vals.size()) {
        break;
      }
      ev = HvlValue::FromLogic(vals[k++].Resize(ew, elem_signed).ToTwoState());
    }
  }
}

std::vector<Logic4> SnapshotCrvArrayField(const HvlHeap& heap, uint32_t dh,
                                          const ir::ClassFieldMeta& fm,
                                          const std::string& field_key,
                                          AssocKeyMap* sparse_assoc_keys) {
  if (fm.hvl_kind == ir::HvlKind::kAssocArray) {
    return SnapshotAssocArrayValues(heap, dh, fm.elem_width, fm.elem_signed, field_key,
                                    sparse_assoc_keys);
  }
  std::vector<Logic4> elems;
  const uint32_t ew = std::max<uint32_t>(1u, fm.elem_width);
  if (IsCrvMultiFixedDims(fm)) {
    auto read_nested = [&](auto& self, uint32_t cur_h, size_t dim_idx) -> void {
      const auto* da = heap.GetDynArray(cur_h);
      if (da == nullptr) {
        return;
      }
      const size_t n = da->Size();
      if (dim_idx + 1u == fm.unpacked_dims.size()) {
        for (size_t i = 0u; i < n; ++i) {
          elems.push_back(da->Get(i).bits.Resize(ew, fm.elem_signed));
        }
      } else {
        for (size_t i = 0u; i < n; ++i) {
          self(self, da->GetHandle(i), dim_idx + 1u);
        }
      }
    };
    read_nested(read_nested, dh, 0u);
    return elems;
  }
  if (fm.hvl_kind == ir::HvlKind::kQueue) {
    if (const auto* q = heap.GetQueue(dh); q != nullptr) {
      const size_t n = q->Size();
      elems.reserve(n);
      for (size_t i = 0u; i < n; ++i) {
        elems.push_back(q->Get(i).bits.Resize(ew, fm.elem_signed));
      }
    }
    return elems;
  }
  if (const auto* da = heap.GetDynArray(dh); da != nullptr) {
    const size_t n = da->Size();
    elems.reserve(n);
    for (size_t i = 0u; i < n; ++i) {
      elems.push_back(da->Get(i).bits.Resize(ew, fm.elem_signed));
    }
  } else if (const auto* q = heap.GetQueue(dh); q != nullptr) {
    const size_t n = q->Size();
    elems.reserve(n);
    for (size_t i = 0u; i < n; ++i) {
      elems.push_back(q->Get(i).bits.Resize(ew, fm.elem_signed));
    }
  }
  return elems;
}

void WriteCrvArrayField(HvlHeap& heap, ObjectId target_oid, size_t field_idx,
                        const ir::ClassFieldMeta& fm, const std::vector<Logic4>& vals) {
  auto* target_obj = heap.GetObject(target_oid);
  if (target_obj == nullptr || field_idx >= target_obj->fields.size()) {
    return;
  }
  const uint32_t ew = std::max<uint32_t>(1u, fm.elem_width);
  uint32_t dh = target_obj->fields[field_idx].AsHandle();
  if (fm.hvl_kind == ir::HvlKind::kAssocArray) {
    WriteAssocArrayValues(heap, dh, ew, fm.elem_signed, vals);
    return;
  }
  if (IsCrvMultiFixedDims(fm)) {
    size_t cursor = 0u;
    auto write_nested = [&](auto& self, uint32_t cur_h, size_t dim_idx) -> void {
      auto* da = heap.GetDynArray(cur_h);
      if (da == nullptr) {
        return;
      }
      const size_t n = da->Size();
      if (dim_idx + 1u == fm.unpacked_dims.size()) {
        for (size_t i = 0u; i < n; ++i) {
          if (cursor >= vals.size()) {
            return;
          }
          da->Set(i, HvlValue::FromLogic(vals[cursor++].Resize(ew, fm.elem_signed).ToTwoState()));
        }
      } else {
        for (size_t i = 0u; i < n; ++i) {
          self(self, da->GetHandle(i), dim_idx + 1u);
        }
      }
    };
    write_nested(write_nested, dh, 0u);
    return;
  }
  if (fm.hvl_kind == ir::HvlKind::kQueue) {
    if (dh == 0u) {
      dh = heap.AllocQueue(ew, fm.elem_signed, false, fm.queue_capacity, false, {}, 0u,
                           ir::HvlKind::kNone, {}, fm.four_state);
      target_obj = heap.GetObject(target_oid);
      if (target_obj == nullptr) {
        return;
      }
      target_obj->fields[field_idx] = HvlValue::FromHandle(dh);
    }
    if (auto* q = heap.GetQueue(dh); q != nullptr) {
      const uint64_t old_bytes = q->ElemBytes();
      q->Clear();
      const size_t lim =
          (q->max_bound > 0u) ? std::min<size_t>(vals.size(), q->max_bound) : vals.size();
      for (size_t k = 0u; k < lim; ++k) {
        q->PushBack(HvlValue::FromLogic(vals[k].Resize(ew, fm.elem_signed).ToTwoState()));
      }
      (void)heap.AdjustSlotBytes(old_bytes, q->ElemBytes());
    }
    return;
  }
  if (dh == 0u) {
    dh = heap.AllocDynArray(ew, fm.elem_signed, false, 0u, fm.four_state, fm.fixed_array_lo,
                            fm.fixed_array_descending);
    target_obj = heap.GetObject(target_oid);
    if (target_obj == nullptr) {
      return;
    }
    target_obj->fields[field_idx] = HvlValue::FromHandle(dh);
  }
  if (auto* da = heap.GetDynArray(dh); da != nullptr) {
    const uint64_t old_bytes = da->ElemBytes();
    da->Clear();
    da->Reserve(vals.size());
    for (const Logic4& ev : vals) {
      da->PushBack(HvlValue::FromLogic(ev.Resize(ew, fm.elem_signed).ToTwoState()));
    }
    (void)heap.AdjustSlotBytes(old_bytes, da->ElemBytes());
  }
}

ir::ConstraintBlockIR RewriteSparseAssocConstraintBlock(const ir::ConstraintBlockIR& blk,
                                                        const AssocKeyMap& sparse_assoc_keys) {
  ir::ConstraintBlockIR out;
  out.name = blk.name;
  out.is_soft = blk.is_soft;
  out.enabled_by_default = blk.enabled_by_default;
  out.loc = blk.loc;
  RewriteState st{.sparse_keys = sparse_assoc_keys,
                  .iter_subst = {},
                  .dense_reduce_vars = {},
                  .reduce_key_maps = {}};
  RewriteItems(blk.items, st, out.items);
  return out;
}

namespace {

void RecordSubObjPathPrefixes(std::string_view owner_prefix, std::string_view raw_path,
                              CrvSubObjRefSet& out, bool mark_leaf_wildcard = false) {
  if (raw_path.empty()) return;
  std::string full =
      owner_prefix.empty() ? std::string(raw_path)
                           : (std::string(owner_prefix) + "." + std::string(raw_path));
  for (size_t pos = 0u; (pos = full.find('.', pos)) != std::string::npos; ++pos) {
    out.prefixes.emplace(full.substr(0u, pos));
  }
  for (size_t pos = 0u; (pos = full.find("__elem_", pos)) != std::string::npos; pos += 7u) {
    out.prefixes.emplace(full.substr(0u, pos));
  }
  if (mark_leaf_wildcard) {
    out.prefixes.emplace(full);
    out.wildcard_arrays.emplace(std::move(full));
  }
}

void CollectSubObjRefsFromExpr(const ir::ConstraintExprPtr& ep, std::string_view owner_prefix,
                               CrvSubObjRefSet& out) {
  if (ep == nullptr) return;
  std::visit(
      [&](const auto& nd) {
        using T = std::decay_t<decltype(nd)>;
        if constexpr (std::is_same_v<T, ir::CVarRefExpr>) {
          RecordSubObjPathPrefixes(owner_prefix, nd.name, out);
        } else if constexpr (std::is_same_v<T, ir::CArrayIndexExpr>) {
          RecordSubObjPathPrefixes(owner_prefix, nd.array_name, out, !nd.field_suffix.empty());
          CollectSubObjRefsFromExpr(nd.index, owner_prefix, out);
        } else if constexpr (std::is_same_v<T, ir::CArraySizeExpr>) {
          RecordSubObjPathPrefixes(owner_prefix, nd.array_name, out);
        } else if constexpr (std::is_same_v<T, ir::CArrayReduceExpr>) {
          RecordSubObjPathPrefixes(owner_prefix, nd.array_name, out, nd.is_obj_array);
          CollectSubObjRefsFromExpr(nd.with_expr, owner_prefix, out);
        } else if constexpr (std::is_same_v<T, ir::CUnaryExpr> || std::is_same_v<T, ir::CCastExpr>) {
          CollectSubObjRefsFromExpr(nd.operand, owner_prefix, out);
        } else if constexpr (std::is_same_v<T, ir::CBinaryExpr>) {
          CollectSubObjRefsFromExpr(nd.lhs, owner_prefix, out);
          CollectSubObjRefsFromExpr(nd.rhs, owner_prefix, out);
        } else if constexpr (std::is_same_v<T, ir::CTernaryExpr>) {
          CollectSubObjRefsFromExpr(nd.cond, owner_prefix, out);
          CollectSubObjRefsFromExpr(nd.then_expr, owner_prefix, out);
          CollectSubObjRefsFromExpr(nd.else_expr, owner_prefix, out);
        } else if constexpr (std::is_same_v<T, ir::CSliceExpr>) {
          CollectSubObjRefsFromExpr(nd.base, owner_prefix, out);
        } else if constexpr (std::is_same_v<T, ir::CSysFuncExpr>) {
          CollectSubObjRefsFromExpr(nd.arg, owner_prefix, out);
        } else if constexpr (std::is_same_v<T, ir::CInsideExpr>) {
          CollectSubObjRefsFromExpr(nd.value, owner_prefix, out);
          for (const ir::CInsideRange& r : nd.ranges) {
            CollectSubObjRefsFromExpr(r.low, owner_prefix, out);
            CollectSubObjRefsFromExpr(r.high, owner_prefix, out);
          }
        } else if constexpr (std::is_same_v<T, ir::CLoopFoldExpr>) {
          CollectSubObjRefsFromExpr(nd.init_expr, owner_prefix, out);
          CollectSubObjRefsFromExpr(nd.limit_expr, owner_prefix, out);
          CollectSubObjRefsFromExpr(nd.step_expr, owner_prefix, out);
          CollectSubObjRefsFromExpr(nd.init_acc, owner_prefix, out);
          CollectSubObjRefsFromExpr(nd.body_expr, owner_prefix, out);
        }
      },
      ep->node);
}

void CollectSubObjRefsFromItems(const std::vector<ir::ConstraintItem>& items,
                                std::string_view owner_prefix, CrvSubObjRefSet& out) {
  for (const ir::ConstraintItem& item : items) {
    std::visit(
        [&](const auto& nd) {
          using T = std::decay_t<decltype(nd)>;
          if constexpr (std::is_same_v<T, ir::ConstraintExprItem>) {
            CollectSubObjRefsFromExpr(nd.expr, owner_prefix, out);
          } else if constexpr (std::is_same_v<T, ir::DistConstraintItem>) {
            CollectSubObjRefsFromExpr(nd.target, owner_prefix, out);
            for (const ir::DistItemIR& di : nd.items) {
              CollectSubObjRefsFromExpr(di.low, owner_prefix, out);
              CollectSubObjRefsFromExpr(di.high, owner_prefix, out);
              CollectSubObjRefsFromExpr(di.weight, owner_prefix, out);
            }
          } else if constexpr (std::is_same_v<T, ir::SolveOrderItem>) {
            for (const std::string& b : nd.before) RecordSubObjPathPrefixes(owner_prefix, b, out);
            for (const std::string& a : nd.after) RecordSubObjPathPrefixes(owner_prefix, a, out);
            for (const auto& e : nd.before_exprs) CollectSubObjRefsFromExpr(e, owner_prefix, out);
            for (const auto& e : nd.after_exprs) CollectSubObjRefsFromExpr(e, owner_prefix, out);
          } else if constexpr (std::is_same_v<T, ir::ImplicationConstraintItem>) {
            CollectSubObjRefsFromExpr(nd.cond, owner_prefix, out);
            CollectSubObjRefsFromItems(nd.body, owner_prefix, out);
          } else if constexpr (std::is_same_v<T, ir::IfElseConstraintItem>) {
            CollectSubObjRefsFromExpr(nd.cond, owner_prefix, out);
            CollectSubObjRefsFromItems(nd.then_body, owner_prefix, out);
            CollectSubObjRefsFromItems(nd.else_body, owner_prefix, out);
          } else if constexpr (std::is_same_v<T, ir::UniqueConstraintItem>) {
            for (const auto& t : nd.targets) CollectSubObjRefsFromExpr(t, owner_prefix, out);
          } else if constexpr (std::is_same_v<T, ir::ForeachConstraintItem>) {
            RecordSubObjPathPrefixes(owner_prefix, nd.array_name, out, true);
            CollectSubObjRefsFromItems(nd.body, owner_prefix, out);
          }
        },
        item.node);
  }
}

}  // namespace

bool CrvSubObjRefSet::IsReferenced(std::string_view pfx) const {
  if (pfx.empty()) return true;
  if (prefixes.contains(std::string(pfx))) return true;
  if (!wildcard_arrays.empty()) {
    for (size_t pos = 0u; (pos = pfx.find("__elem_", pos)) != std::string_view::npos; pos += 7u) {
      if (wildcard_arrays.contains(std::string(pfx.substr(0u, pos)))) return true;
    }
  }
  return false;
}

void CollectCrvConstraintSubObjRefs(const ir::ConstraintBlockIR& blk, std::string_view owner_prefix,
                                    CrvSubObjRefSet& out) {
  CollectSubObjRefsFromItems(blk.items, owner_prefix, out);
}

void CollectClassEnabledConstraintSubObjRefs(const ir::SimDesign& design, ClassId cid,
                                             const ClassObjectSlot& obj,
                                             std::string_view owner_prefix, CrvSubObjRefSet& out) {
  for (const ir::ConstraintClassIR& cc : design.constraint_classes) {
    if (cc.class_id != cid) continue;
    for (const ir::ConstraintBlockIR& blk : cc.constraints) {
      bool enabled = blk.enabled_by_default;
      if (const auto mit = obj.constraint_mode.find(blk.name); mit != obj.constraint_mode.end()) {
        enabled = mit->second;
      }
      if (enabled) CollectCrvConstraintSubObjRefs(blk, owner_prefix, out);
    }
    break;
  }
}

bool ClassHasActiveRandOrConstraint(const ir::SimDesign& design, const ClassObjectSlot& obj,
                                    ClassId cid) noexcept {
  if (!cid.IsValid() || cid.Index() >= design.classes.size()) return false;
  const ir::SimClassDef& cdef = design.classes[cid.Index()];
  for (size_t i = 0u; i < cdef.fields.size(); ++i) {
    const ir::ClassFieldMeta& fm = cdef.fields[i];
    if (IsCrvShadowedField(cdef, fm, i) || fm.class_id.IsValid() ||
        fm.rand_qual == ir::RandQualifier::kNone) {
      continue;
    }
    const auto mit = obj.field_rand_mode.find(fm.name);
    if (mit == obj.field_rand_mode.end() || mit->second) return true;
  }
  for (const ir::ConstraintClassIR& cc : design.constraint_classes) {
    if (cc.class_id != cid) continue;
    for (const ir::ConstraintBlockIR& blk : cc.constraints) {
      bool enabled = blk.enabled_by_default;
      if (const auto mit = obj.constraint_mode.find(blk.name); mit != obj.constraint_mode.end()) {
        enabled = mit->second;
      }
      if (enabled && !blk.items.empty()) return true;
    }
    break;
  }
  return false;
}

}  // namespace svpp::sim::detail
