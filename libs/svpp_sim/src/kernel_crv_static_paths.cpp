// =============================================================================
// kernel_crv_static_paths.cpp — CRV Static-Field Snapshotting & Sub-Object Ref Analysis
// =============================================================================

/// @file kernel_crv_static_paths.cpp
/// @brief Implements live runtime snapshotting of class `static` properties
///        (`SimClassDef::static_fields` and scoped `__svpp_static_sig_<id>`
///        references) into `SolveRequest`, plus sub-object constraint reference
///        discovery across nested `outer_hops` indexed paths.

#include <fmt/format.h>

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_set>
#include <variant>
#include <vector>

#include "kernel_crv_rand_fields.hpp"

namespace svpp::sim::detail {

namespace {

constexpr std::string_view kStaticSigPrefix = "__svpp_static_sig_";

void SnapshotSingleStaticSignal(const ir::SimDesign& design, const HvlHeap& heap, SignalId sid,
                                const std::string& key, const CrvReadSignalFn& read_sig,
                                SolveRequest& req, AssocKeyMap* sparse_assoc_keys) {
  if (!sid.IsValid() || sid.Index() >= design.signals.size()) {
    return;
  }
  const ir::SimSignal& sig = design.signals[sid.Index()];
  const Logic4 raw = read_sig(sid).value_or(sig.init_val);
  if (sig.hvl_kind == ir::HvlKind::kNone) {
    const uint32_t w = std::max<uint32_t>(1u, sig.width);
    req.state_values.insert_or_assign(key, raw.Resize(w, sig.is_signed));
    return;
  }
  if (sig.hvl_kind == ir::HvlKind::kDynArray || sig.hvl_kind == ir::HvlKind::kQueue ||
      sig.hvl_kind == ir::HvlKind::kAssocArray) {
    const uint32_t dh = static_cast<uint32_t>(raw.ToU64().value_or(0u));
    const uint32_t ew = std::max<uint32_t>(1u, sig.hvl_elem_width);
    std::vector<Logic4> elems;
    if (sig.hvl_kind == ir::HvlKind::kAssocArray) {
      elems = SnapshotAssocArrayValues(heap, dh, ew, sig.hvl_elem_signed, key, sparse_assoc_keys);
    } else if (sig.hvl_kind == ir::HvlKind::kQueue) {
      if (const auto* q = heap.GetQueue(dh); q != nullptr) {
        elems.reserve(q->Size());
        for (size_t k = 0u; k < q->Size(); ++k) {
          elems.push_back(q->Get(k).bits.Resize(ew, sig.hvl_elem_signed));
        }
      }
    } else if (const auto* da = heap.GetDynArray(dh); da != nullptr) {
      elems.reserve(da->Size());
      for (size_t k = 0u; k < da->Size(); ++k) {
        elems.push_back(da->Get(k).bits.Resize(ew, sig.hvl_elem_signed));
      }
    }
    req.array_values.insert_or_assign(key, std::move(elems));
  }
}

void RecordStaticSigIfTagged(std::string_view name, std::unordered_set<std::string>& out) {
  if (name.starts_with(kStaticSigPrefix)) {
    out.emplace(name);
  }
}

void CollectStaticSigNamesFromExpr(const ir::ConstraintExprPtr& ep,
                                   std::unordered_set<std::string>& out) {
  if (ep == nullptr) {
    return;
  }
  std::visit(
      [&](const auto& nd) {
        using T = std::decay_t<decltype(nd)>;
        if constexpr (std::is_same_v<T, ir::CVarRefExpr>) {
          RecordStaticSigIfTagged(nd.name, out);
        } else if constexpr (std::is_same_v<T, ir::CArrayIndexExpr>) {
          RecordStaticSigIfTagged(nd.array_name, out);
          CollectStaticSigNamesFromExpr(nd.index, out);
          for (const ir::CIndexedPathHop& hop : nd.outer_hops) {
            CollectStaticSigNamesFromExpr(hop.index, out);
          }
        } else if constexpr (std::is_same_v<T, ir::CArraySizeExpr>) {
          RecordStaticSigIfTagged(nd.array_name, out);
          for (const ir::CIndexedPathHop& hop : nd.outer_hops) {
            CollectStaticSigNamesFromExpr(hop.index, out);
          }
        } else if constexpr (std::is_same_v<T, ir::CArrayReduceExpr>) {
          RecordStaticSigIfTagged(nd.array_name, out);
          CollectStaticSigNamesFromExpr(nd.with_expr, out);
        } else if constexpr (std::is_same_v<T, ir::CUnaryExpr> || std::is_same_v<T, ir::CCastExpr>) {
          CollectStaticSigNamesFromExpr(nd.operand, out);
        } else if constexpr (std::is_same_v<T, ir::CBinaryExpr>) {
          CollectStaticSigNamesFromExpr(nd.lhs, out);
          CollectStaticSigNamesFromExpr(nd.rhs, out);
        } else if constexpr (std::is_same_v<T, ir::CTernaryExpr>) {
          CollectStaticSigNamesFromExpr(nd.cond, out);
          CollectStaticSigNamesFromExpr(nd.then_expr, out);
          CollectStaticSigNamesFromExpr(nd.else_expr, out);
        } else if constexpr (std::is_same_v<T, ir::CSliceExpr>) {
          CollectStaticSigNamesFromExpr(nd.base, out);
        } else if constexpr (std::is_same_v<T, ir::CSysFuncExpr>) {
          CollectStaticSigNamesFromExpr(nd.arg, out);
        } else if constexpr (std::is_same_v<T, ir::CInsideExpr>) {
          CollectStaticSigNamesFromExpr(nd.value, out);
          for (const ir::CInsideRange& r : nd.ranges) {
            CollectStaticSigNamesFromExpr(r.low, out);
            CollectStaticSigNamesFromExpr(r.high, out);
          }
        } else if constexpr (std::is_same_v<T, ir::CLoopFoldExpr>) {
          CollectStaticSigNamesFromExpr(nd.init_expr, out);
          CollectStaticSigNamesFromExpr(nd.limit_expr, out);
          CollectStaticSigNamesFromExpr(nd.step_expr, out);
          CollectStaticSigNamesFromExpr(nd.init_acc, out);
          CollectStaticSigNamesFromExpr(nd.body_expr, out);
        }
      },
      ep->node);
}

void CollectStaticSigNamesFromItems(const std::vector<ir::ConstraintItem>& items,
                                    std::unordered_set<std::string>& out) {
  for (const ir::ConstraintItem& item : items) {
    std::visit(
        [&](const auto& nd) {
          using T = std::decay_t<decltype(nd)>;
          if constexpr (std::is_same_v<T, ir::ConstraintExprItem>) {
            CollectStaticSigNamesFromExpr(nd.expr, out);
          } else if constexpr (std::is_same_v<T, ir::DistConstraintItem>) {
            CollectStaticSigNamesFromExpr(nd.target, out);
            for (const ir::DistItemIR& di : nd.items) {
              CollectStaticSigNamesFromExpr(di.low, out);
              CollectStaticSigNamesFromExpr(di.high, out);
              CollectStaticSigNamesFromExpr(di.weight, out);
            }
          } else if constexpr (std::is_same_v<T, ir::SolveOrderItem>) {
            for (const auto& e : nd.before_exprs) {
              CollectStaticSigNamesFromExpr(e, out);
            }
            for (const auto& e : nd.after_exprs) {
              CollectStaticSigNamesFromExpr(e, out);
            }
          } else if constexpr (std::is_same_v<T, ir::ImplicationConstraintItem>) {
            CollectStaticSigNamesFromExpr(nd.cond, out);
            CollectStaticSigNamesFromItems(nd.body, out);
          } else if constexpr (std::is_same_v<T, ir::IfElseConstraintItem>) {
            CollectStaticSigNamesFromExpr(nd.cond, out);
            CollectStaticSigNamesFromItems(nd.then_body, out);
            CollectStaticSigNamesFromItems(nd.else_body, out);
          } else if constexpr (std::is_same_v<T, ir::UniqueConstraintItem>) {
            for (const auto& t : nd.targets) {
              CollectStaticSigNamesFromExpr(t, out);
            }
          } else if constexpr (std::is_same_v<T, ir::ForeachConstraintItem>) {
            RecordStaticSigIfTagged(nd.array_name, out);
            for (const ir::CIndexedPathHop& hop : nd.outer_hops) {
              CollectStaticSigNamesFromExpr(hop.index, out);
            }
            CollectStaticSigNamesFromItems(nd.body, out);
          }
        },
        item.node);
  }
}

void RecordSubObjPathPrefixes(std::string_view owner_prefix, std::string_view raw_path,
                              CrvSubObjRefSet& out, bool mark_leaf_wildcard = false) {
  if (raw_path.empty()) {
    return;
  }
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
                               CrvSubObjRefSet& out);

void RecordOuterHopsSubObjRefs(const std::vector<ir::CIndexedPathHop>& hops,
                               std::string_view owner_prefix, CrvSubObjRefSet& out) {
  if (!hops.empty()) {
    RecordSubObjPathPrefixes(owner_prefix, hops[0].array_name, out, true);
    for (const ir::CIndexedPathHop& hop : hops) {
      CollectSubObjRefsFromExpr(hop.index, owner_prefix, out);
    }
  }
}

void CollectSubObjRefsFromExpr(const ir::ConstraintExprPtr& ep, std::string_view owner_prefix,
                               CrvSubObjRefSet& out) {
  if (ep == nullptr) {
    return;
  }
  std::visit(
      [&](const auto& nd) {
        using T = std::decay_t<decltype(nd)>;
        if constexpr (std::is_same_v<T, ir::CVarRefExpr>) {
          RecordSubObjPathPrefixes(owner_prefix, nd.name, out);
        } else if constexpr (std::is_same_v<T, ir::CArrayIndexExpr>) {
          if (!nd.outer_hops.empty()) {
            RecordOuterHopsSubObjRefs(nd.outer_hops, owner_prefix, out);
          } else {
            RecordSubObjPathPrefixes(owner_prefix, nd.array_name, out, !nd.field_suffix.empty());
          }
          CollectSubObjRefsFromExpr(nd.index, owner_prefix, out);
        } else if constexpr (std::is_same_v<T, ir::CArraySizeExpr>) {
          if (!nd.outer_hops.empty()) {
            RecordOuterHopsSubObjRefs(nd.outer_hops, owner_prefix, out);
          } else {
            RecordSubObjPathPrefixes(owner_prefix, nd.array_name, out);
          }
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
            for (const std::string& b : nd.before) {
              RecordSubObjPathPrefixes(owner_prefix, b, out);
            }
            for (const std::string& a : nd.after) {
              RecordSubObjPathPrefixes(owner_prefix, a, out);
            }
            for (const auto& e : nd.before_exprs) {
              CollectSubObjRefsFromExpr(e, owner_prefix, out);
            }
            for (const auto& e : nd.after_exprs) {
              CollectSubObjRefsFromExpr(e, owner_prefix, out);
            }
          } else if constexpr (std::is_same_v<T, ir::ImplicationConstraintItem>) {
            CollectSubObjRefsFromExpr(nd.cond, owner_prefix, out);
            CollectSubObjRefsFromItems(nd.body, owner_prefix, out);
          } else if constexpr (std::is_same_v<T, ir::IfElseConstraintItem>) {
            CollectSubObjRefsFromExpr(nd.cond, owner_prefix, out);
            CollectSubObjRefsFromItems(nd.then_body, owner_prefix, out);
            CollectSubObjRefsFromItems(nd.else_body, owner_prefix, out);
          } else if constexpr (std::is_same_v<T, ir::UniqueConstraintItem>) {
            for (const auto& t : nd.targets) {
              CollectSubObjRefsFromExpr(t, owner_prefix, out);
            }
          } else if constexpr (std::is_same_v<T, ir::ForeachConstraintItem>) {
            if (!nd.outer_hops.empty()) {
              RecordOuterHopsSubObjRefs(nd.outer_hops, owner_prefix, out);
            } else {
              RecordSubObjPathPrefixes(owner_prefix, nd.array_name, out, true);
            }
            CollectSubObjRefsFromItems(nd.body, owner_prefix, out);
          }
        },
        item.node);
  }
}

}  // namespace

void SnapshotCrvClassStaticFields(const ir::SimDesign& design, const HvlHeap& heap, ClassId cid,
                                  std::string_view prefix, const CrvReadSignalFn& read_sig,
                                  SolveRequest& req, AssocKeyMap* sparse_assoc_keys) {
  if (!cid.IsValid() || cid.Index() >= design.classes.size()) {
    return;
  }
  const ir::SimClassDef& root_def = design.classes[cid.Index()];
  std::unordered_set<std::string> seen;
  ClassId cur = cid;
  for (uint32_t guard = 0u; guard < 32u && cur.IsValid() && cur.Index() < design.classes.size();
       ++guard) {
    const ir::SimClassDef& wdef = design.classes[cur.Index()];
    for (const auto& [sname, sid] : wdef.static_fields) {
      if (sname.find('.') != std::string::npos || root_def.field_index.contains(sname) ||
          !seen.insert(sname).second) {
        continue;
      }
      const std::string key = prefix.empty() ? sname : fmt::format("{}.{}", prefix, sname);
      SnapshotSingleStaticSignal(design, heap, sid, key, read_sig, req, sparse_assoc_keys);
    }
    cur = wdef.base_class;
  }
}

void SnapshotReferencedCrvStaticSignals(const ir::SimDesign& design, const HvlHeap& heap,
                                        const ir::ConstraintClassIR* root_ccir,
                                        const ClassObjectSlot& root_obj,
                                        const CrvReadSignalFn& read_sig, SolveRequest& req,
                                        AssocKeyMap* sparse_assoc_keys) {
  std::unordered_set<std::string> tagged;
  if (root_ccir != nullptr) {
    for (const ir::ConstraintBlockIR& blk : root_ccir->constraints) {
      bool enabled = blk.enabled_by_default;
      if (const auto mit = root_obj.constraint_mode.find(blk.name);
          mit != root_obj.constraint_mode.end()) {
        enabled = mit->second;
      }
      if (enabled) {
        CollectStaticSigNamesFromItems(blk.items, tagged);
      }
    }
  }
  for (const ir::ConstraintBlockIR& blk : req.inline_constraints) {
    CollectStaticSigNamesFromItems(blk.items, tagged);
  }
  for (const std::string& key : tagged) {
    const std::string_view suffix = std::string_view(key).substr(kStaticSigPrefix.size());
    uint32_t raw_id = 0u;
    const auto res = std::from_chars(suffix.data(), suffix.data() + suffix.size(), raw_id);
    if (res.ec == std::errc{} && res.ptr == suffix.data() + suffix.size()) {
      SnapshotSingleStaticSignal(design, heap, SignalId(raw_id), key, read_sig, req,
                                 sparse_assoc_keys);
    }
  }
}

bool CrvSubObjRefSet::IsReferenced(std::string_view pfx) const {
  if (pfx.empty()) {
    return true;
  }
  if (prefixes.contains(std::string(pfx))) {
    return true;
  }
  if (!wildcard_arrays.empty()) {
    for (size_t pos = 0u; (pos = pfx.find("__elem_", pos)) != std::string_view::npos; pos += 7u) {
      if (wildcard_arrays.contains(std::string(pfx.substr(0u, pos)))) {
        return true;
      }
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
    if (cc.class_id != cid) {
      continue;
    }
    for (const ir::ConstraintBlockIR& blk : cc.constraints) {
      bool enabled = blk.enabled_by_default;
      if (const auto mit = obj.constraint_mode.find(blk.name); mit != obj.constraint_mode.end()) {
        enabled = mit->second;
      }
      if (enabled) {
        CollectCrvConstraintSubObjRefs(blk, owner_prefix, out);
      }
    }
    break;
  }
}

bool ClassHasActiveRandOrConstraint(const ir::SimDesign& design, const ClassObjectSlot& obj,
                                    ClassId cid) noexcept {
  if (!cid.IsValid() || cid.Index() >= design.classes.size()) {
    return false;
  }
  const ir::SimClassDef& cdef = design.classes[cid.Index()];
  for (size_t i = 0u; i < cdef.fields.size(); ++i) {
    const ir::ClassFieldMeta& fm = cdef.fields[i];
    if (IsCrvShadowedField(cdef, fm, i) || fm.class_id.IsValid() ||
        fm.rand_qual == ir::RandQualifier::kNone) {
      continue;
    }
    const auto mit = obj.field_rand_mode.find(fm.name);
    if (mit == obj.field_rand_mode.end() || mit->second) {
      return true;
    }
  }
  for (const ir::ConstraintClassIR& cc : design.constraint_classes) {
    if (cc.class_id != cid) {
      continue;
    }
    for (const ir::ConstraintBlockIR& blk : cc.constraints) {
      bool enabled = blk.enabled_by_default;
      if (const auto mit = obj.constraint_mode.find(blk.name); mit != obj.constraint_mode.end()) {
        enabled = mit->second;
      }
      if (enabled && !blk.items.empty()) {
        return true;
      }
    }
    break;
  }
  return false;
}

}  // namespace svpp::sim::detail
