/**
 * @file lower_expr_memo.cpp
 * @brief Depth- and context-scoped read-only expression resolution memo (`Lowerer::expr_resolve_memo_`).
 */
#include <algorithm>
#include <bit>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

inline constexpr uint32_t kMaxExprTagDepth = 8u;
inline constexpr uint64_t kDepthLimitSentinel = 0xDEADBEEFCAFEBABEULL;

inline void HashMixU64(uint64_t& h, uint64_t v) noexcept {
  h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6u) + (h >> 2u);
}

inline void HashMixSv(uint64_t& h, std::string_view sv) noexcept {
  uint64_t fnv = 14695981039346656037ULL;
  for (const char ch : sv) {
    fnv ^= static_cast<unsigned char>(ch);
    fnv *= 1099511628211ULL;
  }
  HashMixU64(h, fnv);
  HashMixU64(h, sv.size());
}

void HashScopeChain(uint64_t& h, const lang::CompactVector<lang::ScopeSegment>& chain) noexcept {
  HashMixU64(h, chain.size());
  for (const lang::ScopeSegment& seg : chain) {
    HashMixSv(h, seg.name);
    HashMixU64(h, seg.param_args.size());
  }
}

void HashExprNodeRec(uint64_t& h, const lang::Expr* expr, uint32_t depth) noexcept {
  if (expr == nullptr) {
    HashMixU64(h, 0x1111'2222'3333'4444ULL);
    return;
  }
  if (depth == 0u) {
    HashMixU64(h, kDepthLimitSentinel);
    return;
  }
  HashMixU64(h, expr->node.index());
  HashMixU64(h, expr->loc.file);
  HashMixU64(h, expr->loc.line);
  HashMixU64(h, expr->loc.column);
  std::visit(
      [&](const auto& node) noexcept {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, lang::IdentExpr>) {
          HashMixSv(h, node.package_scope);
          HashMixSv(h, node.name);
          HashScopeChain(h, node.scope_chain);
        } else if constexpr (std::is_same_v<T, lang::MemberExpr>) {
          HashMixSv(h, node.member);
          HashExprNodeRec(h, node.base.get(), depth - 1u);
        } else if constexpr (std::is_same_v<T, lang::IndexExpr>) {
          HashExprNodeRec(h, node.base.get(), depth - 1u);
          HashExprNodeRec(h, node.index.get(), depth - 1u);
        } else if constexpr (std::is_same_v<T, lang::SliceExpr>) {
          HashMixU64(h, static_cast<uint64_t>(node.kind));
          HashExprNodeRec(h, node.base.get(), depth - 1u);
          HashExprNodeRec(h, node.lhs.get(), depth - 1u);
          HashExprNodeRec(h, node.rhs.get(), depth - 1u);
        } else if constexpr (std::is_same_v<T, lang::CastExpr>) {
          HashMixSv(h, node.target_type);
          HashMixSv(h, node.package_scope);
          HashScopeChain(h, node.scope_chain);
          if (node.target_data_type != nullptr) {
            HashMixU64(h, static_cast<uint64_t>(node.target_data_type->kind));
            HashMixSv(h, node.target_data_type->package_name);
            HashMixSv(h, node.target_data_type->type_name);
            HashMixU64(h, node.target_data_type->packed_dims.size());
          }
          HashExprNodeRec(h, node.operand.get(), depth - 1u);
          HashExprNodeRec(h, node.width_expr.get(), depth - 1u);
        } else if constexpr (std::is_same_v<T, lang::CallExpr>) {
          HashMixU64(h, node.args.size());
          HashMixU64(h, node.has_array_with ? 1ULL : 0ULL);
          HashMixSv(h, node.array_with_iter);
          HashExprNodeRec(h, node.callee.get(), depth - 1u);
          HashExprNodeRec(h, node.array_with_expr.get(), depth - 1u);
          const size_t n = std::min<size_t>(node.args.size(), 4u);
          for (size_t i = 0u; i < n; ++i) {
            HashExprNodeRec(h, node.args[i].get(), depth - 1u);
          }
        } else if constexpr (std::is_same_v<T, lang::UnaryExpr>) {
          HashMixU64(h, static_cast<uint64_t>(node.op));
          HashExprNodeRec(h, node.operand.get(), depth - 1u);
        } else if constexpr (std::is_same_v<T, lang::BinaryExpr>) {
          HashMixU64(h, static_cast<uint64_t>(node.op));
          HashExprNodeRec(h, node.lhs.get(), depth - 1u);
          HashExprNodeRec(h, node.rhs.get(), depth - 1u);
        } else if constexpr (std::is_same_v<T, lang::TernaryExpr>) {
          HashExprNodeRec(h, node.cond.get(), depth - 1u);
          HashExprNodeRec(h, node.then_expr.get(), depth - 1u);
          HashExprNodeRec(h, node.else_expr.get(), depth - 1u);
        } else if constexpr (std::is_same_v<T, lang::IntLiteralExpr>) {
          HashMixSv(h, node.raw);
        } else if constexpr (std::is_same_v<T, lang::RealLiteralExpr>) {
          HashMixU64(h, std::bit_cast<uint64_t>(node.value));
        } else if constexpr (std::is_same_v<T, lang::StringLiteralExpr>) {
          HashMixSv(h, node.value);
        } else if constexpr (std::is_same_v<T, lang::TimeLiteralExpr>) {
          HashMixSv(h, node.raw);
        } else if constexpr (std::is_same_v<T, lang::ConcatExpr>) {
          HashMixU64(h, node.elements.size());
          const size_t n = std::min<size_t>(node.elements.size(), 4u);
          for (size_t i = 0u; i < n; ++i) {
            HashExprNodeRec(h, node.elements[i].get(), depth - 1u);
          }
        } else if constexpr (std::is_same_v<T, lang::ReplicateExpr>) {
          HashMixU64(h, node.elements.size());
          HashExprNodeRec(h, node.count.get(), depth - 1u);
          if (!node.elements.empty()) {
            HashExprNodeRec(h, node.elements[0].get(), depth - 1u);
          }
        } else if constexpr (std::is_same_v<T, lang::TaggedExpr>) {
          HashMixSv(h, node.member);
          HashExprNodeRec(h, node.value.get(), depth - 1u);
        } else if constexpr (std::is_same_v<T, lang::MatchesExpr>) {
          HashMixSv(h, node.member);
          HashMixSv(h, node.bind_var);
          HashMixU64(h, node.is_wildcard ? 1ULL : 0ULL);
          HashExprNodeRec(h, node.expr.get(), depth - 1u);
        } else if constexpr (std::is_same_v<T, lang::TypeOpExpr>) {
          HashMixU64(h, node.data_type != nullptr ? 1ULL : 0ULL);
          HashExprNodeRec(h, node.expr.get(), depth - 1u);
        }
      },
      expr->node);
}

[[nodiscard]] uint64_t ComputeExprContentTag(const lang::Expr& expr) noexcept {
  uint64_t h = 0x517cc1b727220a95ULL;
  HashExprNodeRec(h, &expr, kMaxExprTagDepth);
  return h;
}

[[nodiscard]] const std::string* TryUnqualifiedIdentName(const lang::Expr& expr) noexcept {
  if (const auto* id = std::get_if<lang::IdentExpr>(&expr.node);
      id != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
    return &id->name;
  }
  return nullptr;
}

}  // namespace

Lowerer::ExprResolveContext Lowerer::CaptureExprResolveContext(std::optional<size_t> sidx,
                                                               const LocalFrameBuilder* fb) const {
  return ExprResolveContext{
      .pass_epoch = expr_resolve_memo_.pass_epoch,
      .ctx_epoch = CurrentExprMemoContextEpoch(),
      .scopes_size = scopes_.size(),
      .signals_size = design_.signals.size(),
      .arrays_size = design_.arrays.size(),
      .classes_size = design_.classes.size(),
      .class_field_types_size = class_field_types_.size(),
      .pkg_signals_size = pkg_signals_.size(),
      .pkg_arrays_size = pkg_arrays_.size(),
      .clockings_size = design_.clockings.size(),
      .subprograms_size = design_.subprograms.size(),
      .iface_scopes_size = iface_scope_by_module_.size(),
      .aliases_size = design_.gate_switch.aliases.size(),
      .sidx = sidx.value_or(SIZE_MAX),
      .current_class_raw = current_class_.raw,
      .active_gen_ctx = active_gen_ctx_,
      .active_gen_scope = active_gen_scope_.value_or(SIZE_MAX),
      .active_local_imports = active_local_imports_,
      .active_local_imports_size =
          (active_local_imports_ != nullptr) ? active_local_imports_->size() : 0u,
      .fb = fb,
      .fb_id = (fb != nullptr) ? fb->frame_id : 0u,
      .fb_slots_size = (fb != nullptr && fb->slots != nullptr) ? fb->slots->size() : 0u,
      .fb_slot_names_size = (fb != nullptr) ? fb->slot_by_name.size() : 0u,
      .fb_type_names_size = (fb != nullptr) ? fb->type_by_name.size() : 0u,
      .fb_static_sigs_size = (fb != nullptr) ? fb->static_signals.size() : 0u,
      .fb_static_types_size = (fb != nullptr) ? fb->static_types.size() : 0u,
      .fb_static_arrs_size = (fb != nullptr) ? fb->static_arrays.size() : 0u,
      .fb_local_imports_size = (fb != nullptr) ? fb->local_imports.size() : 0u,
      .fb_local_params_size = (fb != nullptr) ? fb->local_val_params.size() : 0u,
      .fb_local_real_params_size = (fb != nullptr) ? fb->local_real_params.size() : 0u,
      .fb_local_str_params_size = (fb != nullptr) ? fb->local_str_params.size() : 0u,
      .fb_local_array_params_size = (fb != nullptr) ? fb->local_array_params.size() : 0u,
      .fb_slot_unpacked_dims_size = (fb != nullptr) ? fb->slot_unpacked_dims.size() : 0u,
      .fb_slot_ast_types_size = (fb != nullptr) ? fb->slot_ast_types.size() : 0u,
      .fb_static_sig_unpacked_dims_size =
          (fb != nullptr) ? fb->static_sig_unpacked_dims.size() : 0u,
      .current_pkg_ctx = current_pkg_ctx_,
  };
}

bool Lowerer::SyncExprResolveMemo(std::optional<size_t> sidx, const LocalFrameBuilder* fb) const {
  if (expr_resolve_memo_.pass_epoch == 0u || !block_typedefs_.empty() ||
      (fb != nullptr && !fb->array_with_index_slots.empty())) {
    if (expr_resolve_memo_.has_active_ctx) {
      expr_resolve_memo_.ClearAll();
    }
    return false;
  }
  ExprResolveContext cur = CaptureExprResolveContext(sidx, fb);
  if (!expr_resolve_memo_.has_active_ctx || expr_resolve_memo_.active_ctx != cur) {
    expr_resolve_memo_.ClearAll();
    expr_resolve_memo_.active_ctx = std::move(cur);
    expr_resolve_memo_.has_active_ctx = true;
    expr_resolve_memo_.outer_dim_pkg_ctx.clear();
  }
  return true;
}

const lang::ResolvedType* Lowerer::InferBaseStructType(const lang::Expr& expr,
                                                       std::optional<size_t> sidx,
                                                       const LocalFrameBuilder* fb) const {
  if (!SyncExprResolveMemo(sidx, fb)) {
    return InferBaseStructTypeUncached(expr, sidx, fb);
  }
  const std::string* ident_name = TryUnqualifiedIdentName(expr);
  if (ident_name != nullptr) {
    if (const auto it = expr_resolve_memo_.ident_struct_type.find(*ident_name);
        it != expr_resolve_memo_.ident_struct_type.end()) {
      if (it->second.touched_nonlocal) MarkNonLocalRef();
      return it->second.value;
    }
  } else if (expr_resolve_memo_.ast_depth > 0u) {
    const ExprMemoAstKey key{&expr, ComputeExprContentTag(expr)};
    if (const auto it = expr_resolve_memo_.ast_struct_type.find(key);
        it != expr_resolve_memo_.ast_struct_type.end()) {
      if (it->second.touched_nonlocal) MarkNonLocalRef();
      return it->second.value;
    }
  } else {
    return InferBaseStructTypeUncached(expr, sidx, fb);
  }

  const ExprResolveContext before_ctx = expr_resolve_memo_.active_ctx;
  const bool prev_nonlocal = saw_nonlocal_ref_;
  saw_nonlocal_ref_ = false;
  const lang::ResolvedType* result = InferBaseStructTypeUncached(expr, sidx, fb);
  const bool touched_nonlocal = saw_nonlocal_ref_;
  saw_nonlocal_ref_ = prev_nonlocal || touched_nonlocal;

  if (expr_resolve_memo_.has_active_ctx && expr_resolve_memo_.active_ctx == before_ctx &&
      CaptureExprResolveContext(sidx, fb) == before_ctx) {
    if (ident_name != nullptr) {
      expr_resolve_memo_.ident_struct_type.emplace(
          *ident_name, ExprMemoEntry<const lang::ResolvedType*>{result, touched_nonlocal});
    } else if (expr_resolve_memo_.ast_depth > 0u) {
      expr_resolve_memo_.ast_struct_type.emplace(
          ExprMemoAstKey{&expr, ComputeExprContentTag(expr)},
          ExprMemoEntry<const lang::ResolvedType*>{result, touched_nonlocal});
    }
  }
  return result;
}

const ir::SimClassDef* Lowerer::ResolveExprClassDef(const lang::Expr& e, std::optional<size_t> sidx,
                                                    const LocalFrameBuilder* fb) const {
  if (!SyncExprResolveMemo(sidx, fb)) {
    return ResolveExprClassDefUncached(e, sidx, fb);
  }
  const std::string* ident_name = TryUnqualifiedIdentName(e);
  if (ident_name != nullptr) {
    if (const auto it = expr_resolve_memo_.ident_class_def.find(*ident_name);
        it != expr_resolve_memo_.ident_class_def.end()) {
      if (it->second.touched_nonlocal) MarkNonLocalRef();
      return it->second.value;
    }
  } else if (expr_resolve_memo_.ast_depth > 0u) {
    const ExprMemoAstKey key{&e, ComputeExprContentTag(e)};
    if (const auto it = expr_resolve_memo_.ast_class_def.find(key);
        it != expr_resolve_memo_.ast_class_def.end()) {
      if (it->second.touched_nonlocal) MarkNonLocalRef();
      return it->second.value;
    }
  } else {
    return ResolveExprClassDefUncached(e, sidx, fb);
  }

  const ExprResolveContext before_ctx = expr_resolve_memo_.active_ctx;
  const bool prev_nonlocal = saw_nonlocal_ref_;
  saw_nonlocal_ref_ = false;
  const ir::SimClassDef* result = ResolveExprClassDefUncached(e, sidx, fb);
  const bool touched_nonlocal = saw_nonlocal_ref_;
  saw_nonlocal_ref_ = prev_nonlocal || touched_nonlocal;

  if (expr_resolve_memo_.has_active_ctx && expr_resolve_memo_.active_ctx == before_ctx &&
      CaptureExprResolveContext(sidx, fb) == before_ctx) {
    if (ident_name != nullptr) {
      expr_resolve_memo_.ident_class_def.emplace(
          *ident_name, ExprMemoEntry<const ir::SimClassDef*>{result, touched_nonlocal});
    } else if (expr_resolve_memo_.ast_depth > 0u) {
      expr_resolve_memo_.ast_class_def.emplace(
          ExprMemoAstKey{&e, ComputeExprContentTag(e)},
          ExprMemoEntry<const ir::SimClassDef*>{result, touched_nonlocal});
    }
  }
  return result;
}

std::optional<size_t> Lowerer::FindInterfaceScopeForExpr(const lang::Expr& base_expr,
                                                         std::optional<size_t> sidx,
                                                         const LocalFrameBuilder* fb) const {
  if (!SyncExprResolveMemo(sidx, fb)) {
    return FindInterfaceScopeForExprUncached(base_expr, sidx, fb);
  }
  const std::string* ident_name = TryUnqualifiedIdentName(base_expr);
  if (ident_name != nullptr) {
    if (const auto it = expr_resolve_memo_.ident_iface_scope.find(*ident_name);
        it != expr_resolve_memo_.ident_iface_scope.end()) {
      if (it->second.touched_nonlocal) MarkNonLocalRef();
      return it->second.value;
    }
  } else if (expr_resolve_memo_.ast_depth > 0u) {
    const ExprMemoAstKey key{&base_expr, ComputeExprContentTag(base_expr)};
    if (const auto it = expr_resolve_memo_.ast_iface_scope.find(key);
        it != expr_resolve_memo_.ast_iface_scope.end()) {
      if (it->second.touched_nonlocal) MarkNonLocalRef();
      return it->second.value;
    }
  } else {
    return FindInterfaceScopeForExprUncached(base_expr, sidx, fb);
  }

  const ExprResolveContext before_ctx = expr_resolve_memo_.active_ctx;
  const bool prev_nonlocal = saw_nonlocal_ref_;
  saw_nonlocal_ref_ = false;
  const std::optional<size_t> result = FindInterfaceScopeForExprUncached(base_expr, sidx, fb);
  const bool touched_nonlocal = saw_nonlocal_ref_;
  saw_nonlocal_ref_ = prev_nonlocal || touched_nonlocal;

  if (expr_resolve_memo_.has_active_ctx && expr_resolve_memo_.active_ctx == before_ctx &&
      CaptureExprResolveContext(sidx, fb) == before_ctx) {
    if (ident_name != nullptr) {
      expr_resolve_memo_.ident_iface_scope.emplace(
          *ident_name, ExprMemoEntry<std::optional<size_t>>{result, touched_nonlocal});
    } else if (expr_resolve_memo_.ast_depth > 0u) {
      expr_resolve_memo_.ast_iface_scope.emplace(
          ExprMemoAstKey{&base_expr, ComputeExprContentTag(base_expr)},
          ExprMemoEntry<std::optional<size_t>>{result, touched_nonlocal});
    }
  }
  return result;
}

OuterPackedDim Lowerer::ResolveOuterPackedDim(const lang::Expr& base, std::optional<size_t> sidx,
                                              const LocalFrameBuilder* fb,
                                              const std::string& pkg_ctx) const {
  if (!SyncExprResolveMemo(sidx, fb)) {
    return ResolveOuterPackedDimUncached(base, sidx, fb, pkg_ctx);
  }
  if (expr_resolve_memo_.outer_dim_pkg_ctx != pkg_ctx) {
    expr_resolve_memo_.ClearOuterDimMaps();
    expr_resolve_memo_.outer_dim_pkg_ctx = pkg_ctx;
  }
  const std::string* ident_name = TryUnqualifiedIdentName(base);
  if (ident_name != nullptr) {
    if (const auto it = expr_resolve_memo_.ident_outer_dim.find(*ident_name);
        it != expr_resolve_memo_.ident_outer_dim.end()) {
      if (it->second.touched_nonlocal) MarkNonLocalRef();
      return it->second.value;
    }
  } else if (expr_resolve_memo_.ast_depth > 0u) {
    const ExprMemoAstKey key{&base, ComputeExprContentTag(base)};
    if (const auto it = expr_resolve_memo_.ast_outer_dim.find(key);
        it != expr_resolve_memo_.ast_outer_dim.end()) {
      if (it->second.touched_nonlocal) MarkNonLocalRef();
      return it->second.value;
    }
  } else {
    return ResolveOuterPackedDimUncached(base, sidx, fb, pkg_ctx);
  }

  const ExprResolveContext before_ctx = expr_resolve_memo_.active_ctx;
  const bool prev_nonlocal = saw_nonlocal_ref_;
  saw_nonlocal_ref_ = false;
  const OuterPackedDim result = ResolveOuterPackedDimUncached(base, sidx, fb, pkg_ctx);
  const bool touched_nonlocal = saw_nonlocal_ref_;
  saw_nonlocal_ref_ = prev_nonlocal || touched_nonlocal;

  if (expr_resolve_memo_.has_active_ctx && expr_resolve_memo_.active_ctx == before_ctx &&
      expr_resolve_memo_.outer_dim_pkg_ctx == pkg_ctx &&
      CaptureExprResolveContext(sidx, fb) == before_ctx) {
    if (ident_name != nullptr) {
      expr_resolve_memo_.ident_outer_dim.emplace(
          *ident_name, ExprMemoEntry<OuterPackedDim>{result, touched_nonlocal});
    } else if (expr_resolve_memo_.ast_depth > 0u) {
      expr_resolve_memo_.ast_outer_dim.emplace(
          ExprMemoAstKey{&base, ComputeExprContentTag(base)},
          ExprMemoEntry<OuterPackedDim>{result, touched_nonlocal});
    }
  }
  return result;
}

}  // namespace svpp::frontend::detail
