/**
 * @file lower_class_constants.cpp
 * @brief Pre-lowering evaluation and folding of class `parameter`/`localparam` constant
 * expressions.
 */
#include <fmt/format.h>

#include <algorithm>
#include <charconv>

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
// order inside the specialization, walking `cls.base_name` (bounded) for
// inherited parameters/localparams, reusing the SDK evaluator for arithmetic.
void PopulateClassParams(const lang::ClassDecl& cls, std::span<const lang::ClassParamArg> args,
                         const lang::ElaboratedInstance& caller, const ClassMap& classes,
                         const std::string& pkg_prefix, lang::CanonicalInstanceBody& out_body,
                         uint32_t depth) {
  if (depth > 16u) {
    return;
  }
  auto own_body = std::make_shared<lang::CanonicalInstanceBody>();
  lang::ElaboratedInstance own_scope;
  own_scope.canonical_body = own_body;
  auto bind = [&](const lang::ParamDecl& decl, const lang::Expr* actual,
                  const lang::ElaboratedInstance& eval_scope) {
    if (decl.is_type_param)
      return;
    const auto* expr = actual ? actual : decl.default_value.get();
    if (!expr)
      return;
    const auto value = lang::EvalAggregateConstExpr(*expr, eval_scope);
    if (!value)
      return;
    if (auto scalar = lang::ToConstValue(*value)) {
      own_body->params.insert_or_assign(decl.name, std::move(*scalar));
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
    bind(param, actual, actual ? caller : own_scope);
  }
  if (!cls.base_name.empty()) {
    const std::string_view bname_sv(cls.base_name);
    auto bit = classes.end();
    std::string next_pfx = pkg_prefix;
    if (!pkg_prefix.empty() && bname_sv.find("::") == std::string_view::npos) {
      bit = classes.find(pkg_prefix + std::string(bname_sv));
    }
    if (bit == classes.end()) {
      bit = classes.find(std::string(bname_sv));
      const size_t sep = bname_sv.rfind("::");
      next_pfx = (sep != std::string_view::npos) ? std::string(bname_sv.substr(0u, sep + 2u))
                                                 : std::string{};
    }
    if (bit != classes.end() && bit->second.decl != nullptr && bit->second.decl != &cls) {
      const auto& bargs =
          !cls.base_param_args.empty()
              ? cls.base_param_args
              : (bit->second.alias ? bit->second.alias->class_param_args : cls.base_param_args);
      lang::CanonicalInstanceBody base_body;
      PopulateClassParams(*bit->second.decl, {bargs.data(), bargs.size()}, own_scope, classes,
                          next_pfx, base_body, depth + 1u);
      for (auto& [k, v] : base_body.params) {
        own_body->params.try_emplace(k, std::move(v));
      }
    }
  }
  for (const auto& param : cls.local_params) {
    bind(param, nullptr, own_scope);
  }
  out_body.params = std::move(own_body->params);
}

std::optional<lang::ConstValue> ClassValue(const lang::ClassDecl& cls,
                                           std::span<const lang::ClassParamArg> args,
                                           const std::string& name, const ClassMap& classes,
                                           const std::string& pkg_prefix) {
  auto body = std::make_shared<lang::CanonicalInstanceBody>();
  lang::ElaboratedInstance scope;
  scope.canonical_body = body;
  const lang::ElaboratedInstance caller;
  PopulateClassParams(cls, args, caller, classes, pkg_prefix, *body, 0u);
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
      !explicit_refs.contains({loc.file, loc.line, loc.column}) &&
      !AllClassParamsHaveDefaults(cls)) {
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
  const std::string pkg_prefix =
      (id.scope_chain.size() == 2) ? (id.scope_chain[0].name + "::") : std::string{};
  auto value = ClassValue(cls, {args.data(), args.size()}, id.name, classes, pkg_prefix);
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
        for (auto& dim : var->unpacked_dims) {
          SVPP_RETURN_IF_ERROR(Fold(dim.msb.get(), classes, explicit_refs));
          SVPP_RETURN_IF_ERROR(Fold(dim.lsb.get(), classes, explicit_refs));
        }
      } else if (auto* inst = std::get_if<lang::ModuleInstDecl>(&item.node)) {
        for (auto& po : inst->param_overrides)
          SVPP_RETURN_IF_ERROR(Fold(po.expr.get(), classes, explicit_refs));
        if (inst->array_range.has_value()) {
          SVPP_RETURN_IF_ERROR(Fold(inst->array_range->msb.get(), classes, explicit_refs));
          SVPP_RETURN_IF_ERROR(Fold(inst->array_range->lsb.get(), classes, explicit_refs));
        }
      }
    }
  }
  return OkStatus();
}

namespace {

constexpr uint32_t kMaxPatternBits = 65536u;

lang::ResolvedType FieldToRt(const lang::ResolvedStructField& sf) {
  lang::ResolvedType rt;
  rt.kind = sf.is_void ? lang::BaseTypeKind::kVoid
                       : (sf.sub_fields.empty() ? lang::BaseTypeKind::kLogic
                                                : lang::BaseTypeKind::kStructPacked);
  rt.width = std::max<uint32_t>(1u, sf.width);
  rt.msb = static_cast<int32_t>(rt.width - 1u);
  rt.is_signed = sf.is_signed;
  rt.is_packed = sf.is_packed;
  rt.four_state = sf.four_state;
  rt.is_union = sf.is_union;
  rt.packed_elem_width = sf.packed_elem_width;
  rt.packed_elem_signed_mask = sf.packed_elem_signed_mask;
  rt.packed_dims = sf.packed_dims;
  rt.struct_fields = sf.sub_fields;
  rt.unpacked_dims = sf.unpacked_dims;
  return rt;
}

void CopyVecBits(Logic4& dst, uint32_t dst_lsb, const Logic4& src, uint32_t count) noexcept {
  const uint32_t n = std::min(count, src.Width());
  for (uint32_t b = 0u; b < n && (dst_lsb + b) < dst.Width(); ++b)
    dst.SetBit(dst_lsb + b, src.Bit(b));
}

Logic4 CoerceFieldVal(const Logic4& val, uint32_t width, bool is_signed, bool four_state) {
  const uint32_t w = std::max<uint32_t>(1u, width);
  Logic4 out = val.Resize(w, val.IsSigned());
  if (out.IsSigned() != is_signed)
    out = out.Resize(w, is_signed);
  return four_state ? out : out.ToTwoState();
}

bool ParseTickFill(const lang::Expr& expr, Bit4& out_bit) noexcept {
  const auto* il = std::get_if<lang::IntLiteralExpr>(&expr.node);
  if (!il)
    return false;
  if (il->raw == "'0")
    return out_bit = Bit4::kZero, true;
  if (il->raw == "'1")
    return out_bit = Bit4::kOne, true;
  if (il->raw == "'x" || il->raw == "'X")
    return out_bit = Bit4::kX, true;
  if (il->raw == "'z" || il->raw == "'Z")
    return out_bit = Bit4::kZ, true;
  return false;
}

Logic4 FillBits(uint32_t width, bool is_signed, Bit4 bit) {
  const uint32_t w = std::max<uint32_t>(1u, width);
  if (bit == Bit4::kZero)
    return Logic4::Zero(w, is_signed);
  if (bit == Bit4::kX)
    return Logic4::AllX(w, is_signed);
  if (bit == Bit4::kZ)
    return Logic4::AllZ(w, is_signed);
  Logic4 out(w, is_signed);
  for (uint32_t i = 0u; i < w; ++i)
    out.SetBit(i, Bit4::kOne);
  return out;
}

lang::Expr SynthKeyIdent(std::string_view key, SourceLoc loc) {
  lang::IdentExpr id;
  std::vector<std::string> parts;
  for (size_t pos = 0u; pos <= key.size();) {
    const size_t sep = key.find("::", pos);
    if (sep == std::string_view::npos) {
      parts.emplace_back(key.substr(pos));
      break;
    }
    parts.emplace_back(key.substr(pos, sep - pos));
    pos = sep + 2u;
  }
  if (parts.size() <= 1u) {
    id.name = parts.empty() ? std::string(key) : std::move(parts[0]);
  } else {
    id.name = std::move(parts.back());
    parts.pop_back();
    if (parts.size() == 1u)
      id.package_scope = parts[0];
    for (std::string& seg : parts)
      id.scope_chain.push_back(lang::ScopeSegment{.name = std::move(seg)});
  }
  return lang::Expr{.node = std::move(id), .loc = loc};
}

}  // namespace

bool Lowerer::IsExplicitIntegralParamType(const lang::DataType& dt,
                                          std::optional<size_t> sidx) const {
  if (dt.kind == lang::BaseTypeKind::kByte || dt.kind == lang::BaseTypeKind::kBit ||
      dt.kind == lang::BaseTypeKind::kInt || dt.kind == lang::BaseTypeKind::kInteger ||
      dt.kind == lang::BaseTypeKind::kShortint || dt.kind == lang::BaseTypeKind::kLongint ||
      dt.kind == lang::BaseTypeKind::kTime || dt.kind == lang::BaseTypeKind::kEnum ||
      dt.kind == lang::BaseTypeKind::kStructPacked || dt.kind == lang::BaseTypeKind::kUnionPacked ||
      (dt.kind == lang::BaseTypeKind::kLogic && !dt.packed_dims.empty()))
    return true;
  if (dt.kind == lang::BaseTypeKind::kNamed) {
    const lang::ResolvedType rt = ResolveAstTypeQuick(dt, sidx);
    if (rt.kind == lang::BaseTypeKind::kString || rt.kind == lang::BaseTypeKind::kReal ||
        rt.kind == lang::BaseTypeKind::kEvent || rt.kind == lang::BaseTypeKind::kChandle ||
        rt.kind == lang::BaseTypeKind::kVoid || rt.kind == lang::BaseTypeKind::kVirtualInterface)
      return false;
    return (rt.kind != lang::BaseTypeKind::kNamed || !rt.struct_fields.empty() ||
            !rt.enum_members.empty()) &&
           rt.width > 0u;
  }
  return false;
}

std::optional<Result<Logic4>> Lowerer::EvalStaticAssignPattern(const lang::AssignPatternExpr& pat,
                                                               const lang::ResolvedType* type_hint,
                                                               size_t sidx,
                                                               const LocalFrameBuilder* fb) const {
  const std::optional<size_t> opt_sidx =
      (sidx < scopes_.size()) ? std::optional<size_t>{sidx} : std::nullopt;
  lang::ResolvedType rt;
  bool has_rt = false;
  if (pat.target_data_type != nullptr) {
    rt = ResolveDataTypeFull(*pat.target_data_type, opt_sidx);
    has_rt = true;
  } else if (!pat.scope_chain.empty() || !pat.target_type.empty()) {
    if (!pat.scope_chain.empty() && !pat.target_type.empty()) {
      if (const auto cid = ResolveScopedClassChain(pat.scope_chain, pat.package_scope, opt_sidx)) {
        ClassId w = *cid;
        for (uint32_t d = 0u; d < 32u && w.IsValid() && !has_rt; ++d) {
          if (w.Index() < class_param_envs_.size()) {
            const auto& pe = class_param_envs_[w.Index()];
            if (const auto it = pe.typedefs.find(pat.target_type); it != pe.typedefs.end())
              rt = it->second, has_rt = true;
            else if (const auto tit = pe.type_params.find(pat.target_type);
                     tit != pe.type_params.end())
              rt = tit->second, has_rt = true;
          }
          w = (w.Index() < design_.classes.size()) ? design_.classes[w.Index()].base_class
                                                   : ClassId::Invalid();
        }
      }
    }
    if (!has_rt && !pat.target_type.empty()) {
      lang::DataType dt;
      dt.kind = lang::BaseTypeKind::kNamed;
      dt.type_name = pat.target_type;
      dt.package_name = pat.package_scope;
      rt = ResolveDataTypeFull(dt, opt_sidx);
      has_rt = (rt.kind != lang::BaseTypeKind::kNamed || !rt.struct_fields.empty() ||
                !rt.enum_members.empty());
    }
  } else if (type_hint && type_hint->width > 0u && type_hint->kind != lang::BaseTypeKind::kString &&
             type_hint->kind != lang::BaseTypeKind::kReal &&
             type_hint->kind != lang::BaseTypeKind::kNamed) {
    rt = *type_hint;
    has_rt = true;
  }

  auto eval_for = [&](const lang::Expr& ex, uint32_t w, bool sg, bool fs,
                      const lang::ResolvedType* sub_rt) -> Result<Logic4> {
    Bit4 fill_b = Bit4::kZero;
    if (ParseTickFill(ex, fill_b)) {
      const Bit4 eff = (!fs && (fill_b == Bit4::kX || fill_b == Bit4::kZ)) ? Bit4::kZero : fill_b;
      return FillBits(w, sg, eff);
    }
    if (const auto* sp = std::get_if<lang::AssignPatternExpr>(&ex.node))
      if (auto sr = EvalStaticAssignPattern(*sp, sub_rt, sidx, fb))
        return sr->has_value() ? Result<Logic4>(CoerceFieldVal(**sr, w, sg, fs)) : std::move(*sr);
    if (const auto* sl = std::get_if<lang::StringLiteralExpr>(&ex.node))
      return PackStringLiteralToLogic4(sl->value, w, sg);
    if (auto lv = EvalStaticLogic(ex, sidx, fb); lv.has_value())
      return CoerceFieldVal(*lv, w, sg, fs);
    if (auto rv = EvalStaticReal(ex, sidx, fb); rv.has_value())
      if (auto rounded = SafeRoundDoubleToI64(*rv); rounded.has_value())
        return CoerceFieldVal(Logic4::FromI64(std::max<uint32_t>(1u, w), *rounded, sg), w, sg, fs);
    SVPP_ASSIGN_OR_RETURN(Logic4 v, EvalStaticLogic(ex, sidx, fb));
    return CoerceFieldVal(v, w, sg, fs);
  };

  auto flatten_pos = [&](size_t cap, std::vector<const lang::Expr*>& flat) -> bool {
    for (const lang::PatternItem& item : pat.items) {
      if (!item.value)
        continue;
      if (const auto* rep = std::get_if<lang::ReplicateExpr>(&item.value->node);
          item.is_replication && rep && rep->count) {
        const auto cnt = EvalStaticI64(*rep->count, sidx, fb);
        if (!cnt || *cnt < 0 || *cnt > 4096)
          return false;
        for (int64_t r = 0; r < *cnt; ++r)
          for (const lang::ExprPtr& re : rep->elements)
            if (re) {
              if (flat.size() >= cap)
                return false;
              flat.push_back(re.get());
            }
      } else {
        if (flat.size() >= cap)
          return false;
        flat.push_back(item.value.get());
      }
    }
    return true;
  };

  if (has_rt && !rt.struct_fields.empty() && rt.unpacked_dims.empty() &&
      rt.width <= kMaxPatternBits) {
    Logic4 out = Logic4::Zero(std::max<uint32_t>(1u, rt.width), rt.is_signed);
    const bool keyed = !pat.items.empty() && pat.items[0].key.has_value();
    if (keyed) {
      for (const lang::PatternItem& item : pat.items) {
        if (item.key && *item.key == "default" && item.value) {
          for (const lang::ResolvedStructField& sf : rt.struct_fields) {
            const lang::ResolvedType sft = FieldToRt(sf);
            SVPP_ASSIGN_OR_RETURN(
                Logic4 fv, eval_for(*item.value, sf.width, sf.is_signed, sf.four_state, &sft));
            CopyVecBits(out, sf.lsb_offset, fv, sf.width);
          }
        }
      }
      for (const lang::PatternItem& item : pat.items) {
        if (!item.key || *item.key == "default" || !item.value)
          continue;
        for (const lang::ResolvedStructField& sf : rt.struct_fields) {
          if (sf.name == *item.key) {
            const lang::ResolvedType sft = FieldToRt(sf);
            SVPP_ASSIGN_OR_RETURN(
                Logic4 fv, eval_for(*item.value, sf.width, sf.is_signed, sf.four_state, &sft));
            CopyVecBits(out, sf.lsb_offset, fv, sf.width);
            break;
          }
        }
      }
      return out;
    }
    std::vector<const lang::Expr*> flat;
    if (!flatten_pos(rt.struct_fields.size(), flat) || flat.size() != rt.struct_fields.size())
      return std::nullopt;
    for (size_t i = 0u; i < rt.struct_fields.size(); ++i) {
      const lang::ResolvedStructField& sf = rt.struct_fields[i];
      const lang::ResolvedType sft = FieldToRt(sf);
      SVPP_ASSIGN_OR_RETURN(Logic4 fv,
                            eval_for(*flat[i], sf.width, sf.is_signed, sf.four_state, &sft));
      CopyVecBits(out, sf.lsb_offset, fv, sf.width);
    }
    return out;
  }

  if (has_rt && rt.width > 0u && rt.width <= kMaxPatternBits) {
    const bool is_unpacked_arr = !rt.unpacked_dims.empty();
    uint32_t elem_w = (rt.packed_elem_width > 0u && (rt.width % rt.packed_elem_width) == 0u)
                          ? rt.packed_elem_width
                          : 1u;
    uint32_t num_elems = rt.width / elem_w;
    lang::ResolvedType elem_rt;
    const lang::ResolvedType* elem_rt_ptr = nullptr;
    if (is_unpacked_arr) {
      const lang::ResolvedUnpackedDim& ud0 = rt.unpacked_dims[0];
      if ((ud0.kind == lang::RangeDim::Kind::kRange || ud0.kind == lang::RangeDim::Kind::kSize) &&
          ud0.count > 0u && (rt.width % ud0.count) == 0u) {
        num_elems = ud0.count;
        elem_w = rt.width / num_elems;
        elem_rt = rt;
        elem_rt.unpacked_dims.erase(elem_rt.unpacked_dims.begin());
        elem_rt.width = elem_w;
        if (elem_rt.unpacked_dims.empty() && elem_rt.packed_dims.empty()) {
          elem_rt.packed_elem_width = 0u;
        }
        elem_rt_ptr = &elem_rt;
      }
    }
    Logic4 out = Logic4::Zero(rt.width, rt.is_signed);
    if (!pat.items.empty() && pat.items[0].key.has_value()) {
      for (const lang::PatternItem& item : pat.items) {
        if (item.key && *item.key == "default" && item.value) {
          SVPP_ASSIGN_OR_RETURN(
              Logic4 ev,
              eval_for(*item.value, elem_w, elem_rt_ptr ? elem_rt_ptr->is_signed : false,
                       rt.four_state, elem_rt_ptr));
          for (uint32_t i = 0u; i < num_elems; ++i)
            CopyVecBits(out, i * elem_w, ev, elem_w);
        }
      }
      const int32_t hi =
          is_unpacked_arr ? rt.unpacked_dims[0].left
                          : (!rt.packed_dims.empty() ? rt.packed_dims[0].first : rt.msb);
      const int32_t lo =
          is_unpacked_arr ? rt.unpacked_dims[0].right
                          : (!rt.packed_dims.empty() ? rt.packed_dims[0].second : rt.lsb);
      const bool desc = (hi >= lo);
      for (const lang::PatternItem& item : pat.items) {
        if (!item.key || *item.key == "default" || !item.value)
          continue;
        int64_t k = 0;
        const char* end = item.key->data() + item.key->size();
        const auto pr = std::from_chars(item.key->data(), end, k);
        bool ok_k = (pr.ec == std::errc{} && pr.ptr == end);
        if (!ok_k && item.key_expr)
          if (auto kv = EvalStaticI64(*item.key_expr, sidx, fb))
            k = *kv, ok_k = true;
        if (!ok_k)
          if (auto kv = EvalStaticI64(SynthKeyIdent(*item.key, item.value->loc), sidx, fb))
            k = *kv, ok_k = true;
        if (!ok_k)
          continue;
        const int64_t phys =
            is_unpacked_arr
                ? (desc ? (static_cast<int64_t>(hi) - k) : (k - static_cast<int64_t>(hi)))
                : (desc ? (k - static_cast<int64_t>(lo)) : (static_cast<int64_t>(lo) - k));
        if (phys >= 0 && static_cast<uint64_t>(phys) < num_elems) {
          SVPP_ASSIGN_OR_RETURN(
              Logic4 ev,
              eval_for(*item.value, elem_w, elem_rt_ptr ? elem_rt_ptr->is_signed : false,
                       rt.four_state, elem_rt_ptr));
          CopyVecBits(out, static_cast<uint32_t>(phys) * elem_w, ev, elem_w);
        }
      }
      return out;
    }
    std::vector<const lang::Expr*> flat;
    if (flatten_pos(num_elems, flat) && flat.size() == num_elems && num_elems > 0u) {
      for (uint32_t i = 0u; i < num_elems; ++i) {
        SVPP_ASSIGN_OR_RETURN(
            Logic4 ev,
            eval_for(*flat[i], elem_w, elem_rt_ptr ? elem_rt_ptr->is_signed : false, rt.four_state,
                     elem_rt_ptr));
        const uint32_t dst_lsb = is_unpacked_arr ? (i * elem_w) : ((num_elems - 1u - i) * elem_w);
        CopyVecBits(out, dst_lsb, ev, elem_w);
      }
      return out;
    }
  }

  if (!has_rt && !pat.items.empty() && !pat.items[0].key.has_value()) {
    std::vector<const lang::Expr*> flat;
    if (!flatten_pos(4096u, flat))
      return std::nullopt;
    std::vector<Logic4> parts;
    uint64_t total_w = 0u;
    for (const lang::Expr* ex : flat) {
      SVPP_ASSIGN_OR_RETURN(Logic4 v, EvalStaticLogic(*ex, sidx, fb));
      total_w += v.Width();
      if (total_w > kMaxPatternBits)
        return std::nullopt;
      parts.push_back(std::move(v));
    }
    if (total_w == 0u)
      return std::nullopt;
    Logic4 out = Logic4::Zero(static_cast<uint32_t>(total_w), false);
    uint32_t cursor = static_cast<uint32_t>(total_w);
    for (const Logic4& p : parts)
      cursor -= p.Width(), CopyVecBits(out, cursor, p, p.Width());
    return out;
  }
  return std::nullopt;
}

std::optional<Result<Logic4>> Lowerer::EvalStaticConcatOrRep(const lang::Expr& e, size_t sidx,
                                                             const LocalFrameBuilder* fb) const {
  auto eval_elems = [&](auto&& self, const std::vector<lang::ExprPtr>& exprs,
                        std::vector<Logic4>& parts, uint64_t& total_w) -> Status {
    for (const lang::ExprPtr& el : exprs) {
      if (!el)
        continue;
      if (const auto* rep = std::get_if<lang::ReplicateExpr>(&el->node); rep && rep->count) {
        SVPP_ASSIGN_OR_RETURN(const int64_t cnt, EvalStaticI64(*rep->count, sidx, fb));
        if (cnt < 0 || cnt > 65536)
          return std::unexpected(
              Error::Make(ErrorCode::kElaboration, "invalid replication count", el->loc));
        if (cnt == 0)
          continue;
        std::vector<Logic4> unit;
        uint64_t unit_w = 0u;
        SVPP_RETURN_IF_ERROR(self(self, rep->elements, unit, unit_w));
        if (unit_w > 0u && (static_cast<uint64_t>(cnt) > kMaxPatternBits / unit_w ||
                            total_w + static_cast<uint64_t>(cnt) * unit_w > kMaxPatternBits))
          return std::unexpected(
              Error::Make(ErrorCode::kElaboration, "constant replication too wide", el->loc));
        for (int64_t r = 0; r < cnt; ++r)
          for (const Logic4& u : unit)
            parts.push_back(u);
        total_w += static_cast<uint64_t>(cnt) * unit_w;
        continue;
      }
      if (const auto* sl = std::get_if<lang::StringLiteralExpr>(&el->node)) {
        const uint32_t sw = std::max<uint32_t>(8u, static_cast<uint32_t>(sl->value.size() * 8u));
        if (total_w + sw > kMaxPatternBits)
          return std::unexpected(
              Error::Make(ErrorCode::kElaboration, "constant concat too wide", el->loc));
        parts.push_back(PackStringLiteralToLogic4(sl->value, sw, false));
        total_w += sw;
        continue;
      }
      if (auto lv = EvalStaticLogic(*el, sidx, fb)) {
        if (total_w + lv->Width() > kMaxPatternBits)
          return std::unexpected(
              Error::Make(ErrorCode::kElaboration, "constant concat too wide", el->loc));
        total_w += lv->Width();
        parts.push_back(std::move(*lv));
        continue;
      }
      if (auto sv = EvalStaticString(*el, sidx, fb)) {
        const uint32_t sw = std::max<uint32_t>(8u, static_cast<uint32_t>(sv->size() * 8u));
        if (total_w + sw > kMaxPatternBits)
          return std::unexpected(
              Error::Make(ErrorCode::kElaboration, "constant concat too wide", el->loc));
        parts.push_back(PackStringLiteralToLogic4(*sv, sw, false));
        total_w += sw;
        continue;
      }
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration, "non-constant concat element", el->loc));
    }
    return OkStatus();
  };
  auto pack = [&](const std::vector<Logic4>& parts, uint64_t total_w) -> Result<Logic4> {
    if (total_w == 0u || total_w > kMaxPatternBits)
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration, "invalid constant concat width", e.loc));
    Logic4 out = Logic4::Zero(static_cast<uint32_t>(total_w), false);
    uint32_t cursor = static_cast<uint32_t>(total_w);
    for (const Logic4& p : parts)
      cursor -= p.Width(), CopyVecBits(out, cursor, p, p.Width());
    return out;
  };
  if (const auto* cat = std::get_if<lang::ConcatExpr>(&e.node)) {
    std::vector<Logic4> parts;
    uint64_t total_w = 0u;
    if (const Status st = eval_elems(eval_elems, cat->elements, parts, total_w); !st)
      return Result<Logic4>(std::unexpected(st.error()));
    return pack(parts, total_w);
  }
  if (const auto* rep = std::get_if<lang::ReplicateExpr>(&e.node); rep && rep->count) {
    auto cnt_res = EvalStaticI64(*rep->count, sidx, fb);
    if (!cnt_res)
      return Result<Logic4>(std::unexpected(std::move(cnt_res).error()));
    const int64_t cnt = *cnt_res;
    if (cnt <= 0 || cnt > 65536)
      return Result<Logic4>(std::unexpected(
          Error::Make(ErrorCode::kElaboration, "invalid constant replication count", e.loc)));
    std::vector<Logic4> unit;
    uint64_t unit_w = 0u;
    if (const Status st = eval_elems(eval_elems, rep->elements, unit, unit_w); !st)
      return Result<Logic4>(std::unexpected(st.error()));
    if (unit_w == 0u || static_cast<uint64_t>(cnt) > kMaxPatternBits / unit_w)
      return Result<Logic4>(std::unexpected(
          Error::Make(ErrorCode::kElaboration, "constant replication too wide", e.loc)));
    std::vector<Logic4> parts;
    parts.reserve(unit.size() * static_cast<size_t>(cnt));
    for (int64_t r = 0; r < cnt; ++r)
      for (const Logic4& u : unit)
        parts.push_back(u);
    return pack(parts, static_cast<uint64_t>(cnt) * unit_w);
  }
  return std::nullopt;
}

}  // namespace svpp::frontend::detail
