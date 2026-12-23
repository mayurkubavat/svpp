/**
 * @file lower_class_constants.cpp
 * @brief Pre-lowering evaluation and folding of class `parameter`/`localparam` constant
 * expressions.
 */
#include <fmt/format.h>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {
namespace {

struct ClassRef {
  const lang::ClassDecl* decl;
  const lang::DataType* alias = nullptr;
};
using ClassMap = std::unordered_map<std::string, ClassRef>;
using Locations = std::set<std::array<uint32_t, 3>>;

// The SDK's scalar evaluator resolves package and lexical constants, but has
// no class environment. Bind actuals in the caller and defaults in declaration
// order inside the specialization, reusing the SDK evaluator for arithmetic.
std::optional<lang::ConstValue> ClassValue(const lang::ClassDecl& cls,
                                           std::span<const lang::ClassParamArg> args,
                                           const std::string& name) {
  auto body = std::make_shared<lang::CanonicalInstanceBody>();
  lang::ElaboratedInstance scope;
  scope.canonical_body = body;
  const lang::ElaboratedInstance caller;
  auto bind = [&](const lang::ParamDecl& decl, const lang::Expr* actual) {
    if (decl.is_type_param)
      return;
    const auto* expr = actual ? actual : decl.default_value.get();
    if (!expr)
      return;
    const auto value = lang::EvalAggregateConstExpr(*expr, actual ? caller : scope);
    if (!value)
      return;
    if (auto scalar = lang::ToConstValue(*value)) {
      body->params.insert_or_assign(decl.name, std::move(*scalar));
    }
  };
  for (size_t i = 0; i < cls.params.size(); ++i) {
    const auto& param = cls.params[i];
    const lang::Expr* actual = nullptr;
    for (size_t j = 0; j < args.size(); ++j) {
      const auto& arg = args[j];
      if (arg.param_name.empty() ? i == j : arg.param_name == param.name) {
        actual = arg.expr_val.get();
        break;
      }
    }
    bind(param, actual);
  }
  for (const auto& param : cls.local_params)
    bind(param, nullptr);
  if (const auto* val = scope.FindParam(name); val != nullptr)
    return *val;
  return std::nullopt;
}

Status ResolveReference(lang::Expr& expr, const ClassMap& classes, const Locations& explicit_refs) {
  auto& id = std::get<lang::IdentExpr>(expr.node);
  if (id.scope_chain.empty() || id.scope_chain.size() > 2)
    return OkStatus();
  auto& ref = id.scope_chain.back();
  const std::string key =
      id.scope_chain.size() == 2 ? id.scope_chain[0].name + "::" + ref.name : ref.name;
  const auto it = classes.find(key);
  if (it == classes.end())
    return OkStatus();
  const auto& cls = *it->second.decl;
  const auto* alias = it->second.alias;
  const auto loc = expr.loc;
  if (!alias && !cls.params.empty() && ref.param_args.empty() &&
      !explicit_refs.contains({loc.file, loc.line, loc.column})) {
    return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                       fmt::format("parameterized class '{}' requires explicit "
                                                   "specialization before '::' (IEEE 1800 §8.25.1)",
                                                   key),
                                       loc));
  }
  const auto& args = alias ? alias->class_param_args : ref.param_args;
  std::unordered_set<std::string> supplied;
  std::optional<size_t> direct;
  for (size_t i = 0; i < args.size(); ++i) {
    const auto& arg = args[i];
    size_t pos = i;
    if (!arg.param_name.empty()) {
      pos = 0;
      while (pos < cls.params.size() && cls.params[pos].name != arg.param_name)
        ++pos;
    }
    if (pos >= cls.params.size() || !supplied.insert(cls.params[pos].name).second) {
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration,
          fmt::format("invalid or repeated parameter assignment in class '{}'", key), loc));
    }
    if (cls.params[pos].name == id.name && !cls.params[pos].is_type_param && arg.expr_val)
      direct = i;
  }
  // Keep the caller's expression intact for a direct override. In particular,
  // C#(WIDTH)::N must still track each instance's value of WIDTH.
  if (!alias && direct) {
    auto actual = std::move(ref.param_args[*direct].expr_val);
    expr.node = std::move(actual->node);
    return OkStatus();
  }
  auto value = ClassValue(cls, {args.data(), args.size()}, id.name);
  if (!value) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration,
                    fmt::format("cannot resolve class constant '{}::{}'", key, id.name), loc));
  }
  if (const auto* lv = std::get_if<Logic4>(&*value)) {
    auto raw = lv->FormatCompactSv();
    if (lv->IsSigned())
      raw.insert(raw.find('\'') + 1, "s");
    expr.node = lang::IntLiteralExpr{.raw = std::move(raw)};
  } else if (const auto* str = std::get_if<std::string>(&*value)) {
    expr.node = lang::StringLiteralExpr{.value = *str};
  } else if (const auto* real = std::get_if<double>(&*value)) {
    expr.node = lang::RealLiteralExpr{.value = *real};
  }
  return OkStatus();
}

Status Fold(lang::Expr* expr, const ClassMap& classes, const Locations& explicit_refs) {
  if (!expr)
    return OkStatus();
  const auto child = [&](const auto& ptr) { return Fold(ptr.get(), classes, explicit_refs); };
  if (std::holds_alternative<lang::IdentExpr>(expr->node)) {
    return ResolveReference(*expr, classes, explicit_refs);
  }
  if (auto* binary = std::get_if<lang::BinaryExpr>(&expr->node)) {
    SVPP_RETURN_IF_ERROR(child(binary->lhs));
    return child(binary->rhs);
  }
  if (auto* unary = std::get_if<lang::UnaryExpr>(&expr->node))
    return child(unary->operand);
  if (auto* cast = std::get_if<lang::CastExpr>(&expr->node))
    return child(cast->operand);
  if (auto* cond = std::get_if<lang::TernaryExpr>(&expr->node)) {
    SVPP_RETURN_IF_ERROR(child(cond->cond));
    SVPP_RETURN_IF_ERROR(child(cond->then_expr));
    return child(cond->else_expr);
  }
  if (auto* call = std::get_if<lang::CallExpr>(&expr->node)) {
    for (auto& arg : call->args)
      SVPP_RETURN_IF_ERROR(child(arg));
  }
  if (auto* cat = std::get_if<lang::ConcatExpr>(&expr->node)) {
    for (auto& el : cat->elements)
      SVPP_RETURN_IF_ERROR(child(el));
  }
  return OkStatus();
}

void CollectClasses(ClassMap& classes, const std::vector<lang::ModuleItem>& items,
                    const std::string& prefix = {}) {
  for (const auto& item : items) {
    if (const auto* cls = std::get_if<lang::ClassDecl>(&item.node)) {
      classes.insert_or_assign(prefix + cls->name, ClassRef{.decl = cls});
    }
  }
}

}  // namespace

Status ResolveClassConstants(lang::CompilationUnit& unit, std::span<const lang::Token> tokens) {
  ClassMap visible;
  CollectClasses(visible, unit.unit_items);
  for (const auto& pkg : unit.packages)
    CollectClasses(visible, pkg.items, pkg.name + "::");
  // Preserve the distinction between C::P and C#()::P lost in the SDK AST.
  Locations explicit_refs;
  using K = lang::TokenKind;
  for (size_t i = 0; i + 1 < tokens.size(); ++i) {
    if (!tokens[i].Is(K::kIdent))
      continue;
    if (tokens[i + 1].Is(K::kHash) || (i + 3 < tokens.size() && tokens[i + 1].Is(K::kDoubleColon) &&
                                       tokens[i + 3].Is(K::kHash))) {
      const auto loc = tokens[i].loc;
      explicit_refs.insert({loc.file, loc.line, loc.column});
    }
  }
  for (auto& mod : unit.modules) {
    ClassMap classes = visible;
    CollectClasses(classes, mod.items);
    if (classes.empty())
      continue;
    for (const auto& item : mod.items) {
      if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node)) {
        for (const auto& pkg : unit.packages) {
          if (pkg.name != imp->package_name)
            continue;
          for (const auto& entry : pkg.items) {
            const auto* cls = std::get_if<lang::ClassDecl>(&entry.node);
            if (cls && (imp->symbol_name == "*" || imp->symbol_name == cls->name))
              classes.try_emplace(cls->name, ClassRef{.decl = cls});
          }
        }
      }
    }
    for (const auto& item : mod.items) {
      const auto* td = std::get_if<lang::TypedefDecl>(&item.node);
      if (!td || td->type.kind != lang::BaseTypeKind::kNamed)
        continue;
      const auto target = classes.find(td->type.type_name);
      if (target != classes.end())
        classes.try_emplace(td->name, ClassRef{.decl = target->second.decl, .alias = &td->type});
    }
    const auto dimensions = [&](lang::DataType& type) -> Status {
      for (auto& dim : type.packed_dims) {
        SVPP_RETURN_IF_ERROR(Fold(dim.msb.get(), classes, explicit_refs));
        SVPP_RETURN_IF_ERROR(Fold(dim.lsb.get(), classes, explicit_refs));
      }
      return OkStatus();
    };
    for (auto& param : mod.params)
      SVPP_RETURN_IF_ERROR(Fold(param.default_value.get(), classes, explicit_refs));
    for (auto& port : mod.ports)
      SVPP_RETURN_IF_ERROR(dimensions(port.type));
    for (auto& item : mod.items) {
      if (auto* param = std::get_if<lang::ParamDecl>(&item.node)) {
        SVPP_RETURN_IF_ERROR(Fold(param->default_value.get(), classes, explicit_refs));
      } else if (auto* var = std::get_if<lang::VarDecl>(&item.node)) {
        SVPP_RETURN_IF_ERROR(dimensions(var->type));
      }
    }
  }
  return OkStatus();
}

}  // namespace svpp::frontend::detail
