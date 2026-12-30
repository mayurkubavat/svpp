/**
 * @file elab_bind_gen.cpp
 * @brief AST expression/bind deep-cloning, unnamed `genblkN` normalization, and generate-nested
 * `bind` extraction.
 */
#include "elab_bind_gen.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <utility>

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
  for (const auto& a : dt->class_param_args) {
    out->class_param_args.push_back(CloneClassParamArg(a, subst));
  }
  return out;
}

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

}  // namespace svpp::frontend::detail
