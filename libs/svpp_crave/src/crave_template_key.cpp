// =============================================================================
// crave_template_key.cpp — Structural Template Cache Keying & Eligibility
// =============================================================================
//
// Architectural invariants:
//   * Builds an exact, collision-free `TemplateCacheKey` covering `class_id`,
//     per-object `randc` ownership, effective per-field `rand_mode`, enabled
//     class `constraint_mode`, concrete lengths of ALL declared and flattened
//     sub-object arrays (including `outer_hops` handle arrays, non-rand state
//     arrays, and Phase-1 `size_overrides`), flattened `adhoc_fields` schema,
//     and an exact length-prefixed encoding of `req.inline_constraints`.
//   * Any change to outer or inner array lengths, sub-object topology/types,
//     sub-object constraint enablement, or `rand_mode` produces a distinct key
//     so cached templates NEVER reuse stale array lengths or constraints.
// =============================================================================

/// @file crave_template_key.cpp
/// @brief Structural template cache key construction, inline constraint encoding, and eligibility.

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <map>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "crave_internal.hpp"

namespace svpp::crave_adapter::detail {

namespace {

/// @brief Binary length-prefixed encoder for exact structural `ConstraintBlockIR` signatures.
class StructuralSigEncoder {
 public:
  void PutU8(uint8_t v) { buf_.push_back(static_cast<char>(v)); }

  void PutBool(bool v) { PutU8(v ? 1u : 0u); }

  void PutU32(uint32_t v) {
    char tmp[4];
    std::memcpy(tmp, &v, sizeof(v));
    buf_.append(tmp, sizeof(tmp));
  }

  void PutU64(uint64_t v) {
    char tmp[8];
    std::memcpy(tmp, &v, sizeof(v));
    buf_.append(tmp, sizeof(tmp));
  }

  void PutStr(std::string_view s) {
    PutU32(static_cast<uint32_t>(s.size()));
    buf_.append(s.data(), s.size());
  }

  void PutLogic4(const Logic4& v) {
    const uint32_t w = v.Width();
    PutU32(w);
    PutBool(v.IsSigned());
    for (uint32_t b = 0u; b < w; ++b) {
      PutU8(static_cast<uint8_t>(v.Bit(b)));
    }
  }

  void PutHops(const std::vector<ir::CIndexedPathHop>& hops) {
    PutU32(static_cast<uint32_t>(hops.size()));
    for (const ir::CIndexedPathHop& h : hops) {
      PutStr(h.array_name);
      PutExpr(h.index);
      PutStr(h.member_suffix);
    }
  }

  void PutExpr(const ir::ConstraintExprPtr& expr) {
    if (!expr) {
      PutU8(0u);
      return;
    }
    PutU8(static_cast<uint8_t>(expr->node.index() + 1u));
    std::visit(
        [&](const auto& node) {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, ir::CConstExpr>) {
            PutLogic4(node.value);
          } else if constexpr (std::is_same_v<T, ir::CVarRefExpr>) {
            PutStr(node.name);
            PutU32(node.width);
            PutBool(node.is_signed);
          } else if constexpr (std::is_same_v<T, ir::CArrayIndexExpr>) {
            PutStr(node.array_name);
            PutExpr(node.index);
            PutU32(node.elem_width);
            PutBool(node.elem_signed);
            PutStr(node.field_suffix);
            PutHops(node.outer_hops);
          } else if constexpr (std::is_same_v<T, ir::CArraySizeExpr>) {
            PutStr(node.array_name);
            PutHops(node.outer_hops);
          } else if constexpr (std::is_same_v<T, ir::CArrayReduceExpr>) {
            PutStr(node.array_name);
            PutU8(static_cast<uint8_t>(node.op));
            PutExpr(node.with_expr);
            PutStr(node.item_var);
            PutStr(node.index_var);
            PutU32(node.elem_width);
            PutBool(node.elem_signed);
            PutBool(node.is_obj_array);
          } else if constexpr (std::is_same_v<T, ir::CUnaryExpr>) {
            PutU8(static_cast<uint8_t>(node.op));
            PutExpr(node.operand);
          } else if constexpr (std::is_same_v<T, ir::CBinaryExpr>) {
            PutU8(static_cast<uint8_t>(node.op));
            PutExpr(node.lhs);
            PutExpr(node.rhs);
          } else if constexpr (std::is_same_v<T, ir::CTernaryExpr>) {
            PutExpr(node.cond);
            PutExpr(node.then_expr);
            PutExpr(node.else_expr);
          } else if constexpr (std::is_same_v<T, ir::CSliceExpr>) {
            PutExpr(node.base);
            PutU32(node.msb);
            PutU32(node.lsb);
          } else if constexpr (std::is_same_v<T, ir::CCastExpr>) {
            PutU32(node.target_width);
            PutU8(node.target_signed.has_value() ? (*node.target_signed ? 2u : 1u) : 0u);
            PutExpr(node.operand);
          } else if constexpr (std::is_same_v<T, ir::CSysFuncExpr>) {
            PutU8(static_cast<uint8_t>(node.kind));
            PutExpr(node.arg);
          } else if constexpr (std::is_same_v<T, ir::CInsideExpr>) {
            PutExpr(node.value);
            PutU32(static_cast<uint32_t>(node.ranges.size()));
            for (const ir::CInsideRange& r : node.ranges) {
              PutExpr(r.low);
              PutExpr(r.high);
              PutBool(r.is_tol_plus_minus);
              PutBool(r.is_tol_plus_pct);
            }
          } else if constexpr (std::is_same_v<T, ir::CLoopFoldExpr>) {
            PutStr(node.iter_var);
            PutU32(node.iter_width);
            PutBool(node.iter_signed);
            PutExpr(node.init_expr);
            PutExpr(node.limit_expr);
            PutU8(static_cast<uint8_t>(node.cond_op));
            PutBool(node.cond_signed);
            PutU32(node.cmp_width);
            PutExpr(node.step_expr);
            PutStr(node.acc_var);
            PutU32(node.result_width);
            PutBool(node.result_signed);
            PutBool(node.reverse_fold);
            PutExpr(node.init_acc);
            PutExpr(node.body_expr);
            PutU32(node.max_iters);
          }
        },
        expr->node);
  }

  void PutItems(const std::vector<ir::ConstraintItem>& items) {
    PutU32(static_cast<uint32_t>(items.size()));
    for (const ir::ConstraintItem& item : items) {
      PutU8(static_cast<uint8_t>(item.node.index() + 1u));
      std::visit(
          [&](const auto& node) {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, ir::ConstraintExprItem>) {
              PutExpr(node.expr);
              PutBool(node.is_soft);
              PutBool(node.is_disable_soft);
            } else if constexpr (std::is_same_v<T, ir::DistConstraintItem>) {
              PutExpr(node.target);
              PutBool(node.is_soft);
              PutU32(static_cast<uint32_t>(node.items.size()));
              for (const ir::DistItemIR& di : node.items) {
                PutExpr(di.low);
                PutExpr(di.high);
                PutExpr(di.weight);
                PutU8(static_cast<uint8_t>(di.kind));
              }
            } else if constexpr (std::is_same_v<T, ir::SolveOrderItem>) {
              PutU32(static_cast<uint32_t>(node.before.size()));
              for (const std::string& b : node.before) {
                PutStr(b);
              }
              PutU32(static_cast<uint32_t>(node.after.size()));
              for (const std::string& a : node.after) {
                PutStr(a);
              }
              PutU32(static_cast<uint32_t>(node.before_exprs.size()));
              for (const ir::ConstraintExprPtr& e : node.before_exprs) {
                PutExpr(e);
              }
              PutU32(static_cast<uint32_t>(node.after_exprs.size()));
              for (const ir::ConstraintExprPtr& e : node.after_exprs) {
                PutExpr(e);
              }
            } else if constexpr (std::is_same_v<T, ir::ImplicationConstraintItem>) {
              PutExpr(node.cond);
              PutItems(node.body);
            } else if constexpr (std::is_same_v<T, ir::IfElseConstraintItem>) {
              PutExpr(node.cond);
              PutItems(node.then_body);
              PutItems(node.else_body);
            } else if constexpr (std::is_same_v<T, ir::UniqueConstraintItem>) {
              PutU32(static_cast<uint32_t>(node.targets.size()));
              for (const ir::ConstraintExprPtr& t : node.targets) {
                PutExpr(t);
              }
            } else if constexpr (std::is_same_v<T, ir::ForeachConstraintItem>) {
              PutStr(node.array_name);
              PutStr(node.iter_var);
              PutHops(node.outer_hops);
              PutItems(node.body);
            }
          },
          item.node);
    }
  }

  void PutBlock(const ir::ConstraintBlockIR& blk) {
    PutStr(blk.name);
    PutBool(blk.is_soft);
    PutBool(blk.enabled_by_default);
    PutItems(blk.items);
  }

  [[nodiscard]] std::string Take() { return std::move(buf_); }

 private:
  std::string buf_;
};

[[nodiscard]] bool ItemHasLargeUnique(
    const ir::ConstraintItem& item,
    const std::unordered_map<std::string, size_t>& rand_array_sizes) {
  auto any_sub = [&](const std::vector<ir::ConstraintItem>& subs) {
    return std::ranges::any_of(
        subs, [&](const ir::ConstraintItem& s) { return ItemHasLargeUnique(s, rand_array_sizes); });
  };
  return std::visit(
      [&](const auto& node) -> bool {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::UniqueConstraintItem>) {
          for (const ir::ConstraintExprPtr& t : node.targets) {
            if (t != nullptr) {
              if (const auto* vr = std::get_if<ir::CVarRefExpr>(&t->node); vr != nullptr) {
                if (const auto it = rand_array_sizes.find(vr->name);
                    it != rand_array_sizes.end() && it->second >= kFastUniqueArrayThreshold) {
                  return true;
                }
              }
            }
          }
          return false;
        } else if constexpr (std::is_same_v<T, ir::ImplicationConstraintItem> ||
                             std::is_same_v<T, ir::ForeachConstraintItem>) {
          return any_sub(node.body);
        } else if constexpr (std::is_same_v<T, ir::IfElseConstraintItem>) {
          return any_sub(node.then_body) || any_sub(node.else_body);
        }
        return false;
      },
      item.node);
}

}  // namespace

size_t TemplateCacheKeyHash::operator()(const TemplateCacheKey& k) const noexcept {
  uint64_t h = 14695981039346656037ULL;
  auto mix = [&](uint64_t v) noexcept {
    h ^= v;
    h *= 1099511628211ULL;
  };
  auto mix_str = [&](std::string_view s) noexcept {
    mix(static_cast<uint64_t>(s.size()));
    for (unsigned char c : s) {
      mix(c);
    }
  };
  mix(k.class_id_raw);
  mix(k.has_randc ? 1u : 0u);
  mix(k.object_id_raw);
  mix(k.field_rand_mask.size());
  for (bool b : k.field_rand_mask) {
    mix(b ? 1u : 0u);
  }
  mix(k.constraint_mode_mask.size());
  for (bool b : k.constraint_mode_mask) {
    mix(b ? 1u : 0u);
  }
  mix(k.array_sizes.size());
  for (size_t sz : k.array_sizes) {
    mix(static_cast<uint64_t>(sz));
  }
  mix(k.adhoc_fields.size());
  for (const AdhocFieldKey& af : k.adhoc_fields) {
    mix_str(af.name);
    mix(af.width);
    mix(af.is_signed ? 1u : 0u);
    mix(static_cast<uint64_t>(af.qual));
    mix(af.is_array ? 1u : 0u);
    mix(af.is_dynamic_array ? 1u : 0u);
    mix(af.fixed_array_size);
    mix(af.elem_width);
    mix(af.elem_signed ? 1u : 0u);
  }
  mix_str(k.inline_constraints_sig);
  return static_cast<size_t>(h);
}

bool HasLargeUniqueArrayCandidate(const std::vector<const ir::ConstraintBlockIR*>& blocks,
                                  const std::unordered_map<std::string, size_t>& rand_array_sizes) {
  for (const ir::ConstraintBlockIR* blk : blocks) {
    if (blk != nullptr && std::ranges::any_of(blk->items, [&](const ir::ConstraintItem& item) {
          return ItemHasLargeUnique(item, rand_array_sizes);
        })) {
      return true;
    }
  }
  return false;
}

std::optional<TemplateCacheKeyBuildResult> BuildTemplateCacheKey(
    const sim::SolveRequest& req, const ir::ConstraintClassIR& cls,
    const std::vector<ir::RandFieldDecl>& fields,
    const std::vector<const ir::ConstraintBlockIR*>& blocks,
    const std::map<std::string, size_t>& size_overrides) {
  TemplateCacheKeyBuildResult res;
  std::unordered_map<std::string_view, size_t> last_field_idx;
  last_field_idx.reserve(fields.size());
  for (size_t i = 0u; i < fields.size(); ++i) {
    last_field_idx[fields[i].name] = i;
  }
  res.dedup_fields.reserve(last_field_idx.size());
  for (size_t i = 0u; i < fields.size(); ++i) {
    if (last_field_idx[fields[i].name] == i) {
      res.dedup_fields.push_back(&fields[i]);
    }
  }

  res.referenced_names = CollectReferencedFieldNames(blocks, fields);

  res.key.class_id_raw = cls.class_id.raw;
  res.key.field_rand_mask.reserve(res.dedup_fields.size());
  bool has_active_randc = false;
  std::unordered_set<std::string_view> known_field_array_names;
  std::unordered_map<std::string, size_t> active_rand_array_sizes;

  for (const ir::RandFieldDecl* fp : res.dedup_fields) {
    const ir::RandFieldDecl& f = *fp;
    bool effective_rand = (f.qual != ir::RandQualifier::kNone);
    if (const auto mit = req.field_rand_mode.find(f.name); mit != req.field_rand_mode.end()) {
      effective_rand = effective_rand && mit->second;
    }
    res.key.field_rand_mask.push_back(effective_rand);
    if (f.is_array) {
      known_field_array_names.insert(f.name);
      size_t arr_len = f.fixed_array_size;
      if (const auto soit = size_overrides.find(f.name); soit != size_overrides.end()) {
        arr_len = soit->second;
      } else if (const auto ait = req.array_values.find(f.name);
                 ait != req.array_values.end() && !ait->second.empty()) {
        arr_len = ait->second.size();
      }
      res.key.array_sizes.push_back(arr_len);
      if (effective_rand) {
        active_rand_array_sizes.emplace(f.name, arr_len);
      }
    } else if (effective_rand && f.qual == ir::RandQualifier::kRandc) {
      if (std::max<uint32_t>(1u, f.width) > crave::randc_max_bitsize) {
        // Wide `randc` (`> 16` bits) uses dynamic per-solve history exclusions -> bypass cache.
        return std::nullopt;
      }
      has_active_randc = true;
    }
  }

  if (HasLargeUniqueArrayCandidate(blocks, active_rand_array_sizes)) {
    // Large `unique` arrays (`>= kFastUniqueArrayThreshold`) use the $O(N)$ distinct sampler.
    return std::nullopt;
  }
  for (const auto& [arr_name, _] : req.array_values) {
    if (!known_field_array_names.contains(arr_name) && res.referenced_names.contains(arr_name)) {
      // Referenced external / non-field array sizes/values can vary -> bypass cache.
      return std::nullopt;
    }
  }

  res.key.has_randc = has_active_randc;
  res.key.object_id_raw = has_active_randc ? req.object_id.raw : 0u;

  res.key.constraint_mode_mask.reserve(cls.constraints.size());
  for (const ir::ConstraintBlockIR& blk : cls.constraints) {
    bool enabled = blk.enabled_by_default;
    if (const auto mit = req.constraint_mode.find(blk.name); mit != req.constraint_mode.end()) {
      enabled = mit->second;
    }
    res.key.constraint_mode_mask.push_back(enabled);
  }

  if (!req.adhoc_fields.empty()) {
    res.key.adhoc_fields.reserve(req.adhoc_fields.size());
    for (const ir::RandFieldDecl& af : req.adhoc_fields) {
      res.key.adhoc_fields.push_back(AdhocFieldKey{
          .name = af.name,
          .width = af.width,
          .is_signed = af.is_signed,
          .qual = af.qual,
          .is_array = af.is_array,
          .is_dynamic_array = af.is_dynamic_array,
          .fixed_array_size = af.fixed_array_size,
          .elem_width = af.elem_width,
          .elem_signed = af.elem_signed,
      });
    }
  }

  if (!req.inline_constraints.empty()) {
    StructuralSigEncoder enc;
    enc.PutU32(static_cast<uint32_t>(req.inline_constraints.size()));
    for (const ir::ConstraintBlockIR& blk : req.inline_constraints) {
      enc.PutBlock(blk);
    }
    res.key.inline_constraints_sig = enc.Take();
  }

  return res;
}

}  // namespace svpp::crave_adapter::detail
