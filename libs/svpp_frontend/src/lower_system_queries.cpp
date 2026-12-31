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
      if (const auto* st = LookupScopeSignalType(*sidx, id->name))
        return st;
      const auto& scope = scopes_[*sidx];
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

namespace {

ClassId InferExprClassId(const ir::SimDesign& d, const ir::IrExprPtr& ep,
                         const LocalFrameBuilder* fb, ClassId current_class) {
  if (!ep) {
    return ClassId::Invalid();
  }
  return std::visit(
      [&](const auto& n) -> ClassId {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, ir::ThisIrExpr>) {
          return current_class;
        } else if constexpr (std::is_same_v<T, ir::SignalReadExpr>) {
          return (n.signal.IsValid() && n.signal.Index() < d.signals.size())
                     ? d.signals[n.signal.Index()].class_id
                     : ClassId::Invalid();
        } else if constexpr (std::is_same_v<T, ir::LocalReadExpr>) {
          return (fb && fb->slots && n.slot < fb->slots->size()) ? (*fb->slots)[n.slot].class_id
                                                                 : ClassId::Invalid();
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::HvlNewIrExpr>>) {
          return n ? n->class_id : ClassId::Invalid();
        } else if constexpr (std::is_same_v<T, ir::ObjFieldReadIrExpr>) {
          const ClassId base_cid = InferExprClassId(d, n.obj_expr, fb, current_class);
          if (!base_cid.IsValid() || base_cid.Index() >= d.classes.size()) {
            return ClassId::Invalid();
          }
          const auto& cls = d.classes[base_cid.Index()];
          if (const auto fit = cls.field_index.find(n.field_name); fit != cls.field_index.end()) {
            return cls.fields[fit->second].class_id;
          }
          if (const auto sfit = cls.static_fields.find(n.field_name);
              sfit != cls.static_fields.end() && sfit->second.IsValid() &&
              sfit->second.Index() < d.signals.size()) {
            return d.signals[sfit->second.Index()].class_id;
          }
          return ClassId::Invalid();
        } else if constexpr (std::is_same_v<T, ir::HvlIndexReadIrExpr>) {
          if (n.handle_sig.IsValid() && n.handle_sig.Index() < d.signals.size()) {
            return d.signals[n.handle_sig.Index()].class_id;
          }
          if (n.local_slot.has_value() && fb && fb->slots && *n.local_slot < fb->slots->size()) {
            return (*fb->slots)[*n.local_slot].class_id;
          }
          if (n.handle_expr) {
            if (const auto* ofr = std::get_if<ir::ObjFieldReadIrExpr>(&n.handle_expr->node)) {
              const ClassId bc = InferExprClassId(d, ofr->obj_expr, fb, current_class);
              if (bc.IsValid() && bc.Index() < d.classes.size()) {
                const auto& cls = d.classes[bc.Index()];
                if (const auto fit = cls.field_index.find(ofr->field_name);
                    fit != cls.field_index.end()) {
                  return cls.fields[fit->second].class_id;
                }
              }
            }
          }
          return ClassId::Invalid();
        } else {
          return ClassId::Invalid();
        }
      },
      ep->node);
}

}  // namespace

IrTypeSummary InferIrType(const ir::SimDesign& d, const ir::IrExpr& e,
                          const LocalFrameBuilder* fb, ClassId current_class) {
  auto rec = [&](const ir::IrExprPtr& p) {
    return p ? InferIrType(d, *p, fb, current_class) : IrTypeSummary{};
  };
  return std::visit(
      [&](const auto& n) -> IrTypeSummary {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, ir::StringConstExpr>) {
          return {64u, false, true, false, false};
        } else if constexpr (std::is_same_v<T, ir::ConstExpr>) {
          if (n.is_real) {
            return {64u, false, false, true, false};
          }
          return {n.is_unsized_fill ? 1u : n.value.Width(),
                  !n.is_unsized_fill && n.value.IsSigned(), false, false, std::nullopt};
        } else if constexpr (std::is_same_v<T, ir::SignalReadExpr>) {
          if (!n.signal.IsValid() || n.signal.Index() >= d.signals.size()) {
            return {};
          }
          const auto& s = d.signals[n.signal.Index()];
          return {s.width, s.is_signed, s.hvl_kind == ir::HvlKind::kString, s.is_real,
                  s.four_state};
        } else if constexpr (std::is_same_v<T, ir::LocalReadExpr>) {
          if (fb && fb->slots && n.slot < fb->slots->size()) {
            const auto& m = (*fb->slots)[n.slot];
            return {m.width, m.is_signed, m.hvl_kind == ir::HvlKind::kString, m.is_real,
                    m.four_state};
          }
          return {n.width, n.is_signed, false, false, n.four_state};
        } else if constexpr (std::is_same_v<T, ir::ArrayReadExpr>) {
          if (!n.array.IsValid() || n.array.Index() >= d.arrays.size()) {
            return {};
          }
          const auto& a = d.arrays[n.array.Index()];
          return {a.elem_width, a.elem_signed, a.hvl_elem_kind == ir::HvlKind::kString,
                  a.elem_is_real, a.elem_four_state};
        } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
          return {n.width, n.result_signed, n.is_string, n.is_real, n.four_state};
        } else if constexpr (std::is_same_v<T, ir::ObjFieldReadIrExpr>) {
          if (n.obj_expr) {
            if (const auto* sh = std::get_if<ir::ScopeHandleIrExpr>(&n.obj_expr->node);
                sh != nullptr && sh->interface_scope.IsValid() &&
                sh->interface_scope.Index() < d.scopes.size()) {
              for (const SignalId sid : d.scopes[sh->interface_scope.Index()].signals) {
                if (sid.IsValid() && sid.Index() < d.signals.size() &&
                    d.signals[sid.Index()].name == n.field_name) {
                  const auto& s = d.signals[sid.Index()];
                  return {s.width, s.is_signed, s.hvl_kind == ir::HvlKind::kString, s.is_real,
                          s.four_state};
                }
              }
            }
          }
          const ClassId cid = InferExprClassId(d, n.obj_expr, fb, current_class);
          if (cid.IsValid() && cid.Index() < d.classes.size()) {
            const auto& cls = d.classes[cid.Index()];
            if (const auto fit = cls.field_index.find(n.field_name);
                fit != cls.field_index.end()) {
              const auto& f = cls.fields[fit->second];
              return {f.width, f.is_signed, f.hvl_kind == ir::HvlKind::kString, f.is_real,
                      f.four_state};
            }
            if (const auto sfit = cls.static_fields.find(n.field_name);
                sfit != cls.static_fields.end() && sfit->second.IsValid() &&
                sfit->second.Index() < d.signals.size()) {
              const auto& s = d.signals[sfit->second.Index()];
              return {s.width, s.is_signed, s.hvl_kind == ir::HvlKind::kString, s.is_real,
                      s.four_state};
            }
          }
          return {};
        } else if constexpr (std::is_same_v<T, ir::HvlIndexReadIrExpr>) {
          if (n.kind == ir::HvlKind::kString) {
            return {8u, false, false, false, false};
          }
          if (n.handle_sig.IsValid() && n.handle_sig.Index() < d.signals.size()) {
            const auto& s = d.signals[n.handle_sig.Index()];
            return {s.hvl_elem_width, s.hvl_elem_signed,
                    s.hvl_elem_is_string || n.elem_kind == ir::HvlKind::kString,
                    n.elem_is_real || s.hvl_elem_is_real, s.hvl_elem_four_state};
          }
          if (n.local_slot.has_value() && fb && fb->slots && *n.local_slot < fb->slots->size()) {
            const auto& m = (*fb->slots)[*n.local_slot];
            return {m.hvl_elem_width, m.hvl_elem_signed,
                    m.hvl_elem_is_string || n.elem_kind == ir::HvlKind::kString,
                    n.elem_is_real || m.hvl_elem_is_real, m.hvl_elem_four_state};
          }
          if (n.handle_expr) {
            if (const auto* ofr = std::get_if<ir::ObjFieldReadIrExpr>(&n.handle_expr->node)) {
              const ClassId cid = InferExprClassId(d, ofr->obj_expr, fb, current_class);
              if (cid.IsValid() && cid.Index() < d.classes.size()) {
                const auto& cls = d.classes[cid.Index()];
                if (const auto fit = cls.field_index.find(ofr->field_name);
                    fit != cls.field_index.end()) {
                  const auto& f = cls.fields[fit->second];
                  return {f.elem_width, f.elem_signed,
                          f.hvl_elem_is_string || n.elem_kind == ir::HvlKind::kString,
                          n.elem_is_real || f.hvl_elem_is_real, f.four_state};
                }
              }
            }
            if (const auto* sr = std::get_if<ir::SignalReadExpr>(&n.handle_expr->node);
                sr != nullptr && sr->signal.IsValid() && sr->signal.Index() < d.signals.size()) {
              const auto& s = d.signals[sr->signal.Index()];
              return {s.hvl_elem_width, s.hvl_elem_signed,
                      s.hvl_elem_is_string || n.elem_kind == ir::HvlKind::kString,
                      n.elem_is_real || s.hvl_elem_is_real, s.hvl_elem_four_state};
            }
            if (const auto* lr = std::get_if<ir::LocalReadExpr>(&n.handle_expr->node);
                lr != nullptr && fb && fb->slots && lr->slot < fb->slots->size()) {
              const auto& m = (*fb->slots)[lr->slot];
              return {m.hvl_elem_width, m.hvl_elem_signed,
                      m.hvl_elem_is_string || n.elem_kind == ir::HvlKind::kString,
                      n.elem_is_real || m.hvl_elem_is_real, m.hvl_elem_four_state};
            }
          }
          return {n.elem_is_real ? 64u : 32u,
                  !n.elem_is_real && n.elem_kind != ir::HvlKind::kString,
                  n.elem_kind == ir::HvlKind::kString, n.elem_is_real, std::nullopt};
        } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
          const auto op = rec(n.operand);
          return {n.to_real ? 64u : (n.target_width ? n.target_width : op.w),
                  n.target_signed.value_or(op.sgn), n.to_string, n.to_real, !n.to_two_state};
        } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
          return (n.op >= ir::IrUnaryOp::kLogNot && n.op <= ir::IrUnaryOp::kRedXnor)
                     ? IrTypeSummary{.w = 1u, .sgn = false}
                     : rec(n.operand);
        } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
          using B = ir::IrBinaryOp;
          if ((n.op >= B::kLogAnd && n.op <= B::kGe) || n.op == B::kImplies || n.op == B::kIff) {
            return {.w = 1u, .sgn = false};
          }
          const auto l = rec(n.lhs);
          const auto r = rec(n.rhs);
          const bool arith = n.op == B::kAdd || n.op == B::kSub || n.op == B::kMul ||
                             n.op == B::kDiv || n.op == B::kPow;
          if (arith && (l.is_real || r.is_real)) {
            return {64u, false, false, true, false};
          }
          if ((n.op >= B::kShl && n.op <= B::kAShr) || n.op == B::kPow) {
            return l;
          }
          return {.w = std::max(l.w, r.w), .sgn = l.sgn && r.sgn};
        } else if constexpr (std::is_same_v<T, ir::InsideIrExpr>) {
          return {.w = 1u, .sgn = false};
        } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
          const auto [t, f] = std::pair{rec(n.then_expr), rec(n.else_expr)};
          return {.w = std::max(t.w, f.w),
                  .sgn = t.sgn && f.sgn,
                  .is_str = t.is_str || f.is_str,
                  .is_real = t.is_real || f.is_real};
        } else if constexpr (std::is_same_v<T, ir::FuncCallIrExpr>) {
          if (n.subprogram_id >= d.subprograms.size()) {
            return {};
          }
          const auto& sub = d.subprograms[n.subprogram_id];
          const bool ret_str = sub.return_slot < sub.locals.size() &&
                               sub.locals[sub.return_slot].hvl_kind == ir::HvlKind::kString;
          return {sub.return_is_real ? 64u : sub.return_width, sub.return_signed, ret_str,
                  sub.return_is_real, sub.return_four_state};
        } else if constexpr (std::is_same_v<T, ir::SysFuncIrExpr>) {
          using K = ir::SysFuncKind;
          switch (n.kind) {
            case K::kSigned:
            case K::kUnsigned:
              if (!n.args.empty()) {
                const auto a = rec(n.args[0]);
                return {a.w, n.kind == K::kSigned, false, false, a.four_state};
              }
              return {.w = 32u, .sgn = n.kind == K::kSigned};
            case K::kSampled:
              return !n.args.empty() ? rec(n.args[0]) : IrTypeSummary{};
            case K::kPast:
              return !n.args.empty() ? rec(n.args[0])
                                     : IrTypeSummary{1u, false, false, false, false};
            case K::kTime:
              return {64u, false, false, false, true};
            case K::kStime:
            case K::kUrandom:
            case K::kUrandomRange:
              return {32u, false, false, false, false};
            case K::kSformatf:
              return {64u, false, true, false, false};
            case K::kOneHot:
            case K::kOneHot0:
            case K::kIsUnknown:
            case K::kRose:
            case K::kFell:
            case K::kStable:
            case K::kChanged:
            case K::kSeqTriggered:
              return {1u, false, false, false, false};
            case K::kRealToBits:
              return {64u, false, false, false, true};
            case K::kShortRealToBits:
              return {32u, false, false, false, true};
            case K::kTrBegin:
              return {64u, false, false, false, false};
            case K::kRealtime:
            case K::kItor:
            case K::kBitsToReal:
            case K::kBitsToShortReal:
            case K::kGetCoverage:
            case K::kSin:
            case K::kCos:
            case K::kTan:
            case K::kAsin:
            case K::kAcos:
            case K::kAtan:
            case K::kAtan2:
            case K::kSinh:
            case K::kCosh:
            case K::kTanh:
            case K::kAsinh:
            case K::kAcosh:
            case K::kAtanh:
            case K::kExp:
            case K::kLn:
            case K::kLog10:
            case K::kSqrt:
            case K::kPow:
            case K::kFloor:
            case K::kCeil:
            case K::kHypot:
              return {64u, false, false, true, false};
            default:
              return {32u, true, false, false, false};
          }
        } else if constexpr (std::is_same_v<T, ir::ConcatIrExpr>) {
          uint32_t w = 0u;
          bool any_str = false;
          for (const auto& p : n.parts) {
            const auto pt = rec(p);
            any_str = any_str || pt.is_str;
            w += pt.w;
          }
          if (any_str) {
            return {64u, false, true, false, false};
          }
          return {.w = std::max(1u, w), .sgn = false};
        } else if constexpr (std::is_same_v<T, ir::ReplicateIrExpr>) {
          uint32_t w = 0u;
          bool any_str = false;
          for (const auto& p : n.parts) {
            const auto pt = rec(p);
            any_str = any_str || pt.is_str;
            w += pt.w;
          }
          if (any_str) {
            return {64u, false, true, false, false};
          }
          const uint64_t total = static_cast<uint64_t>(std::max(1u, n.count)) * std::max(1u, w);
          return {.w = static_cast<uint32_t>(std::min<uint64_t>(total, 1'048'576u)), .sgn = false};
        } else {
          return {};
        }
      },
      e.node);
}
}  // namespace svpp::frontend::detail
