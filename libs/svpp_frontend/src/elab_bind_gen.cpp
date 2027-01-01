/**
 * @file elab_bind_gen.cpp
 * @brief AST expression/bind deep-cloning, unnamed `genblkN` normalization, and generate-nested
 * `bind` extraction.
 */
#include "elab_bind_gen.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <utility>

#include "lower_context.hpp"

namespace svpp::frontend::detail {

namespace {

using IntEnv = std::unordered_map<std::string, int64_t>;

std::unique_ptr<lang::DataType> CloneDataType(const lang::DataType* dt, const IntEnv* subst);

lang::ClassParamArg CloneClassParamArg(const lang::ClassParamArg& arg, const IntEnv* subst) {
  lang::ClassParamArg out;
  out.param_name = arg.param_name;
  out.is_type = arg.is_type;
  out.type_val = CloneDataType(arg.type_val.get(), subst);
  out.expr_val = CloneAstExpr(arg.expr_val.get(), subst);
  return out;
}

lang::ScopeSegment CloneScopeSegment(const lang::ScopeSegment& seg, const IntEnv* subst) {
  lang::ScopeSegment out;
  out.name = seg.name;
  out.param_args.reserve(seg.param_args.size());
  for (const auto& a : seg.param_args) {
    out.param_args.push_back(CloneClassParamArg(a, subst));
  }
  return out;
}

std::unique_ptr<lang::DataType> CloneDataType(const lang::DataType* dt, const IntEnv* subst) {
  if (dt == nullptr) {
    return nullptr;
  }
  auto out = std::make_unique<lang::DataType>();
  out->kind = dt->kind;
  out->net_kind = dt->net_kind;
  out->is_signed = dt->is_signed;
  out->explicit_unsigned = dt->explicit_unsigned;
  out->is_packed = dt->is_packed;
  out->is_shortreal = dt->is_shortreal;
  out->package_name = dt->package_name;
  out->type_name = dt->type_name;
  out->modport_name = dt->modport_name;
  out->loc = dt->loc;
  for (const auto& d : dt->packed_dims) {
    out->packed_dims.push_back(CloneRangeDim(d, subst));
  }
  out->scope_segments.reserve(dt->scope_segments.size());
  for (const auto& seg : dt->scope_segments) {
    out->scope_segments.push_back(CloneScopeSegment(seg, subst));
  }
  for (const auto& a : dt->class_param_args) {
    out->class_param_args.push_back(CloneClassParamArg(a, subst));
  }
  return out;
}

thread_local std::array<const lang::TypedefDecl*, 32> g_active_typedef_decls{};
thread_local size_t g_active_typedef_depth = 0u;
thread_local const LocalFrameBuilder* g_active_local_frame = nullptr;

struct SavedBlockFrameState {
  LocalFrameBuilder* fb = nullptr;
  const std::vector<lang::ImportDecl>** imp_slot = nullptr;
  const std::vector<lang::ImportDecl>* prev_imp = nullptr;
  const LocalFrameBuilder* prev_fb = nullptr;
  std::unordered_map<std::string, lang::ResolvedType>* td_slot = nullptr;
  std::unordered_map<std::string, lang::ResolvedType> saved_typedefs;
  std::unordered_map<std::string, uint32_t> saved_slots;
  std::unordered_map<std::string, lang::ResolvedType> saved_types;
  std::unordered_map<std::string, SignalId> saved_statics;
  std::unordered_map<std::string, lang::ResolvedType> saved_static_types;
  std::unordered_map<std::string, ArrayId> saved_arrays;
  std::unordered_map<std::string, Logic4> saved_val_params;
  std::unordered_map<std::string, double> saved_real_params;
  std::unordered_map<std::string, std::string> saved_str_params;
  std::unordered_map<std::string, ClassConstArrayParam> saved_array_params;
  size_t saved_import_count = 0;
  std::vector<lang::ImportDecl> fallback_imports;
};

bool ItemsNeedGenblkLabel(const std::vector<lang::ModuleItem>& items) {
  for (const lang::ModuleItem& item : items) {
    if (std::holds_alternative<lang::ModuleInstDecl>(item.node) ||
        std::holds_alternative<lang::BindDecl>(item.node) ||
        std::holds_alternative<lang::GenerateForDecl>(item.node) ||
        std::holds_alternative<lang::GenerateIfDecl>(item.node)) {
      return true;
    }
  }
  return false;
}

void NormalizeUnnamedGeneratesInItems(std::vector<lang::ModuleItem>& items, uint32_t& gen_idx) {
  for (lang::ModuleItem& item : items) {
    if (auto* gfor = std::get_if<lang::GenerateForDecl>(&item.node); gfor != nullptr) {
      const uint32_t cur = gen_idx++;
      if (gfor->block_label.empty()) {
        gfor->block_label = fmt::format("genblk{}", cur);
      }
      uint32_t nested_idx = 1u;
      NormalizeUnnamedGeneratesInItems(gfor->body_items, nested_idx);
    } else if (auto* gif = std::get_if<lang::GenerateIfDecl>(&item.node); gif != nullptr) {
      const uint32_t cur = gen_idx++;
      auto normalize_if_chain = [&](auto&& self, lang::GenerateIfDecl& node,
                                    uint32_t block_num) -> void {
        if (node.then_label.empty() && ItemsNeedGenblkLabel(node.then_items)) {
          node.then_label = fmt::format("genblk{}", block_num);
        }
        uint32_t then_nested = 1u;
        NormalizeUnnamedGeneratesInItems(node.then_items, then_nested);
        if (node.else_items.size() == 1u && node.else_label.empty() &&
            std::holds_alternative<lang::GenerateIfDecl>(node.else_items.front().node)) {
          // Chained `else if` shares the same IEEE §27.6 `genblk<N>` number.
          self(self, std::get<lang::GenerateIfDecl>(node.else_items.front().node), block_num);
        } else {
          if (node.else_label.empty() && ItemsNeedGenblkLabel(node.else_items)) {
            node.else_label = fmt::format("genblk{}", block_num);
          }
          uint32_t else_nested = 1u;
          NormalizeUnnamedGeneratesInItems(node.else_items, else_nested);
        }
      };
      normalize_if_chain(normalize_if_chain, *gif, cur);
    }
  }
}

void CollectBlockLocalParams(const std::vector<lang::ModuleItem>& items,
                             std::vector<StashedGenerateBinds::LocalParamInit>& out) {
  for (const lang::ModuleItem& item : items) {
    if (const auto* pd = std::get_if<lang::ParamDecl>(&item.node);
        pd != nullptr && !pd->is_type_param && pd->default_value != nullptr) {
      out.push_back(StashedGenerateBinds::LocalParamInit{
          .name = pd->name,
          .init_expr = CloneAstExpr(pd->default_value.get()),
      });
    }
  }
}

StashedGenerateBinds::GenStep CloneGenStep(const StashedGenerateBinds::GenStep& s) {
  StashedGenerateBinds::GenStep out;
  out.is_for = s.is_for;
  out.is_else = s.is_else;
  out.label = s.label;
  out.var_name = s.var_name;
  out.cond = CloneAstExpr(s.cond.get());
  out.init_expr = CloneAstExpr(s.init_expr.get());
  out.step_expr = CloneAstExpr(s.step_expr.get());
  out.local_params.reserve(s.local_params.size());
  for (const auto& lp : s.local_params) {
    out.local_params.push_back(StashedGenerateBinds::LocalParamInit{
        .name = lp.name,
        .init_expr = CloneAstExpr(lp.init_expr.get()),
    });
  }
  return out;
}

void ExtractBindsRecursive(const std::string& mod_name, std::vector<lang::ModuleItem>& items,
                           std::vector<StashedGenerateBinds::GenStep>& chain,
                           StashedGenerateBinds& out) {
  std::vector<lang::ModuleItem> kept;
  kept.reserve(items.size());
  for (lang::ModuleItem& item : items) {
    if (auto* bd = std::get_if<lang::BindDecl>(&item.node); bd != nullptr && !chain.empty()) {
      std::vector<StashedGenerateBinds::GenStep> cloned_chain;
      cloned_chain.reserve(chain.size());
      for (const auto& step : chain) {
        cloned_chain.push_back(CloneGenStep(step));
      }
      out.entries.push_back(StashedGenerateBinds::Entry{
          .owner_module_name = mod_name,
          .gen_chain = std::move(cloned_chain),
          .bind_decl = std::move(*bd),
      });
      continue;
    }
    if (auto* gif = std::get_if<lang::GenerateIfDecl>(&item.node); gif != nullptr) {
      StashedGenerateBinds::GenStep step;
      step.is_for = false;
      step.is_else = false;
      step.label = gif->then_label;
      step.cond = CloneAstExpr(gif->cond.get());
      CollectBlockLocalParams(gif->then_items, step.local_params);
      chain.push_back(std::move(step));
      ExtractBindsRecursive(mod_name, gif->then_items, chain, out);
      chain.back().is_else = true;
      chain.back().label = gif->else_label;
      chain.back().local_params.clear();
      CollectBlockLocalParams(gif->else_items, chain.back().local_params);
      ExtractBindsRecursive(mod_name, gif->else_items, chain, out);
      chain.pop_back();
    } else if (auto* gfor = std::get_if<lang::GenerateForDecl>(&item.node); gfor != nullptr) {
      StashedGenerateBinds::GenStep step;
      step.is_for = true;
      step.label = gfor->block_label;
      step.var_name = gfor->var_name;
      step.init_expr = CloneAstExpr(gfor->init_expr.get());
      step.cond = CloneAstExpr(gfor->cond_expr.get());
      step.step_expr = CloneAstExpr(gfor->step_expr.get());
      CollectBlockLocalParams(gfor->body_items, step.local_params);
      chain.push_back(std::move(step));
      ExtractBindsRecursive(mod_name, gfor->body_items, chain, out);
      chain.pop_back();
    }
    kept.push_back(std::move(item));
  }
  items = std::move(kept);
}

}  // namespace

lang::RangeDim CloneRangeDim(const lang::RangeDim& rd, const IntEnv* subst) {
  lang::RangeDim out;
  out.kind = rd.kind;
  out.msb = CloneAstExpr(rd.msb.get(), subst);
  out.lsb = CloneAstExpr(rd.lsb.get(), subst);
  out.assoc_key_type = rd.assoc_key_type;
  return out;
}

lang::NamedConn CloneNamedConn(const lang::NamedConn& nc, const IntEnv* subst) {
  lang::NamedConn out;
  out.is_wildcard = nc.is_wildcard;
  out.is_unconnected = nc.is_unconnected;
  out.port_name = nc.port_name;
  out.expr = CloneAstExpr(nc.expr.get(), subst);
  return out;
}

lang::ExprPtr CloneAstExpr(const lang::Expr* expr, const IntEnv* subst_ints) {
  if (expr == nullptr) {
    return nullptr;
  }
  const SourceLoc loc = expr->loc;
  const SourceSpan span = expr->span;
  auto wrap = [&](lang::ExprVariant node) {
    return std::make_unique<lang::Expr>(
        lang::Expr{.node = std::move(node), .loc = loc, .span = span});
  };
  return std::visit(
      [&](const auto& node) -> lang::ExprPtr {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, lang::IntLiteralExpr> ||
                      std::is_same_v<T, lang::RealLiteralExpr> ||
                      std::is_same_v<T, lang::TimeLiteralExpr> ||
                      std::is_same_v<T, lang::StringLiteralExpr> ||
                      std::is_same_v<T, lang::DollarExpr> || std::is_same_v<T, lang::NullExpr> ||
                      std::is_same_v<T, lang::ThisExpr> || std::is_same_v<T, lang::SuperExpr>) {
          return wrap(node);
        } else if constexpr (std::is_same_v<T, lang::IdentExpr>) {
          if (subst_ints != nullptr && node.package_scope.empty() && node.scope_chain.empty()) {
            if (const auto it = subst_ints->find(node.name); it != subst_ints->end()) {
              if (it->second < 0) {
                return wrap(lang::UnaryExpr{
                    .op = lang::UnaryOp::kMinus,
                    .operand = wrap(lang::IntLiteralExpr{.raw = std::to_string(-it->second)}),
                });
              }
              return wrap(lang::IntLiteralExpr{.raw = std::to_string(it->second)});
            }
          }
          lang::IdentExpr copy;
          copy.package_scope = node.package_scope;
          copy.name = node.name;
          copy.scope_chain.reserve(node.scope_chain.size());
          for (const auto& seg : node.scope_chain) {
            copy.scope_chain.push_back(CloneScopeSegment(seg, subst_ints));
          }
          return wrap(std::move(copy));
        } else if constexpr (std::is_same_v<T, lang::MemberExpr>) {
          return wrap(lang::MemberExpr{.base = CloneAstExpr(node.base.get(), subst_ints),
                                       .member = node.member});
        } else if constexpr (std::is_same_v<T, lang::IndexExpr>) {
          return wrap(lang::IndexExpr{.base = CloneAstExpr(node.base.get(), subst_ints),
                                      .index = CloneAstExpr(node.index.get(), subst_ints)});
        } else if constexpr (std::is_same_v<T, lang::SliceExpr>) {
          lang::SliceExpr copy;
          copy.base = CloneAstExpr(node.base.get(), subst_ints);
          copy.lhs = CloneAstExpr(node.lhs.get(), subst_ints);
          copy.rhs = CloneAstExpr(node.rhs.get(), subst_ints);
          copy.kind = node.kind;
          return wrap(std::move(copy));
        } else if constexpr (std::is_same_v<T, lang::ConcatExpr>) {
          lang::ConcatExpr copy;
          for (const auto& el : node.elements) {
            copy.elements.push_back(CloneAstExpr(el.get(), subst_ints));
          }
          return wrap(std::move(copy));
        } else if constexpr (std::is_same_v<T, lang::ReplicateExpr>) {
          lang::ReplicateExpr copy;
          copy.count = CloneAstExpr(node.count.get(), subst_ints);
          for (const auto& el : node.elements) {
            copy.elements.push_back(CloneAstExpr(el.get(), subst_ints));
          }
          return wrap(std::move(copy));
        } else if constexpr (std::is_same_v<T, lang::UnaryExpr>) {
          return wrap(lang::UnaryExpr{.op = node.op,
                                      .operand = CloneAstExpr(node.operand.get(), subst_ints)});
        } else if constexpr (std::is_same_v<T, lang::BinaryExpr>) {
          return wrap(lang::BinaryExpr{.op = node.op,
                                       .lhs = CloneAstExpr(node.lhs.get(), subst_ints),
                                       .rhs = CloneAstExpr(node.rhs.get(), subst_ints)});
        } else if constexpr (std::is_same_v<T, lang::TernaryExpr>) {
          return wrap(
              lang::TernaryExpr{.cond = CloneAstExpr(node.cond.get(), subst_ints),
                                .then_expr = CloneAstExpr(node.then_expr.get(), subst_ints),
                                .else_expr = CloneAstExpr(node.else_expr.get(), subst_ints)});
        } else if constexpr (std::is_same_v<T, lang::CallExpr>) {
          lang::CallExpr copy;
          copy.callee = CloneAstExpr(node.callee.get(), subst_ints);
          copy.arg_names = node.arg_names;
          for (const auto& a : node.args) {
            copy.args.push_back(CloneAstExpr(a.get(), subst_ints));
          }
          return wrap(std::move(copy));
        } else if constexpr (std::is_same_v<T, lang::CastExpr>) {
          lang::CastExpr copy;
          copy.target_type = node.target_type;
          copy.package_scope = node.package_scope;
          copy.target_data_type = CloneDataType(node.target_data_type.get(), subst_ints);
          copy.width_expr = CloneAstExpr(node.width_expr.get(), subst_ints);
          copy.operand = CloneAstExpr(node.operand.get(), subst_ints);
          return wrap(std::move(copy));
        } else if constexpr (std::is_same_v<T, lang::InsideExpr>) {
          lang::InsideExpr copy;
          copy.value = CloneAstExpr(node.value.get(), subst_ints);
          for (const lang::InsideRange& r : node.ranges) {
            copy.ranges.push_back(lang::InsideRange{
                .low = CloneAstExpr(r.low.get(), subst_ints),
                .high = CloneAstExpr(r.high.get(), subst_ints),
                .is_tol_plus_minus = r.is_tol_plus_minus,
                .is_tol_plus_pct = r.is_tol_plus_pct,
            });
          }
          return wrap(std::move(copy));
        } else {
          return wrap(lang::IntLiteralExpr{.raw = "0"});
        }
      },
      expr->node);
}

lang::BindDecl CloneBindDecl(const lang::BindDecl& bd, const IntEnv* subst_ints) {
  lang::BindDecl out;
  out.target_scope = bd.target_scope;
  out.target_instances = bd.target_instances;
  out.loc = bd.loc;
  out.inst.module_type = bd.inst.module_type;
  out.inst.inst_name = bd.inst.inst_name;
  out.inst.loc = bd.inst.loc;
  if (bd.inst.array_range.has_value()) {
    out.inst.array_range = CloneRangeDim(*bd.inst.array_range, subst_ints);
  }
  out.inst.param_overrides.reserve(bd.inst.param_overrides.size());
  for (const auto& ov : bd.inst.param_overrides) {
    out.inst.param_overrides.push_back(CloneNamedConn(ov, subst_ints));
  }
  out.inst.port_conns.reserve(bd.inst.port_conns.size());
  for (const auto& pc : bd.inst.port_conns) {
    out.inst.port_conns.push_back(CloneNamedConn(pc, subst_ints));
  }
  return out;
}

void NormalizeUnnamedGenerateBlocks(lang::CompilationUnit& cu) {
  for (lang::ModuleDecl& mod : cu.modules) {
    uint32_t gen_idx = 1u;
    NormalizeUnnamedGeneratesInItems(mod.items, gen_idx);
  }
}

void ExtractGenerateNestedBinds(lang::CompilationUnit& cu, StashedGenerateBinds& stashed) {
  for (lang::ModuleDecl& mod : cu.modules) {
    std::vector<StashedGenerateBinds::GenStep> chain;
    ExtractBindsRecursive(mod.name, mod.items, chain, stashed);
  }
}

std::vector<lang::ScopeSegment> BuildDataTypeScopeChain(const lang::DataType& dt);
std::string BuildDataTypeQualifiedBase(const lang::DataType& dt);
bool TryEnterTypedefAstResolve(const lang::TypedefDecl* td) noexcept;
void LeaveTypedefAstResolve(const lang::TypedefDecl* td) noexcept;
void PrependResolvedUnpackedDims(
    const lang::CompactVector<lang::RangeDim>& ast_dims,
    std::vector<lang::ResolvedUnpackedDim>& out_dims, const void* ctx,
    std::optional<int64_t> (*eval_i64)(const void*, const lang::Expr&));

std::vector<lang::ScopeSegment> BuildDataTypeScopeChain(const lang::DataType& dt) {
  std::vector<lang::ScopeSegment> chain;
  chain.reserve(dt.scope_segments.size() + (dt.package_name.empty() ? 0u : 1u));
  if (!dt.package_name.empty()) {
    chain.push_back(lang::ScopeSegment{.name = std::string(dt.package_name)});
  }
  for (const lang::ScopeSegment& seg : dt.scope_segments) {
    chain.push_back(CloneScopeSegment(seg, nullptr));
  }
  return chain;
}

std::string BuildDataTypeQualifiedBase(const lang::DataType& dt) {
  std::string out;
  if (!dt.package_name.empty()) {
    out = std::string(dt.package_name);
  }
  for (const lang::ScopeSegment& seg : dt.scope_segments) {
    out = out.empty() ? seg.name : (out + "::" + seg.name);
  }
  return out.empty() ? std::string(dt.type_name) : (out + "::" + std::string(dt.type_name));
}

bool TryEnterTypedefAstResolve(const lang::TypedefDecl* td) noexcept {
  if (td == nullptr || g_active_typedef_depth >= g_active_typedef_decls.size()) {
    return false;
  }
  for (size_t i = 0u; i < g_active_typedef_depth; ++i) {
    if (g_active_typedef_decls[i] == td) {
      return false;
    }
  }
  g_active_typedef_decls[g_active_typedef_depth++] = td;
  return true;
}

void LeaveTypedefAstResolve(const lang::TypedefDecl* td) noexcept {
  if (td == nullptr) {
    return;
  }
  for (size_t i = g_active_typedef_depth; i-- > 0u;) {
    if (g_active_typedef_decls[i] == td) {
      g_active_typedef_decls[i] = g_active_typedef_decls[--g_active_typedef_depth];
      return;
    }
  }
}

void PrependResolvedUnpackedDims(
    const lang::CompactVector<lang::RangeDim>& ast_dims,
    std::vector<lang::ResolvedUnpackedDim>& out_dims, const void* ctx,
    std::optional<int64_t> (*eval_i64)(const void*, const lang::Expr&)) {
  if (ast_dims.empty()) {
    return;
  }
  std::vector<lang::ResolvedUnpackedDim> prefix;
  prefix.reserve(ast_dims.size() + out_dims.size());
  for (const lang::RangeDim& d : ast_dims) {
    lang::ResolvedUnpackedDim rd;
    rd.kind = d.kind;
    rd.assoc_key_type = d.assoc_key_type;
    if (d.kind == lang::RangeDim::Kind::kRange && d.msb != nullptr && d.lsb != nullptr) {
      const auto hi = eval_i64(ctx, *d.msb);
      const auto lo = eval_i64(ctx, *d.lsb);
      if (hi.has_value() && lo.has_value()) {
        rd.left = static_cast<int32_t>(*hi);
        rd.right = static_cast<int32_t>(*lo);
        const uint64_t diff = (*hi >= *lo)
                                  ? (static_cast<uint64_t>(*hi) - static_cast<uint64_t>(*lo))
                                  : (static_cast<uint64_t>(*lo) - static_cast<uint64_t>(*hi));
        rd.count = (diff >= std::numeric_limits<uint32_t>::max())
                       ? std::numeric_limits<uint32_t>::max()
                       : static_cast<uint32_t>(diff + 1u);
      }
    } else if (d.kind == lang::RangeDim::Kind::kSize && d.msb != nullptr) {
      if (const auto sz = eval_i64(ctx, *d.msb); sz.has_value()) {
        rd.left = 0;
        rd.right = static_cast<int32_t>((*sz > 0) ? (*sz - 1) : 0);
        rd.count = static_cast<uint32_t>(std::max<int64_t>(0, *sz));
      } else if (const auto* id = std::get_if<lang::IdentExpr>(&d.msb->node);
                 id != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
        rd.kind = lang::RangeDim::Kind::kAssociative;
        rd.assoc_key_type = id->name;
      }
    }
    prefix.push_back(std::move(rd));
  }
  prefix.insert(prefix.end(), out_dims.begin(), out_dims.end());
  out_dims = std::move(prefix);
}

const LocalFrameBuilder* GetActiveLocalFrame() noexcept;
const LocalFrameBuilder* SetActiveLocalFrame(const LocalFrameBuilder* fb) noexcept;
void* PushBlockFrameGuard(LocalFrameBuilder* fb, const lang::CompactVector<lang::ImportDecl>& imps,
                          const std::vector<lang::ImportDecl>*& active_imps,
                          std::unordered_map<std::string, lang::ResolvedType>* block_tds);
void PopBlockFrameGuard(void* state) noexcept;
std::optional<Result<Logic4>> TryEvalLocalArrayParamElem(
    const LocalFrameBuilder* fb, const lang::IdentExpr& bid, const lang::Expr& idx_expr,
    const void* ctx, Result<int64_t> (*eval_i64)(const void*, const lang::Expr&));

const LocalFrameBuilder* GetActiveLocalFrame() noexcept {
  return g_active_local_frame;
}

const LocalFrameBuilder* SetActiveLocalFrame(const LocalFrameBuilder* fb) noexcept {
  (void)BumpExprMemoContextEpoch();
  const LocalFrameBuilder* prev = g_active_local_frame;
  g_active_local_frame = fb;
  return prev;
}

void* PushBlockFrameGuard(LocalFrameBuilder* fb, const lang::CompactVector<lang::ImportDecl>& imps,
                          const std::vector<lang::ImportDecl>*& active_imps,
                          std::unordered_map<std::string, lang::ResolvedType>* block_tds) {
  (void)BumpExprMemoContextEpoch();
  auto* st = new SavedBlockFrameState();
  st->fb = fb;
  st->imp_slot = &active_imps;
  st->prev_imp = active_imps;
  st->td_slot = block_tds;
  if (block_tds != nullptr) {
    st->saved_typedefs = *block_tds;
  }
  if (fb != nullptr) {
    st->prev_fb = SetActiveLocalFrame(fb);
    st->saved_slots = fb->slot_by_name;
    st->saved_types = fb->type_by_name;
    st->saved_statics = fb->static_signals;
    st->saved_static_types = fb->static_types;
    st->saved_arrays = fb->static_arrays;
    st->saved_val_params = fb->local_val_params;
    st->saved_real_params = fb->local_real_params;
    st->saved_str_params = fb->local_str_params;
    st->saved_array_params = fb->local_array_params;
    st->saved_import_count = fb->local_imports.size();
    fb->local_imports.insert(fb->local_imports.end(), imps.begin(), imps.end());
    active_imps = &fb->local_imports;
  } else if (!imps.empty()) {
    if (st->prev_imp != nullptr) {
      st->fallback_imports = *st->prev_imp;
    }
    st->fallback_imports.insert(st->fallback_imports.end(), imps.begin(), imps.end());
    active_imps = &st->fallback_imports;
  }
  return st;
}

void PopBlockFrameGuard(void* raw) noexcept {
  (void)BumpExprMemoContextEpoch();
  auto* st = static_cast<SavedBlockFrameState*>(raw);
  if (st == nullptr) {
    return;
  }
  if (st->fb != nullptr) {
    SetActiveLocalFrame(st->prev_fb);
    st->fb->local_imports.resize(st->saved_import_count);
    st->fb->slot_by_name = std::move(st->saved_slots);
    st->fb->type_by_name = std::move(st->saved_types);
    st->fb->static_signals = std::move(st->saved_statics);
    st->fb->static_types = std::move(st->saved_static_types);
    st->fb->static_arrays = std::move(st->saved_arrays);
    st->fb->local_val_params = std::move(st->saved_val_params);
    st->fb->local_real_params = std::move(st->saved_real_params);
    st->fb->local_str_params = std::move(st->saved_str_params);
    st->fb->local_array_params = std::move(st->saved_array_params);
  }
  if (st->imp_slot != nullptr) {
    *st->imp_slot = st->prev_imp;
  }
  if (st->td_slot != nullptr) {
    *st->td_slot = std::move(st->saved_typedefs);
  }
  delete st;
}

std::optional<Result<Logic4>> TryEvalLocalArrayParamElem(
    const LocalFrameBuilder* fb, const lang::IdentExpr& bid, const lang::Expr& idx_expr,
    const void* ctx, Result<int64_t> (*eval_i64)(const void*, const lang::Expr&)) {
  const LocalFrameBuilder* eff_fb = (fb != nullptr) ? fb : GetActiveLocalFrame();
  if (eff_fb == nullptr || !bid.package_scope.empty() || !bid.scope_chain.empty()) {
    return std::nullopt;
  }
  const auto ait = eff_fb->local_array_params.find(bid.name);
  if (ait == eff_fb->local_array_params.end()) {
    return std::nullopt;
  }
  auto idx_res = eval_i64(ctx, idx_expr);
  if (!idx_res.has_value()) {
    return Result<Logic4>(std::unexpected(std::move(idx_res).error()));
  }
  const ClassConstArrayParam& ca = ait->second;
  const bool asc = ca.left <= ca.right;
  if (asc ? (*idx_res >= ca.left && *idx_res <= ca.right)
          : (*idx_res <= ca.left && *idx_res >= ca.right)) {
    const auto sl = static_cast<size_t>(asc ? (*idx_res - ca.left) : (ca.left - *idx_res));
    if (sl < ca.elems.size()) {
      if (const auto* lv = std::get_if<Logic4>(&ca.elems[sl]); lv != nullptr) {
        return Result<Logic4>(*lv);
      }
    }
    return std::nullopt;
  }
  if (!ca.elems.empty()) {
    if (const auto* lv0 = std::get_if<Logic4>(&ca.elems[0]); lv0 != nullptr) {
      return Result<Logic4>(ca.is_four_state ? Logic4::AllX(lv0->Width(), lv0->IsSigned())
                                             : Logic4::Zero(lv0->Width(), lv0->IsSigned()));
    }
  }
  return std::nullopt;
}

std::optional<size_t> WalkDownScopePath(const std::vector<ScopeContext>& scopes, size_t start_sidx,
                                        const std::vector<std::string>& segs, size_t start_idx);
std::optional<size_t> TryWalkScopeFromGenPrefix(const std::vector<ScopeContext>& scopes,
                                                size_t start_sidx, std::string_view active_prefix,
                                                const std::vector<std::string>& segs);

std::optional<size_t> WalkDownScopePath(const std::vector<ScopeContext>& scopes, size_t start_sidx,
                                        const std::vector<std::string>& segs, size_t start_idx) {
  size_t cur = start_sidx;
  for (size_t i = start_idx; i < segs.size(); ++i) {
    bool matched = false;
    std::string acc;
    for (size_t j = i; j < segs.size(); ++j) {
      if (!acc.empty()) {
        acc.push_back('.');
      }
      acc += segs[j];
      if (const auto cit = scopes[cur].child_scopes.find(acc);
          cit != scopes[cur].child_scopes.end()) {
        cur = cit->second;
        i = j;
        matched = true;
        break;
      }
    }
    if (!matched) {
      return std::nullopt;
    }
  }
  return cur;
}

std::optional<size_t> TryWalkScopeFromGenPrefix(const std::vector<ScopeContext>& scopes,
                                                size_t start_sidx, std::string_view active_prefix,
                                                const std::vector<std::string>& segs) {
  if (!active_prefix.empty()) {
    std::string_view pfx = active_prefix;
    while (!pfx.empty()) {
      std::vector<std::string> prefixed;
      prefixed.reserve(segs.size() + 1u);
      prefixed.emplace_back(pfx);
      prefixed.insert(prefixed.end(), segs.begin(), segs.end());
      if (const auto res = WalkDownScopePath(scopes, start_sidx, prefixed, 0u); res.has_value()) {
        return res;
      }
      const size_t dot = pfx.rfind('.');
      if (dot == std::string_view::npos) {
        break;
      }
      pfx = pfx.substr(0u, dot);
    }
  }
  return WalkDownScopePath(scopes, start_sidx, segs, 0u);
}

ParsedTimeLiteral EvalTimeLiteralCore(std::string_view raw, ir::TimescaleInfo ts,
                                      int32_t global_prec) noexcept;

ParsedTimeLiteral EvalTimeLiteralCore(std::string_view raw, ir::TimescaleInfo ts,
                                      int32_t global_prec) noexcept {
  // IEEE 1800-2023 §5.8: Parse `<number><unit>` (`s`, `ms`, `us`, `ns`, `ps`, `fs`, `step`),
  // scale to active scope's `timeunit`, and round to active scope's `timeprecision`.
  std::string num_str;
  num_str.reserve(raw.size());
  bool has_dot = false;
  size_t pos = 0;
  while (pos < raw.size()) {
    const char c = raw[pos];
    if (c >= '0' && c <= '9') {
      num_str.push_back(c);
      ++pos;
    } else if (c == '.') {
      has_dot = true;
      num_str.push_back(c);
      ++pos;
    } else if (c == '_') {
      ++pos;
    } else {
      break;
    }
  }
  const std::string_view unit = raw.substr(pos);
  const uint64_t ticks_per_unit = ts.TicksPerUnit();
  if (unit == "step") {
    const uint64_t global_ticks_per_unit = ts.GlobalTicksPerUnit(global_prec);
    return ParsedTimeLiteral{
        .int_units = (global_ticks_per_unit <= 1u) ? 1u : 0u,
        .real_units = 1.0 / static_cast<double>(global_ticks_per_unit),
        .is_real = (global_ticks_per_unit > 1u),
        .is_step = true,
    };
  }
  int32_t lit_exp = ts.unit_exp;
  if (unit == "s")
    lit_exp = 0;
  else if (unit == "ms")
    lit_exp = -3;
  else if (unit == "us")
    lit_exp = -6;
  else if (unit == "ns")
    lit_exp = -9;
  else if (unit == "ps")
    lit_exp = -12;
  else if (unit == "fs")
    lit_exp = -15;
  const int32_t exp_diff = lit_exp - ts.unit_exp;
  // Exact integer fast path when the literal has no decimal point and unit >= module timeunit.
  if (!has_dot && exp_diff >= 0 && !num_str.empty()) {
    uint64_t v = std::strtoull(num_str.c_str(), nullptr, 10);
    bool overflow = false;
    for (int32_t i = 0; i < exp_diff; ++i) {
      if (v > std::numeric_limits<uint64_t>::max() / 10u) {
        overflow = true;
        break;
      }
      v *= 10u;
    }
    if (!overflow) {
      return ParsedTimeLiteral{
          .int_units = v,
          .real_units = static_cast<double>(v),
          .is_real = false,
          .is_step = false,
      };
    }
  }
  double val = !num_str.empty() ? std::strtod(num_str.c_str(), nullptr) : 0.0;
  double scaled_units = val * std::pow(10.0, static_cast<double>(exp_diff));
  if (scaled_units <= 0.0 || !std::isfinite(scaled_units)) {
    return ParsedTimeLiteral{};
  }
  // Round to design precision (`10^{precision_exp}` s), clamping before `llround` to prevent UB.
  constexpr double kMaxSafeLlround = 9223372036854774784.0;
  double raw_ticks = scaled_units * static_cast<double>(ticks_per_unit);
  if (!std::isfinite(raw_ticks) || raw_ticks <= 0.0) {
    return ParsedTimeLiteral{};
  }
  if (raw_ticks > kMaxSafeLlround) {
    raw_ticks = kMaxSafeLlround;
  }
  const auto rounded_ticks = static_cast<uint64_t>(std::llround(raw_ticks));
  if (ticks_per_unit <= 1u || (rounded_ticks % ticks_per_unit) == 0u) {
    const uint64_t int_u = rounded_ticks / ticks_per_unit;
    return ParsedTimeLiteral{
        .int_units = int_u,
        .real_units = static_cast<double>(int_u),
        .is_real = false,
        .is_step = false,
    };
  }
  const double quantized_units =
      static_cast<double>(rounded_ticks) / static_cast<double>(ticks_per_unit);
  const double clamped_q = std::clamp(quantized_units, 0.0, kMaxSafeLlround);
  return ParsedTimeLiteral{
      .int_units = static_cast<uint64_t>(std::llround(clamped_q)),
      .real_units = quantized_units,
      .is_real = true,
      .is_step = false,
  };
}

}  // namespace svpp::frontend::detail
