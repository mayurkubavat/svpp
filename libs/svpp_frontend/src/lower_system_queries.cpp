/**
 * @file lower_system_queries.cpp
 * @brief IEEE 1800-2023 §20.6–§20.9 bit/vector/math system query lowering (`$clog2`, `$countones`,
 * `$onehot`, etc.).
 */
#include <fmt/format.h>

#include <algorithm>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {
namespace {

std::string FormatType(const lang::ResolvedType& t) {
  using K = lang::BaseTypeKind;
  if (!t.type_name.empty())
    return t.type_name;
  std::string name;
  bool signed_default = false;
  switch (t.kind) {
    case K::kLogic:
      name = "logic";
      break;
    case K::kBit:
      name = "bit";
      break;
    case K::kInt:
      name = "int";
      signed_default = true;
      break;
    case K::kInteger:
      name = "integer";
      signed_default = true;
      break;
    case K::kByte:
      name = "byte";
      signed_default = true;
      break;
    case K::kShortint:
      name = "shortint";
      signed_default = true;
      break;
    case K::kLongint:
      name = "longint";
      signed_default = true;
      break;
    case K::kTime:
      name = "time";
      break;
    case K::kReal:
      return t.is_shortreal ? "shortreal" : "real";
    case K::kString:
      return "string";
    case K::kChandle:
      return "chandle";
    case K::kEvent:
      return "event";
    case K::kStructPacked:
      return "struct packed";
    case K::kUnionPacked:
      return "union packed";
    case K::kUnionTagged:
      return "union tagged";
    case K::kEnum:
      return "enum";
    default:
      return "void";
  }
  if (signed_default != t.is_signed)
    name += t.is_signed ? " signed" : " unsigned";
  if (t.kind == K::kLogic || t.kind == K::kBit) {
    if (!t.packed_dims.empty()) {
      for (const auto& [hi, lo] : t.packed_dims)
        name += fmt::format(" [{}:{}]", hi, lo);
    } else if (t.width > 1)
      name += fmt::format(" [{}:{}]", t.msb, t.lsb);
  }
  return name;
}

std::optional<std::string> RootPath(const lang::Expr& arg) {
  if (const auto* id = std::get_if<lang::IdentExpr>(&arg.node); id && id->name == "$root")
    return "";
  if (const auto* m = std::get_if<lang::MemberExpr>(&arg.node)) {
    if (auto path = RootPath(*m->base))
      return path->empty() ? m->member : *path + "." + m->member;
  }
  return std::nullopt;
}

}  // namespace

std::optional<Result<ir::IrExprPtr>> Lowerer::TryLowerSystemQuery(const lang::CallExpr& call,
                                                                  std::optional<size_t> sidx,
                                                                  LocalFrameBuilder* fb,
                                                                  const std::string& pkg_ctx,
                                                                  SourceLoc loc) {
  const auto* cid = std::get_if<lang::IdentExpr>(&call.callee->node);
  if (!cid || cid->name.empty() || cid->name.front() != '$')
    return std::nullopt;
  const auto& name = cid->name;
  using K = ir::SysFuncKind;
  ir::SysFuncIrExpr sf;
  size_t count = 1;
  if (name == "$sscanf") {
    sf.kind = K::kSscanf;
    count = 2;
  } else if (name == "$fseek") {
    sf.kind = K::kFseek;
    count = 3;
  } else if (name == "$ftell")
    sf.kind = K::kFtell;
  else if (name == "$rewind")
    sf.kind = K::kRewind;
  else if (name == "$fgetc")
    sf.kind = K::kFgetc;
  else if (name == "$ungetc") {
    sf.kind = K::kUngetc;
    count = 2;
  } else if (name == "$coverage_control") {
    sf.kind = K::kCoverageControl;
    count = 4;
  } else if (name == "$coverage_get") {
    sf.kind = K::kCoverageGet;
    count = 3;
  } else if (name == "$coverage_get_max") {
    sf.kind = K::kCoverageGetMax;
    count = 3;
  } else if (name == "$coverage_merge") {
    sf.kind = K::kCoverageMerge;
    count = 2;
  } else if (name == "$coverage_save") {
    sf.kind = K::kCoverageSave;
    count = 2;
  } else if (name != "$typename" && name != "$isunbounded")
    return std::nullopt;
  if (call.args.size() < count || (sf.kind != K::kSscanf && call.args.size() != count) ||
      std::ranges::any_of(call.args, [](const auto& e) { return !e; })) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, fmt::format("invalid arguments to {}", name), loc));
  }
  const auto& arg = *call.args[0];
  const auto* id = std::get_if<lang::IdentExpr>(&arg.node);
  const auto type = [&]() -> const lang::ResolvedType* {
    if (!id)
      return nullptr;
    if (fb) {
      if (auto it = fb->type_by_name.find(id->name); it != fb->type_by_name.end())
        return &it->second;
      if (auto it = fb->static_types.find(id->name); it != fb->static_types.end())
        return &it->second;
    }
    if (current_class_.IsValid() && current_class_.Index() < class_param_envs_.size()) {
      const auto& types = class_param_envs_[current_class_.Index()].type_params;
      if (auto it = types.find(id->name); it != types.end())
        return &it->second;
    }
    if (auto it = block_typedefs_.find(id->name); it != block_typedefs_.end())
      return &it->second;
    if (sidx) {
      const auto& scope = scopes_[*sidx];
      if (auto it = scope.signal_types.find(id->name); it != scope.signal_types.end())
        return &it->second;
      if (scope.elab != nullptr) {
        if (const auto* pt = scope.elab->FindParamType(id->name))
          return pt;
        if (const auto* td = scope.elab->FindTypedef(id->name))
          return td;
      }
    }
    return nullptr;
  };
  if (name == "$isunbounded") {
    const auto* param = id && sidx &&
                                !(fb && (fb->slot_by_name.contains(id->name) ||
                                         fb->static_signals.contains(id->name)))
                            ? LookupScopeParam(*sidx, id->name)
                            : nullptr;
    bool unbounded = std::holds_alternative<lang::DollarExpr>(arg.node) ||
                     (param && std::holds_alternative<lang::UnboundedConst>(*param));
    if (!unbounded && !param) {
      auto value = LowerExpr(arg, sidx, fb, nullptr, pkg_ctx);
      if (!value)
        return std::unexpected(value.error());
    }
    return std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::ConstExpr{.value = Logic4::FromU64(1, unbounded, false)}, .loc = loc});
  }
  if (name == "$typename") {
    std::string result;
    if (const auto* ta = std::get_if<lang::TypeArgExpr>(&arg.node); ta && ta->type)
      result = FormatType(ResolveDataTypeFull(*ta->type, sidx));
    else if (const auto* rt = type())
      result = FormatType(*rt);
    else {
      auto value = LowerExpr(arg, sidx, fb, nullptr, pkg_ctx);
      if (!value)
        return std::unexpected(value.error());
      result = std::holds_alternative<lang::RealLiteralExpr>(arg.node)     ? "real"
               : std::holds_alternative<lang::StringLiteralExpr>(arg.node) ? "string"
                                                                           : "int";
    }
    return std::make_unique<ir::IrExpr>(
        ir::IrExpr{.node = ir::StringConstExpr{.value = std::move(result)}, .loc = loc});
  }
  const bool scope_query =
      sf.kind == K::kCoverageControl || sf.kind == K::kCoverageGet || sf.kind == K::kCoverageGetMax;
  for (size_t i = 0; i < call.args.size(); ++i) {
    const auto& a = *call.args[i];
    if (scope_query && i + 1 == count) {
      auto path = RootPath(a);
      if (path && !path->empty() &&
          std::ranges::find(design_.scopes, *path, &ir::SimScope::full_path) ==
              design_.scopes.end()) {
        return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                           fmt::format("unknown coverage scope '$root.{}'", *path),
                                           a.loc));
      }
      if (!path) {
        if (auto target = ResolveHierarchicalScopeTarget(a, sidx, fb))
          path = design_.scopes[scopes_[*target].scope_id.Index()].full_path;
      }
      if (path) {
        sf.args.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::StringConstExpr{.value = path->empty() ? "$root" : *path}, .loc = a.loc}));
        continue;
      }
    }
    if (sf.kind == K::kSscanf && i >= 2) {
      auto lv = LowerLvalue(a, sidx, fb);
      if (!lv)
        return std::unexpected(lv.error());
      sf.arg_lvals.emplace_back(std::move(*lv));
      continue;
    }
    auto value = LowerExpr(a, sidx, fb, nullptr, pkg_ctx);
    if (!value)
      return std::unexpected(value.error());
    sf.args.push_back(std::move(*value));
  }
  return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(sf), .loc = loc});
}
}  // namespace svpp::frontend::detail
