// =============================================================================
// elab_bind_gen.cpp — Generate-Scoped `bind`, §27.6 `genblkN`, & Cross-Branch `defparam`
// =============================================================================

#include "elab_bind_gen.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <unordered_set>
#include <utility>

#include "config_libmap.hpp"

namespace svpp::frontend::detail {

namespace {

using IntEnv = std::unordered_map<std::string, int64_t>;

std::unique_ptr<lang::DataType> CloneDataType(const lang::DataType* dt, const IntEnv* subst);

lang::RangeDim CloneRangeDim(const lang::RangeDim& rd, const IntEnv* subst) {
  lang::RangeDim out;
  out.kind = rd.kind;
  out.msb = CloneAstExpr(rd.msb.get(), subst);
  out.lsb = CloneAstExpr(rd.lsb.get(), subst);
  out.assoc_key_type = rd.assoc_key_type;
  return out;
}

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

lang::NamedConn CloneNamedConn(const lang::NamedConn& nc, const IntEnv* subst) {
  lang::NamedConn out;
  out.is_wildcard = nc.is_wildcard;
  out.is_unconnected = nc.is_unconnected;
  out.port_name = nc.port_name;
  out.expr = CloneAstExpr(nc.expr.get(), subst);
  return out;
}

std::optional<int64_t> EvalGenConstI64(const lang::Expr* e, const IntEnv& env) {
  if (e == nullptr) {
    return std::nullopt;
  }
  return std::visit(
      [&](const auto& node) -> std::optional<int64_t> {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, lang::IntLiteralExpr>) {
          if (auto lv = Logic4::ParseSvLiteral(node.raw); lv.has_value()) {
            if (auto u = lv->Resize(64u, lv->IsSigned()).ToU64(); u.has_value()) {
              return static_cast<int64_t>(*u);
            }
          }
          return std::nullopt;
        } else if constexpr (std::is_same_v<T, lang::IdentExpr>) {
          if (node.package_scope.empty() && node.scope_chain.empty()) {
            if (const auto it = env.find(node.name); it != env.end()) {
              return it->second;
            }
          }
          return std::nullopt;
        } else if constexpr (std::is_same_v<T, lang::UnaryExpr>) {
          const auto v = EvalGenConstI64(node.operand.get(), env);
          if (!v.has_value()) {
            return std::nullopt;
          }
          switch (node.op) {
            case lang::UnaryOp::kPlus:
              return v;
            case lang::UnaryOp::kMinus:
              return -(*v);
            case lang::UnaryOp::kBitNot:
              return static_cast<int64_t>(~static_cast<uint64_t>(*v));
            case lang::UnaryOp::kLogNot:
              return (*v == 0) ? 1 : 0;
            default:
              return std::nullopt;
          }
        } else if constexpr (std::is_same_v<T, lang::BinaryExpr>) {
          const auto lhs = EvalGenConstI64(node.lhs.get(), env);
          const auto rhs = EvalGenConstI64(node.rhs.get(), env);
          if (!lhs.has_value() || !rhs.has_value()) {
            return std::nullopt;
          }
          const int64_t a = *lhs;
          const int64_t b = *rhs;
          switch (node.op) {
            case lang::BinaryOp::kAdd:
              return a + b;
            case lang::BinaryOp::kSub:
              return a - b;
            case lang::BinaryOp::kMul:
              return a * b;
            case lang::BinaryOp::kDiv:
              return (b != 0) ? std::optional<int64_t>(a / b) : std::nullopt;
            case lang::BinaryOp::kMod:
              return (b != 0) ? std::optional<int64_t>(a % b) : std::nullopt;
            case lang::BinaryOp::kBitAnd:
              return static_cast<int64_t>(static_cast<uint64_t>(a) & static_cast<uint64_t>(b));
            case lang::BinaryOp::kBitOr:
              return static_cast<int64_t>(static_cast<uint64_t>(a) | static_cast<uint64_t>(b));
            case lang::BinaryOp::kBitXor:
              return static_cast<int64_t>(static_cast<uint64_t>(a) ^ static_cast<uint64_t>(b));
            case lang::BinaryOp::kLogAnd:
              return (a != 0 && b != 0) ? 1 : 0;
            case lang::BinaryOp::kLogOr:
              return (a != 0 || b != 0) ? 1 : 0;
            case lang::BinaryOp::kEq:
            case lang::BinaryOp::kCaseEq:
              return (a == b) ? 1 : 0;
            case lang::BinaryOp::kNeq:
            case lang::BinaryOp::kCaseNeq:
              return (a != b) ? 1 : 0;
            case lang::BinaryOp::kLt:
              return (a < b) ? 1 : 0;
            case lang::BinaryOp::kLe:
              return (a <= b) ? 1 : 0;
            case lang::BinaryOp::kGt:
              return (a > b) ? 1 : 0;
            case lang::BinaryOp::kGe:
              return (a >= b) ? 1 : 0;
            case lang::BinaryOp::kShl:
            case lang::BinaryOp::kAShl:
              return (b >= 0 && b < 63) ? std::optional<int64_t>(static_cast<int64_t>(
                                              static_cast<uint64_t>(a) << static_cast<uint64_t>(b)))
                                        : std::nullopt;
            case lang::BinaryOp::kShr:
            case lang::BinaryOp::kAShr:
              return (b >= 0 && b < 63) ? std::optional<int64_t>(static_cast<int64_t>(
                                              static_cast<uint64_t>(a) >> static_cast<uint64_t>(b)))
                                        : std::nullopt;
            default:
              return std::nullopt;
          }
        } else if constexpr (std::is_same_v<T, lang::TernaryExpr>) {
          const auto c = EvalGenConstI64(node.cond.get(), env);
          if (!c.has_value()) {
            return std::nullopt;
          }
          return (*c != 0) ? EvalGenConstI64(node.then_expr.get(), env)
                           : EvalGenConstI64(node.else_expr.get(), env);
        } else {
          return std::nullopt;
        }
      },
      e->node);
}

std::optional<int64_t> EvalBracketIndexText(std::string_view text, const IntEnv& env) {
  auto trim = [](std::string_view sv) {
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front())) != 0) {
      sv.remove_prefix(1u);
    }
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back())) != 0) {
      sv.remove_suffix(1u);
    }
    return sv;
  };
  text = trim(text);
  if (text.empty()) {
    return std::nullopt;
  }
  // Handle simple `lhs + rhs` / `lhs - rhs` / `lhs * rhs` / identifier / integer literal.
  for (const char op : {'+', '-'}) {
    const size_t pos = text.rfind(op);
    if (pos != std::string_view::npos && pos > 0u) {
      const auto l = EvalBracketIndexText(text.substr(0, pos), env);
      const auto r = EvalBracketIndexText(text.substr(pos + 1u), env);
      if (l.has_value() && r.has_value()) {
        return (op == '+') ? (*l + *r) : (*l - *r);
      }
    }
  }
  if (const size_t pos = text.rfind('*'); pos != std::string_view::npos && pos > 0u) {
    const auto l = EvalBracketIndexText(text.substr(0, pos), env);
    const auto r = EvalBracketIndexText(text.substr(pos + 1u), env);
    if (l.has_value() && r.has_value()) {
      return (*l) * (*r);
    }
  }
  if (const auto it = env.find(std::string(text)); it != env.end()) {
    return it->second;
  }
  char* endp = nullptr;
  const std::string s(text);
  const long long v = std::strtoll(s.c_str(), &endp, 10);
  if (endp != nullptr && *endp == '\0') {
    return static_cast<int64_t>(v);
  }
  return std::nullopt;
}

std::string EvalTargetScopeBrackets(std::string_view raw, const IntEnv& env) {
  std::string out;
  out.reserve(raw.size());
  size_t i = 0u;
  while (i < raw.size()) {
    if (raw[i] == '[') {
      const size_t close = raw.find(']', i + 1u);
      if (close != std::string_view::npos) {
        const std::string_view inner = raw.substr(i + 1u, close - (i + 1u));
        out.push_back('[');
        if (const auto val = EvalBracketIndexText(inner, env); val.has_value()) {
          out += std::to_string(*val);
        } else {
          out.append(inner);
        }
        out.push_back(']');
        i = close + 1u;
        continue;
      }
    }
    out.push_back(raw[i++]);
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

StashedGenerateBinds::GenStep CloneGenStep(const StashedGenerateBinds::GenStep& s) {
  StashedGenerateBinds::GenStep out;
  out.is_for = s.is_for;
  out.is_else = s.is_else;
  out.label = s.label;
  out.var_name = s.var_name;
  out.cond = CloneAstExpr(s.cond.get());
  out.init_expr = CloneAstExpr(s.init_expr.get());
  out.step_expr = CloneAstExpr(s.step_expr.get());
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
      chain.push_back(std::move(step));
      ExtractBindsRecursive(mod_name, gif->then_items, chain, out);
      chain.back().is_else = true;
      chain.back().label = gif->else_label;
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
      chain.push_back(std::move(step));
      ExtractBindsRecursive(mod_name, gfor->body_items, chain, out);
      chain.pop_back();
    }
    kept.push_back(std::move(item));
  }
  items = std::move(kept);
}

void CollectInstPathsAndMods(const lang::ElaboratedInstance& inst,
                             std::unordered_set<std::string>& inst_paths,
                             std::unordered_map<std::string, const lang::ElaboratedInstance*>& by_p,
                             std::vector<const lang::ElaboratedInstance*>& all_insts) {
  inst_paths.insert(inst.full_path);
  by_p.emplace(inst.full_path, &inst);
  all_insts.push_back(&inst);
  for (const lang::ElaboratedInstance& ch : inst.children) {
    CollectInstPathsAndMods(ch, inst_paths, by_p, all_insts);
  }
}

void FillInstanceIntEnv(const lang::ElaboratedInstance& inst, const lang::ElaboratedDesign& elab,
                        IntEnv& env) {
  for (const auto& [k, v] : elab.unit_enums) {
    if (auto u = v.Resize(64u, v.IsSigned()).ToU64(); u.has_value()) {
      env.insert_or_assign(k, static_cast<int64_t>(*u));
    }
  }
  for (const auto& [k, v] : inst.enum_constants) {
    if (auto u = v.Resize(64u, v.IsSigned()).ToU64(); u.has_value()) {
      env.insert_or_assign(k, static_cast<int64_t>(*u));
    }
  }
  for (const auto& [k, cv] : inst.params) {
    if (const auto* lv = std::get_if<Logic4>(&cv); lv != nullptr) {
      if (auto u = lv->Resize(64u, lv->IsSigned()).ToU64(); u.has_value()) {
        env.insert_or_assign(k, static_cast<int64_t>(*u));
      }
    }
  }
}

bool UnitAlreadyHasBind(const lang::CompilationUnit& cu, const lang::BindDecl& cand) {
  for (const lang::ModuleItem& ui : cu.unit_items) {
    if (const auto* bd = std::get_if<lang::BindDecl>(&ui.node); bd != nullptr) {
      if (bd->target_scope == cand.target_scope && bd->inst.module_type == cand.inst.module_type &&
          bd->inst.inst_name == cand.inst.inst_name &&
          bd->target_instances == cand.target_instances) {
        return true;
      }
    }
  }
  return false;
}

}  // namespace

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

bool MaterializeGenerateNestedBinds(const lang::ElaboratedDesign& elab,
                                    const StashedGenerateBinds& stashed,
                                    lang::CompilationUnit& cu) {
  if (stashed.Empty()) {
    return false;
  }
  std::unordered_set<std::string> inst_paths;
  std::unordered_map<std::string, const lang::ElaboratedInstance*> inst_by_path;
  std::vector<const lang::ElaboratedInstance*> all_insts;
  for (const lang::ElaboratedInstance& root : elab.roots) {
    CollectInstPathsAndMods(root, inst_paths, inst_by_path, all_insts);
  }
  std::unordered_set<std::string> known_modules;
  for (const lang::ModuleDecl& m : cu.modules) {
    known_modules.insert(m.name);
    known_modules.insert(std::string(StripLibMangle(m.name)));
  }

  bool added_any = false;
  for (const lang::ElaboratedInstance* inst : all_insts) {
    const std::string_view logical_mod = StripLibMangle(inst->module_name);
    for (const StashedGenerateBinds::Entry& entry : stashed.entries) {
      if (entry.owner_module_name != inst->module_name &&
          StripLibMangle(entry.owner_module_name) != logical_mod) {
        continue;
      }
      IntEnv base_env;
      FillInstanceIntEnv(*inst, elab, base_env);
      IntEnv genvars;

      auto eval_chain = [&](auto&& self, size_t step_idx, const std::string& gen_prefix,
                            const IntEnv& cur_env, const IntEnv& cur_genvars) -> void {
        if (step_idx >= entry.gen_chain.size()) {
          // Resolve `target_scope` and substitute genvars into `#(...)` and port connections.
          const std::string eval_target =
              EvalTargetScopeBrackets(entry.bind_decl.target_scope, cur_env);
          const bool is_mod_target = eval_target.find('.') == std::string::npos &&
                                     eval_target.find('[') == std::string::npos &&
                                     known_modules.contains(eval_target);

          std::string resolved_target = eval_target;
          if (!is_mod_target) {
            const std::string gen_rel_path =
                gen_prefix.empty()
                    ? fmt::format("{}.{}", inst->full_path, eval_target)
                    : fmt::format("{}.{}.{}", inst->full_path, gen_prefix, eval_target);
            const std::string inst_rel_path = fmt::format("{}.{}", inst->full_path, eval_target);
            if (inst_paths.contains(eval_target)) {
              resolved_target = eval_target;
            } else if (!gen_prefix.empty() && inst_paths.contains(gen_rel_path)) {
              resolved_target = gen_rel_path;
            } else if (inst_paths.contains(inst_rel_path)) {
              resolved_target = inst_rel_path;
            } else {
              resolved_target = gen_rel_path;
            }
          }

          // Substitute active genvars in port_conns, and both genvars + non-shadowed enclosing
          // params in param_overrides.
          IntEnv param_subst = cur_env;
          if (const auto tit = inst_by_path.find(resolved_target); tit != inst_by_path.end()) {
            for (const auto& [tp_name, _] : tit->second->params) {
              if (!cur_genvars.contains(tp_name)) {
                param_subst.erase(tp_name);
              }
            }
          }

          lang::BindDecl concrete;
          concrete.target_scope = resolved_target;
          concrete.loc = entry.bind_decl.loc;
          for (const std::string& filt : entry.bind_decl.target_instances) {
            const std::string ef = EvalTargetScopeBrackets(filt, cur_env);
            const std::string gen_filt = fmt::format("{}.{}.{}", inst->full_path, gen_prefix, ef);
            if (!gen_prefix.empty() && ef.find('.') == std::string::npos &&
                inst_paths.contains(gen_filt)) {
              concrete.target_instances.push_back(gen_filt);
            } else {
              concrete.target_instances.push_back(ef);
            }
          }
          concrete.inst.module_type = entry.bind_decl.inst.module_type;
          concrete.inst.inst_name = entry.bind_decl.inst.inst_name;
          concrete.inst.loc = entry.bind_decl.inst.loc;
          if (entry.bind_decl.inst.array_range.has_value()) {
            concrete.inst.array_range =
                CloneRangeDim(*entry.bind_decl.inst.array_range, &param_subst);
          }
          for (const auto& ov : entry.bind_decl.inst.param_overrides) {
            concrete.inst.param_overrides.push_back(CloneNamedConn(ov, &param_subst));
          }
          for (const auto& pc : entry.bind_decl.inst.port_conns) {
            concrete.inst.port_conns.push_back(CloneNamedConn(pc, &cur_genvars));
          }

          if (!UnitAlreadyHasBind(cu, concrete)) {
            const SourceLoc loc = concrete.loc;
            cu.unit_items.push_back(lang::ModuleItem{.node = std::move(concrete), .loc = loc});
            added_any = true;
          }
          return;
        }

        const StashedGenerateBinds::GenStep& step = entry.gen_chain[step_idx];
        if (!step.is_for) {
          const auto cond = EvalGenConstI64(step.cond.get(), cur_env);
          if (!cond.has_value()) {
            return;
          }
          const bool take_then = (*cond != 0);
          if (take_then == step.is_else) {
            return;
          }
          const std::string& lbl = step.label;
          const std::string next_pfx =
              lbl.empty() ? gen_prefix
                          : (gen_prefix.empty() ? lbl : fmt::format("{}.{}", gen_prefix, lbl));
          self(self, step_idx + 1u, next_pfx, cur_env, cur_genvars);
          return;
        }

        const auto init_v = EvalGenConstI64(step.init_expr.get(), cur_env);
        if (!init_v.has_value()) {
          return;
        }
        int64_t cur = *init_v;
        for (uint32_t iter = 0u; iter < 4096u; ++iter) {
          IntEnv next_env = cur_env;
          IntEnv next_gv = cur_genvars;
          next_env.insert_or_assign(step.var_name, cur);
          next_gv.insert_or_assign(step.var_name, cur);
          const auto cond = EvalGenConstI64(step.cond.get(), next_env);
          if (!cond.has_value() || *cond == 0) {
            break;
          }
          const std::string lbl = step.label.empty() ? fmt::format("genblk[{}]", cur)
                                                     : fmt::format("{}[{}]", step.label, cur);
          const std::string next_pfx =
              gen_prefix.empty() ? lbl : fmt::format("{}.{}", gen_prefix, lbl);
          self(self, step_idx + 1u, next_pfx, next_env, next_gv);

          if (step.step_expr != nullptr) {
            if (const auto* u = std::get_if<lang::UnaryExpr>(&step.step_expr->node);
                u != nullptr &&
                (u->op == lang::UnaryOp::kPostInc || u->op == lang::UnaryOp::kPreInc)) {
              ++cur;
            } else if (const auto* u2 = std::get_if<lang::UnaryExpr>(&step.step_expr->node);
                       u2 != nullptr &&
                       (u2->op == lang::UnaryOp::kPostDec || u2->op == lang::UnaryOp::kPreDec)) {
              --cur;
            } else {
              const auto next_val = EvalGenConstI64(step.step_expr.get(), next_env);
              if (!next_val.has_value()) {
                break;
              }
              cur = *next_val;
            }
          } else {
            break;
          }
        }
      };

      eval_chain(eval_chain, 0u, {}, base_env, genvars);
    }
  }
  return added_any;
}

bool HoistCrossBranchDefparams(const lang::ElaboratedDesign& elab, lang::CompilationUnit& cu) {
  if (elab.roots.empty()) {
    return false;
  }
  std::unordered_set<std::string> root_names;
  for (const lang::ElaboratedInstance& r : elab.roots) {
    root_names.insert(r.inst_name);
  }
  std::unordered_map<std::string, const lang::ElaboratedInstance*> by_path;
  std::unordered_set<std::string> inst_paths;
  std::vector<const lang::ElaboratedInstance*> all_insts;
  for (const lang::ElaboratedInstance& r : elab.roots) {
    CollectInstPathsAndMods(r, inst_paths, by_path, all_insts);
  }

  // Find rooted defparams declared inside non-root instances (or inside generate blocks) whose
  // target instance does not yet hold the defparam value.
  std::vector<lang::DefparamOverride> to_hoist;
  for (const lang::ElaboratedInstance* inst : all_insts) {
    if (inst->canonical_body == nullptr || inst->canonical_body->defparams.empty()) {
      continue;
    }
    const bool is_root = root_names.contains(inst->full_path);
    for (const lang::CanonicalDefparam& dp : inst->canonical_body->defparams) {
      if (is_root && dp.gen_prefix.empty()) {
        continue;
      }
      const size_t last_dot = dp.target_path.rfind('.');
      if (last_dot == std::string::npos || last_dot + 1u >= dp.target_path.size()) {
        continue;
      }
      const std::string target_inst = dp.target_path.substr(0, last_dot);
      const std::string param_name = dp.target_path.substr(last_dot + 1u);
      const size_t first_dot = target_inst.find('.');
      const std::string first_seg =
          (first_dot == std::string::npos) ? target_inst : target_inst.substr(0, first_dot);
      if (!root_names.contains(first_seg)) {
        continue;
      }
      const auto tit = by_path.find(target_inst);
      if (tit == by_path.end()) {
        continue;
      }
      const auto* desired_lv = std::get_if<Logic4>(&dp.value);
      if (desired_lv == nullptr) {
        continue;
      }
      const auto desired_u = desired_lv->Resize(64u, desired_lv->IsSigned()).ToU64();
      if (!desired_u.has_value()) {
        continue;
      }
      bool already_matches = false;
      if (const auto pit = tit->second->params.find(param_name); pit != tit->second->params.end()) {
        if (const auto* cur_lv = std::get_if<Logic4>(&pit->second); cur_lv != nullptr) {
          if (const auto cur_u = cur_lv->Resize(64u, cur_lv->IsSigned()).ToU64();
              cur_u.has_value() && *cur_u == *desired_u) {
            already_matches = true;
          }
        }
      }
      if (already_matches) {
        continue;
      }
      const auto signed_val = static_cast<int64_t>(*desired_u);
      lang::ExprPtr lit_expr;
      if (signed_val < 0) {
        lit_expr = std::make_unique<lang::Expr>(lang::Expr{
            .node =
                lang::UnaryExpr{
                    .op = lang::UnaryOp::kMinus,
                    .operand = std::make_unique<lang::Expr>(
                        lang::Expr{.node = lang::IntLiteralExpr{.raw = std::to_string(-signed_val)},
                                   .loc = dp.loc})},
            .loc = dp.loc,
        });
      } else {
        lit_expr = std::make_unique<lang::Expr>(lang::Expr{
            .node = lang::IntLiteralExpr{.raw = std::to_string(signed_val)},
            .loc = dp.loc,
        });
      }
      to_hoist.push_back(lang::DefparamOverride{
          .target_path = dp.target_path,
          .value = std::move(lit_expr),
          .loc = dp.loc,
      });
    }
  }

  if (to_hoist.empty()) {
    return false;
  }
  const std::string& first_root_name = elab.roots.front().module_name;
  for (lang::ModuleDecl& mod : cu.modules) {
    if (mod.name == first_root_name) {
      lang::DefparamDecl decl;
      decl.loc = to_hoist.front().loc;
      decl.overrides = std::move(to_hoist);
      const SourceLoc loc = decl.loc;
      mod.items.push_back(lang::ModuleItem{.node = std::move(decl), .loc = loc});
      return true;
    }
  }
  return false;
}

}  // namespace svpp::frontend::detail
