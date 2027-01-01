// =============================================================================
// kernel_crv_rand_fields.hpp — Private CRV Array Snapshot, Writeback & Assoc Key Rewriting
// =============================================================================

/// @file kernel_crv_rand_fields.hpp
/// @brief Internal helpers shared between `kernel_crv_cov.cpp` and
///        `kernel_crv_cov_rand.cpp` for class-field array/queue/associative-array
///        snapshotting, deterministic sorted-key writeback, and sparse integer-key
///        associative-array constraint rewriting (IEEE 1800-2023 §7.8, §18.4–§18.5).

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "kernel_internal.hpp"

namespace svpp::sim::detail {

/// Maps a CRV array field key (e.g., `"aa"` or `"sub.aa"`) to its sorted
/// runtime integer keys whenever those keys differ from dense `0..N-1`.
using AssocKeyMap = std::unordered_map<std::string, std::vector<int64_t>>;

/// Reachable non-null nested sub-object discovered during `obj.randomize()`.
struct NestedRandObj {
  ObjectId oid = ObjectId::Invalid();
  ClassId cid = ClassId::Invalid();
  std::string prefix;
  bool active_rand = false;
};

/// Lightweight deterministic SplitMix64 PRNG for zero-solver unconstrained CRV draws.
class FastCrvRng {
 public:
  explicit FastCrvRng(uint64_t seed) noexcept
      : state_(seed == 0u ? 0x9E3779B97F4A7C15ULL : seed) {}

  [[nodiscard]] uint64_t NextU64() noexcept {
    uint64_t z = (state_ += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30u)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27u)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31u);
  }

  [[nodiscard]] uint64_t NextBounded(uint64_t bound) noexcept {
    if (bound <= 1u) {
      return 0u;
    }
    const uint64_t threshold = (uint64_t{0} - bound) % bound;
    uint64_t r = NextU64();
    while (r < threshold) {
      r = NextU64();
    }
    return r % bound;
  }

 private:
  uint64_t state_;
};

/// @brief Draws a clean 2-state random `Logic4` of exact width and signedness.
[[nodiscard]] inline Logic4 DrawFastRandomLogic4(uint32_t width, bool is_signed, FastCrvRng& rng) {
  const uint32_t w = width == 0u ? 1u : width;
  if (w <= 32u) {
    return Logic4::FromWordPair(w, is_signed, static_cast<uint32_t>(rng.NextU64()) & TopWordMask(w),
                                0u);
  }
  if (w <= 64u) {
    return Logic4::FromU64(w, rng.NextU64(), is_signed);
  }
  const size_t wc = WordCount(w);
  auto fill = [&](std::span<uint32_t> vw) {
    for (size_t i = 0u; i < vw.size(); i += 2u) {
      const uint64_t r = rng.NextU64();
      vw[i] = static_cast<uint32_t>(r & 0xFFFF'FFFFu);
      if (i + 1u < vw.size()) {
        vw[i + 1u] = static_cast<uint32_t>(r >> 32u);
      }
    }
    vw.back() &= TopWordMask(w);
  };
  if (wc <= 32u) {
    std::array<uint32_t, 32> vw{};
    static constexpr std::array<uint32_t, 32> kZeroXz{};
    fill(std::span<uint32_t>(vw.data(), wc));
    return Logic4::FromPlanesSpan(w, is_signed, std::span<const uint32_t>(vw.data(), wc),
                                  std::span<const uint32_t>(kZeroXz.data(), wc));
  }
  std::vector<uint32_t> vw(wc, 0u);
  const std::vector<uint32_t> xw(wc, 0u);
  fill(vw);
  return Logic4::FromPlanesSpan(w, is_signed, vw, xw);
}

/// @brief Returns true if `fm` has >= 2 fixed-size unpacked dimensions.
[[nodiscard]] inline bool IsCrvMultiFixedDims(const ir::ClassFieldMeta& fm) noexcept {
  return fm.unpacked_dims.size() >= 2u &&
         std::ranges::all_of(fm.unpacked_dims, [](const ir::ClassFieldDim& d) {
           return d.kind == ir::HvlKind::kDynArray && d.fixed_size > 0u;
         });
}

[[nodiscard]] inline bool IsCrvShadowedField(const ir::SimClassDef& def,
                                             const ir::ClassFieldMeta& fm, size_t idx) noexcept {
  const auto fit = def.field_index.find(fm.name);
  return fit != def.field_index.end() && fit->second != idx;
}

[[nodiscard]] inline std::vector<Logic4> CollectUniqueEnumVals(const ir::SimEnumDef& edef,
                                                               uint32_t width, bool is_signed) {
  std::vector<Logic4> vals;
  vals.reserve(edef.members.size());
  for (const auto& [mname, mval] : edef.members) {
    (void)mname;
    Logic4 norm = mval.Resize(width, is_signed).ToTwoState();
    if (std::ranges::find(vals, norm) == vals.end()) {
      vals.push_back(std::move(norm));
    }
  }
  return vals;
}

/// @brief Draws a clean 2-state random value uniformly from declared enum members.
[[nodiscard]] inline Logic4 DrawFastRandomEnum(const ir::SimEnumDef& edef, uint32_t width,
                                               bool is_signed, FastCrvRng& rng) {
  const uint32_t w = width == 0u ? 1u : width;
  if (edef.members.empty()) {
    return Logic4::Zero(w, is_signed);
  }
  if (edef.members.size() <= 16u) {
    std::array<Logic4, 16> uniq;
    size_t cnt = 0u;
    for (const auto& [mname, mval] : edef.members) {
      (void)mname;
      Logic4 norm = mval.Resize(w, is_signed).ToTwoState();
      bool dup = false;
      for (size_t k = 0u; k < cnt; ++k) {
        if (uniq[k] == norm) {
          dup = true;
          break;
        }
      }
      if (!dup) {
        uniq[cnt++] = std::move(norm);
      }
    }
    return uniq[static_cast<size_t>(rng.NextBounded(cnt))];
  }
  const std::vector<Logic4> vals = CollectUniqueEnumVals(edef, w, is_signed);
  return vals[static_cast<size_t>(rng.NextBounded(vals.size()))];
}

[[nodiscard]] inline bool IsFieldActiveForFastBypass(
    const ir::ClassFieldMeta& fm, const ClassObjectSlot& obj,
    const std::unordered_set<std::string>* only_set) {
  if (only_set != nullptr && !only_set->empty()) {
    return only_set->contains(fm.name);
  }
  if (fm.rand_qual == ir::RandQualifier::kNone) {
    return false;
  }
  const auto mit = obj.field_rand_mode.find(fm.name);
  return mit == obj.field_rand_mode.end() || mit->second;
}

/// @brief Snapshots a class field array/queue/associative-array into dense
///        element order (recording sparse integer keys when applicable).
[[nodiscard]] std::vector<Logic4> SnapshotCrvArrayField(const HvlHeap& heap, uint32_t dh,
                                                        const ir::ClassFieldMeta& fm,
                                                        const std::string& field_key,
                                                        AssocKeyMap* sparse_assoc_keys);

[[nodiscard]] inline bool CheckSingleObjFastBypass(
    const ir::SimDesign& design, const HvlHeap& heap, ObjectId oid, ClassId cid,
    const std::unordered_set<std::string>* only_set) {
  const auto* obj = heap.GetObject(oid);
  if (obj == nullptr || !cid.IsValid() || cid.Index() >= design.classes.size()) {
    return false;
  }
  bool enum_blk_enabled = false;
  for (const ir::ConstraintClassIR& cc : design.constraint_classes) {
    if (cc.class_id != cid) {
      continue;
    }
    for (const ir::ConstraintBlockIR& blk : cc.constraints) {
      bool enabled = blk.enabled_by_default;
      if (const auto mit = obj->constraint_mode.find(blk.name);
          mit != obj->constraint_mode.end()) {
        enabled = mit->second;
      }
      if (!enabled || blk.items.empty()) {
        continue;
      }
      if (blk.name == "__svpp_enum_domains") {
        enum_blk_enabled = true;
        continue;
      }
      return false;
    }
    break;
  }
  const ir::SimClassDef& cdef = design.classes[cid.Index()];
  for (size_t i = 0u; i < cdef.fields.size() && i < obj->fields.size(); ++i) {
    const ir::ClassFieldMeta& fm = cdef.fields[i];
    if (IsCrvShadowedField(cdef, fm, i) || fm.class_id.IsValid()) {
      continue;
    }
    const bool is_arr = fm.is_array || fm.hvl_kind == ir::HvlKind::kDynArray ||
                        fm.hvl_kind == ir::HvlKind::kQueue ||
                        fm.hvl_kind == ir::HvlKind::kAssocArray;
    if (IsFieldActiveForFastBypass(fm, *obj, only_set)) {
      if (fm.rand_qual == ir::RandQualifier::kRandc) {
        return false;
      }
      if (is_arr) {
        if (fm.hvl_elem_is_string || fm.hvl_elem_is_real || fm.hvl_elem_is_handle ||
            (fm.hvl_elem_kind != ir::HvlKind::kNone && !IsCrvMultiFixedDims(fm))) {
          return false;
        }
      } else if (fm.is_real || fm.hvl_kind != ir::HvlKind::kNone) {
        return false;
      }
    } else if (enum_blk_enabled && fm.rand_qual != ir::RandQualifier::kNone &&
               fm.enum_id.has_value() && *fm.enum_id < design.enums.size() &&
               !design.enums[*fm.enum_id].members.empty()) {
      const ir::SimEnumDef& edef = design.enums[*fm.enum_id];
      auto valid_v = [&](const Logic4& v, uint32_t w, bool sgn) {
        if (!v.IsKnown()) {
          return false;
        }
        const Logic4 norm = v.Resize(w, sgn);
        return std::ranges::any_of(
            edef.members, [&](const auto& m) { return m.second.Resize(w, sgn) == norm; });
      };
      if (is_arr) {
        for (const Logic4& ev :
             SnapshotCrvArrayField(heap, obj->fields[i].AsHandle(), fm, fm.name, nullptr)) {
          if (!valid_v(ev, fm.elem_width == 0u ? 1u : fm.elem_width, fm.elem_signed)) {
            return false;
          }
        }
      } else if (!valid_v(obj->fields[i].bits, fm.width, fm.is_signed)) {
        return false;
      }
    }
  }
  return true;
}

/// @brief Returns true iff `obj.randomize(...)` has zero active constraints across the root
///        object and all reachable active `rand` sub-objects and can bypass CRAVE/Z3 safely.
[[nodiscard]] inline bool CanFastBypassClassRandomize(
    const ir::SimDesign& design, const HvlHeap& heap, ObjectId root_oid, ClassId root_cid,
    const std::unordered_set<std::string>& only_set,
    const std::vector<NestedRandObj>& nested_objs) {
  if (!CheckSingleObjFastBypass(design, heap, root_oid, root_cid, &only_set)) {
    return false;
  }
  return std::ranges::all_of(nested_objs, [&](const NestedRandObj& n) {
    return !n.active_rand || CheckSingleObjFastBypass(design, heap, n.oid, n.cid, nullptr);
  });
}

/// @brief Fills an active array/queue/associative-array field in-place without solver overhead.
inline void FillFastArrayFieldInPlace(const ir::SimDesign& design, HvlHeap& heap,
                                      ObjectId target_oid, size_t field_idx,
                                      const ir::ClassFieldMeta& fm, FastCrvRng& rng) {
  auto* obj = heap.GetObject(target_oid);
  if (obj == nullptr || field_idx >= obj->fields.size()) {
    return;
  }
  const uint32_t ew = fm.elem_width == 0u ? 1u : fm.elem_width;
  const ir::SimEnumDef* edef =
      (fm.enum_id.has_value() && *fm.enum_id < design.enums.size() &&
       !design.enums[*fm.enum_id].members.empty())
          ? &design.enums[*fm.enum_id]
          : nullptr;
  auto draw = [&]() {
    return HvlValue::FromLogic(edef != nullptr ? DrawFastRandomEnum(*edef, ew, fm.elem_signed, rng)
                                               : DrawFastRandomLogic4(ew, fm.elem_signed, rng));
  };
  uint32_t dh = obj->fields[field_idx].AsHandle();
  if (fm.hvl_kind == ir::HvlKind::kAssocArray) {
    if (auto* aa = (dh != 0u) ? heap.GetAssocArray(dh) : nullptr; aa != nullptr) {
      if (aa->key_is_string) {
        for (auto& [k, ev] : aa->str_map) {
          (void)k;
          ev = draw();
        }
      } else {
        for (auto& [k, ev] : aa->int_map) {
          (void)k;
          ev = draw();
        }
      }
    }
    return;
  }
  if (IsCrvMultiFixedDims(fm)) {
    auto fill = [&](auto& self, uint32_t h, size_t d) -> void {
      if (auto* da = heap.GetDynArray(h); da != nullptr) {
        const size_t n = da->Size();
        if (d + 1u == fm.unpacked_dims.size()) {
          for (size_t i = 0u; i < n; ++i) {
            da->Set(i, draw());
          }
        } else {
          for (size_t i = 0u; i < n; ++i) {
            self(self, da->GetHandle(i), d + 1u);
          }
        }
      }
    };
    fill(fill, dh, 0u);
    return;
  }
  if (fm.hvl_kind == ir::HvlKind::kQueue) {
    if (auto* q = (dh != 0u) ? heap.GetQueue(dh) : nullptr; q != nullptr) {
      const size_t n = q->Size();
      for (size_t i = 0u; i < n; ++i) {
        q->Set(i, draw());
      }
    }
    return;
  }
  if (dh == 0u && !fm.is_dynamic_array && fm.fixed_array_size > 0u) {
    dh = heap.AllocDynArray(ew, fm.elem_signed, false, fm.fixed_array_size, fm.four_state,
                            fm.fixed_array_lo, fm.fixed_array_descending);
    obj = heap.GetObject(target_oid);
    if (obj == nullptr) {
      return;
    }
    obj->fields[field_idx] = HvlValue::FromHandle(dh);
  }
  if (auto* da = (dh != 0u) ? heap.GetDynArray(dh) : nullptr; da != nullptr) {
    const size_t n = da->Size();
    for (size_t i = 0u; i < n; ++i) {
      da->Set(i, draw());
    }
  }
}

/// @brief Randomizes all active `rand` fields (scalars, enums, arrays, and active nested
///        sub-objects) directly from the deterministic object PRNG without invoking Z3.
inline void FastRandomizeClassObject(const ir::SimDesign& design, HvlHeap& heap, ObjectId root_oid,
                                     ClassId root_cid,
                                     const std::unordered_set<std::string>& only_set,
                                     const std::vector<NestedRandObj>& nested_objs, uint32_t seed) {
  FastCrvRng rng(static_cast<uint64_t>(seed) ^ 0xD6E8FEB86659FD93ULL);
  auto fill_obj = [&](ObjectId tid, ClassId tcid,
                      const std::unordered_set<std::string>* only_ptr) {
    auto* obj = heap.GetObject(tid);
    if (obj == nullptr || !tcid.IsValid() || tcid.Index() >= design.classes.size()) {
      return;
    }
    const ir::SimClassDef& cdef = design.classes[tcid.Index()];
    for (size_t i = 0u; i < cdef.fields.size() && i < obj->fields.size(); ++i) {
      const ir::ClassFieldMeta& fm = cdef.fields[i];
      if (IsCrvShadowedField(cdef, fm, i) || fm.class_id.IsValid() ||
          !IsFieldActiveForFastBypass(fm, *obj, only_ptr)) {
        continue;
      }
      const bool is_arr = fm.is_array || fm.hvl_kind == ir::HvlKind::kDynArray ||
                          fm.hvl_kind == ir::HvlKind::kQueue ||
                          fm.hvl_kind == ir::HvlKind::kAssocArray;
      if (is_arr) {
        FillFastArrayFieldInPlace(design, heap, tid, i, fm, rng);
        obj = heap.GetObject(tid);
        if (obj == nullptr) {
          return;
        }
      } else if (fm.enum_id.has_value() && *fm.enum_id < design.enums.size() &&
                 !design.enums[*fm.enum_id].members.empty()) {
        obj->fields[i] = HvlValue::FromLogic(
            DrawFastRandomEnum(design.enums[*fm.enum_id], fm.width, fm.is_signed, rng));
      } else {
        obj->fields[i] = HvlValue::FromLogic(DrawFastRandomLogic4(fm.width, fm.is_signed, rng));
      }
    }
  };
  fill_obj(root_oid, root_cid, &only_set);
  for (const NestedRandObj& n : nested_objs) {
    if (n.active_rand) {
      fill_obj(n.oid, n.cid, nullptr);
    }
  }
}

/// @brief Builds a fast-bypass `SolveOutcome` for unconstrained `std::randomize` with array targets.
[[nodiscard]] inline SolveOutcome BuildFastStdRandOutcome(const ir::SimDesign& design,
                                                          const ir::RandomizeIrExpr& re,
                                                          const SolveRequest& snap_req,
                                                          FastCrvRng& rng) {
  SolveOutcome out;
  out.sat = true;
  const size_t n =
      std::min({re.std_targets.size(), re.std_target_names.size(), re.std_target_decls.size()});
  for (size_t i = 0u; i < n; ++i) {
    const ir::RandFieldDecl& decl = re.std_target_decls[i];
    const ir::IrLvalue& lv = re.std_targets[i];
    if (!decl.is_array) {
      Logic4 v = (lv.enum_id.has_value() && *lv.enum_id < design.enums.size() &&
                  !design.enums[*lv.enum_id].members.empty())
                     ? DrawFastRandomEnum(design.enums[*lv.enum_id], decl.width, decl.is_signed,
                                          rng)
                     : DrawFastRandomLogic4(decl.width, decl.is_signed, rng);
      out.assignments.emplace(re.std_target_names[i], std::move(v));
    } else {
      const auto ait = snap_req.array_values.find(re.std_target_names[i]);
      const size_t len = (ait != snap_req.array_values.end() && !ait->second.empty())
                             ? ait->second.size()
                             : decl.fixed_array_size;
      std::vector<Logic4> elems;
      elems.reserve(len);
      const uint32_t ew = decl.elem_width == 0u ? 1u : decl.elem_width;
      const ir::SimEnumDef* edef =
          (lv.enum_id.has_value() && *lv.enum_id < design.enums.size() &&
           !design.enums[*lv.enum_id].members.empty())
              ? &design.enums[*lv.enum_id]
              : nullptr;
      for (size_t k = 0u; k < len; ++k) {
        elems.push_back(edef != nullptr ? DrawFastRandomEnum(*edef, ew, decl.elem_signed, rng)
                                        : DrawFastRandomLogic4(ew, decl.elem_signed, rng));
      }
      out.array_assignments.emplace(re.std_target_names[i], std::move(elems));
    }
  }
  return out;
}

/// @brief Returns true if `fm` is an array-like CRV container (fixed unpacked
///        array, dynamic array, queue, or associative array).
[[nodiscard]] inline bool IsCrvArrayLikeField(const ir::ClassFieldMeta& fm) noexcept {
  return fm.is_array || fm.hvl_kind == ir::HvlKind::kDynArray ||
         fm.hvl_kind == ir::HvlKind::kQueue || fm.hvl_kind == ir::HvlKind::kAssocArray;
}

/// @brief Returns true if `fm` is a container of class-object handles.
[[nodiscard]] inline bool IsCrvObjArrayField(const ir::ClassFieldMeta& fm) noexcept {
  return fm.class_id.IsValid() && IsCrvArrayLikeField(fm);
}

/// @brief Computes flattened element count for fixed multi-dim unpacked fields.
[[nodiscard]] uint32_t ComputeCrvFlatFixedSize(const ir::ClassFieldMeta& fm) noexcept;

/// @brief Snapshots an associative array handle into deterministic sorted-key
///        element order, optionally recording sparse integer keys into
///        `sparse_assoc_keys`.
[[nodiscard]] std::vector<Logic4> SnapshotAssocArrayValues(
    const HvlHeap& heap, uint32_t dh, uint32_t elem_width, bool elem_signed,
    const std::string& field_key, AssocKeyMap* sparse_assoc_keys);

/// @brief Records sorted integer keys for an associative-array handle into
///        `sparse_assoc_keys` if the array has non-empty sparse integer keys.
void RecordAssocHandleSparseKeys(const HvlHeap& heap, uint32_t dh, const std::string& field_key,
                                 AssocKeyMap& sparse_assoc_keys);

/// @brief Writes solved element values back to an associative array handle in
///        deterministic sorted-key order (never creating or erasing keys).
void WriteAssocArrayValues(HvlHeap& heap, uint32_t dh, uint32_t elem_width, bool elem_signed,
                           const std::vector<Logic4>& vals);

/// @brief Writes solved array/queue/associative-array values back to a class
///        object field; returns true if a new container handle was lazily stored in the field.
bool WriteCrvArrayField(HvlHeap& heap, ObjectId target_oid, size_t field_idx,
                        const ir::ClassFieldMeta& fm, const std::vector<Logic4>& vals);

/// @brief Rewrites a constraint block to map sparse integer associative-array
///        keys and `foreach (aa[k])` iterators onto dense `0..N-1` solver slots.
[[nodiscard]] ir::ConstraintBlockIR RewriteSparseAssocConstraintBlock(
    const ir::ConstraintBlockIR& blk, const AssocKeyMap& sparse_assoc_keys);

/// @brief Set of sub-object prefixes referenced by active CRV constraints so
///        unreferenced non-rand sub-object graphs can be pruned during `randomize()`.
struct CrvSubObjRefSet {
  std::unordered_set<std::string> prefixes;
  std::unordered_set<std::string> wildcard_arrays;

  [[nodiscard]] bool IsReferenced(std::string_view pfx) const;
};

/// @brief Collects all sub-object field/array prefixes referenced by @p blk
///        (qualified under @p owner_prefix when non-empty).
void CollectCrvConstraintSubObjRefs(const ir::ConstraintBlockIR& blk, std::string_view owner_prefix,
                                    CrvSubObjRefSet& out);

/// @brief Collects all sub-object prefixes referenced by enabled class constraints of @p cid.
void CollectClassEnabledConstraintSubObjRefs(const ir::SimDesign& design, ClassId cid,
                                             const ClassObjectSlot& obj,
                                             std::string_view owner_prefix, CrvSubObjRefSet& out);

/// @brief Returns true iff @p obj of class @p cid has at least one active scalar/array
///        `rand`/`randc` field (excluding handle fields) or at least one enabled constraint block.
[[nodiscard]] bool ClassHasActiveRandOrConstraint(const ir::SimDesign& design,
                                                  const ClassObjectSlot& obj, ClassId cid) noexcept;

/// @brief Signal reader callback matching `Kernel::Impl::ReadEffectiveSignal`.
using CrvReadSignalFn = std::function<Result<Logic4>(SignalId)>;

/// @brief Snapshots all static properties (`static_fields`) across the inheritance hierarchy of
///        @p cid into `req.state_values` / `req.array_values` under @p prefix.
void SnapshotCrvClassStaticFields(const ir::SimDesign& design, const HvlHeap& heap, ClassId cid,
                                  std::string_view prefix, const CrvReadSignalFn& read_sig,
                                  SolveRequest& req, AssocKeyMap* sparse_assoc_keys);

/// @brief Scans enabled constraint blocks of @p root_ccir and `req.inline_constraints` for
///        `__svpp_static_sig_<id>` references (from scoped `Cfg::PROP` or `sub.PROP` static
///        accesses) and snapshots their live runtime values into `req`.
void SnapshotReferencedCrvStaticSignals(const ir::SimDesign& design, const HvlHeap& heap,
                                        const ir::ConstraintClassIR* root_ccir,
                                        const ClassObjectSlot& root_obj,
                                        const CrvReadSignalFn& read_sig, SolveRequest& req,
                                        AssocKeyMap* sparse_assoc_keys);

}  // namespace svpp::sim::detail
