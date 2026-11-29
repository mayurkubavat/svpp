#include "elab_eval.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <string_view>
#include <vector>

namespace svpp::lang::detail {

namespace {

uint32_t Clog2U64(uint64_t v) noexcept {
  if (v <= 1u) {
    return 0u;
  }
  uint64_t x = v - 1u;
  uint32_t bits = 0;
  while (x > 0u) {
    x >>= 1u;
    ++bits;
  }
  return bits;
}

std::vector<std::string> SuggestConstIdent(std::string_view needle, const ElabScopeEnv& env) {
  std::vector<std::string_view> cands;
  cands.reserve(env.params.size() + env.enums.size());
  for (const auto& [k, _] : env.params) {
    cands.push_back(k);
  }
  for (const auto& [k, _] : env.enums) {
    cands.push_back(k);
  }
  return DidYouMean(needle, cands);
}

}  // namespace

Result<int64_t> EvalElabConstI64(const Expr& e, const ElabScopeEnv& env,
                                 const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs) {
  SVPP_ASSIGN_OR_RETURN(ConstValue cv, EvalElabConst(e, env, pkg_envs));
  const auto* lv = std::get_if<Logic4>(&cv);
  if (lv == nullptr) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "expected integer constant expression", e.loc));
  }
  const auto wide = lv->Resize(64, lv->IsSigned()).ToU64();
  if (!wide.has_value()) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "constant expression contains X/Z", e.loc));
  }
  return static_cast<int64_t>(*wide);
}

Result<ConstValue> EvalElabConst(const Expr& e, const ElabScopeEnv& env,
                                 const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs) {
  return std::visit(
      [&](const auto& node) -> Result<ConstValue> {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, IntLiteralExpr>) {
          auto parsed = Logic4::ParseSvLiteral(node.raw);
          if (!parsed.has_value()) {
            return std::unexpected(Error::Make(
                ErrorCode::kCompile,
                fmt::format("invalid SystemVerilog integer literal '{}'", node.raw), e.loc));
          }
          return ConstValue{std::move(*parsed)};
        } else if constexpr (std::is_same_v<T, StringLiteralExpr>) {
          return ConstValue{node.value};
        } else if constexpr (std::is_same_v<T, IdentExpr>) {
          const ElabScopeEnv* lookup = &env;
          if (!node.package_scope.empty()) {
            const auto pit = pkg_envs.find(node.package_scope);
            if (pit != pkg_envs.end()) {
              lookup = &pit->second;
            }
          }
          if (const auto pit = lookup->params.find(node.name); pit != lookup->params.end()) {
            return pit->second;
          }
          if (const auto eit = lookup->enums.find(node.name); eit != lookup->enums.end()) {
            return ConstValue{eit->second};
          }
          return std::unexpected(
              Error::Make(ErrorCode::kElaboration,
                          fmt::format("unknown constant identifier '{}'", node.name), e.loc)
                  .WithSuggestions(SuggestConstIdent(node.name, *lookup)));
        } else if constexpr (std::is_same_v<T, UnaryExpr>) {
          SVPP_ASSIGN_OR_RETURN(const int64_t v, EvalElabConstI64(*node.operand, env, pkg_envs));
          switch (node.op) {
            case UnaryOp::kPlus:
              return ConstValue{Logic4::FromI64(32, v, true)};
            case UnaryOp::kMinus:
              return ConstValue{Logic4::FromI64(32, -v, true)};
            case UnaryOp::kBitNot:
              return ConstValue{
                  Logic4::FromI64(32, static_cast<int64_t>(~static_cast<uint64_t>(v)), true)};
            case UnaryOp::kLogNot:
              return ConstValue{Logic4::FromU64(1, v == 0 ? 1u : 0u)};
            default:
              return ConstValue{Logic4::FromI64(32, v, true)};
          }
        } else if constexpr (std::is_same_v<T, BinaryExpr>) {
          SVPP_ASSIGN_OR_RETURN(const int64_t a, EvalElabConstI64(*node.lhs, env, pkg_envs));
          SVPP_ASSIGN_OR_RETURN(const int64_t b, EvalElabConstI64(*node.rhs, env, pkg_envs));
          int64_t r = 0;
          switch (node.op) {
            case BinaryOp::kAdd:
              r = a + b;
              break;
            case BinaryOp::kSub:
              r = a - b;
              break;
            case BinaryOp::kMul:
              r = a * b;
              break;
            case BinaryOp::kDiv:
              r = (b != 0) ? (a / b) : 0;
              break;
            case BinaryOp::kMod:
              r = (b != 0) ? (a % b) : 0;
              break;
            case BinaryOp::kPow: {
              r = 1;
              for (int64_t k = 0; k < b && k < 63; ++k) {
                r *= a;
              }
              break;
            }
            case BinaryOp::kBitAnd:
              r = static_cast<int64_t>(static_cast<uint64_t>(a) & static_cast<uint64_t>(b));
              break;
            case BinaryOp::kBitOr:
              r = static_cast<int64_t>(static_cast<uint64_t>(a) | static_cast<uint64_t>(b));
              break;
            case BinaryOp::kBitXor:
              r = static_cast<int64_t>(static_cast<uint64_t>(a) ^ static_cast<uint64_t>(b));
              break;
            case BinaryOp::kBitXnor:
              r = static_cast<int64_t>(~(static_cast<uint64_t>(a) ^ static_cast<uint64_t>(b)));
              break;
            case BinaryOp::kLogAnd:
              r = (a != 0 && b != 0) ? 1 : 0;
              break;
            case BinaryOp::kLogOr:
              r = (a != 0 || b != 0) ? 1 : 0;
              break;
            case BinaryOp::kEq:
            case BinaryOp::kCaseEq:
            case BinaryOp::kWildEq:
              r = (a == b) ? 1 : 0;
              break;
            case BinaryOp::kNeq:
            case BinaryOp::kCaseNeq:
            case BinaryOp::kWildNeq:
              r = (a != b) ? 1 : 0;
              break;
            case BinaryOp::kLt:
              r = (a < b) ? 1 : 0;
              break;
            case BinaryOp::kLe:
              r = (a <= b) ? 1 : 0;
              break;
            case BinaryOp::kGt:
              r = (a > b) ? 1 : 0;
              break;
            case BinaryOp::kGe:
              r = (a >= b) ? 1 : 0;
              break;
            case BinaryOp::kShl:
            case BinaryOp::kAShl: {
              const auto sh = static_cast<uint32_t>(static_cast<uint64_t>(b) & 63u);
              r = static_cast<int64_t>(static_cast<uint64_t>(a) << sh);
              break;
            }
            case BinaryOp::kShr: {
              const auto sh = static_cast<uint32_t>(static_cast<uint64_t>(b) & 63u);
              r = static_cast<int64_t>(static_cast<uint64_t>(a) >> sh);
              break;
            }
            case BinaryOp::kAShr: {
              const auto sh = static_cast<uint32_t>(static_cast<uint64_t>(b) & 63u);
              const auto ua = static_cast<uint64_t>(a);
              const uint64_t fill = (a < 0 && sh > 0) ? (~uint64_t{0} << (64u - sh)) : 0u;
              r = static_cast<int64_t>((ua >> sh) | fill);
              break;
            }
            case BinaryOp::kImplies:
              r = (a == 0 || b != 0) ? 1 : 0;
              break;
            case BinaryOp::kIff:
              r = ((a != 0) == (b != 0)) ? 1 : 0;
              break;
          }
          return ConstValue{Logic4::FromI64(32, r, true)};
        } else if constexpr (std::is_same_v<T, TernaryExpr>) {
          SVPP_ASSIGN_OR_RETURN(const int64_t c, EvalElabConstI64(*node.cond, env, pkg_envs));
          return EvalElabConst(c != 0 ? *node.then_expr : *node.else_expr, env, pkg_envs);
        } else if constexpr (std::is_same_v<T, CallExpr>) {
          if (const auto* id = std::get_if<IdentExpr>(&node.callee->node); id != nullptr) {
            if (id->name == "$clog2" && node.args.size() == 1) {
              SVPP_ASSIGN_OR_RETURN(const int64_t v,
                                    EvalElabConstI64(*node.args[0], env, pkg_envs));
              const uint32_t res = (v <= 1) ? 0u : Clog2U64(static_cast<uint64_t>(v));
              return ConstValue{Logic4::FromU64(32, res, true)};
            }
            if (id->name == "$bits" && node.args.size() == 1 && node.args[0] != nullptr) {
              if (const auto* ta = std::get_if<TypeArgExpr>(&node.args[0]->node);
                  ta != nullptr && ta->type != nullptr) {
                SVPP_ASSIGN_OR_RETURN(const uint32_t w,
                                      EvalTypeBitWidthElab(*ta->type, env, pkg_envs));
                return ConstValue{Logic4::FromU64(32, w, true)};
              }
              if (const auto* tid = std::get_if<IdentExpr>(&node.args[0]->node); tid != nullptr) {
                const ElabScopeEnv* lookup = &env;
                if (!tid->package_scope.empty()) {
                  if (const auto pit = pkg_envs.find(tid->package_scope); pit != pkg_envs.end()) {
                    lookup = &pit->second;
                  }
                }
                if (const auto tit = lookup->typedefs.find(tid->name);
                    tit != lookup->typedefs.end()) {
                  return ConstValue{Logic4::FromU64(32, tit->second.width, true)};
                }
                if (const auto pit = lookup->params.find(tid->name); pit != lookup->params.end()) {
                  if (const auto* lv = std::get_if<Logic4>(&pit->second); lv != nullptr) {
                    return ConstValue{Logic4::FromU64(32, lv->Width(), true)};
                  }
                }
              }
              return ConstValue{Logic4::FromU64(32, 32, true)};
            }
            return EvalElabConstFuncCall(node, *id, env, pkg_envs, e.loc);
          }
          return std::unexpected(Error::Make(
              ErrorCode::kElaboration, "unsupported function call in constant expression", e.loc));
        } else if constexpr (std::is_same_v<T, CastExpr>) {
          SVPP_ASSIGN_OR_RETURN(ConstValue inner, EvalElabConst(*node.operand, env, pkg_envs));
          if (auto* lv = std::get_if<Logic4>(&inner); lv != nullptr) {
            if (node.target_type == "signed") {
              return ConstValue{lv->Resize(lv->Width(), true)};
            }
            if (node.target_type == "unsigned") {
              return ConstValue{lv->Resize(lv->Width(), false)};
            }
            if (node.width_expr != nullptr) {
              SVPP_ASSIGN_OR_RETURN(const int64_t w,
                                    EvalElabConstI64(*node.width_expr, env, pkg_envs));
              const auto uw = static_cast<uint32_t>(std::max<int64_t>(1, w));
              return ConstValue{lv->Resize(uw, lv->IsSigned())};
            }
            if (!node.target_type.empty()) {
              if (const auto tit = env.typedefs.find(node.target_type); tit != env.typedefs.end()) {
                return ConstValue{lv->Resize(tit->second.width, tit->second.is_signed)};
              }
            }
          }
          return inner;
        } else {
          return EvalElabComplexExpr(e, env, pkg_envs);
        }
      },
      e.node);
}

Result<ResolvedType> ResolveStructOrUnionElab(
    const DataType& dt, const std::function<Result<ResolvedType>(const DataType&)>& resolve_field) {
  ResolvedType rt;
  rt.kind = dt.kind;
  rt.net_kind = dt.net_kind;
  rt.is_signed = dt.is_signed;
  rt.type_name = dt.type_name;
  rt.modport_name = dt.modport_name;

  std::vector<ResolvedType> field_types;
  field_types.reserve(dt.struct_fields.size());
  bool any_four_state = false;
  for (const StructFieldDecl& f : dt.struct_fields) {
    if (f.type->kind == BaseTypeKind::kVoid) {
      ResolvedType vt;
      vt.kind = BaseTypeKind::kVoid;
      vt.width = 0;
      vt.four_state = false;
      field_types.push_back(std::move(vt));
      continue;
    }
    SVPP_ASSIGN_OR_RETURN(ResolvedType ft, resolve_field(*f.type));
    any_four_state = any_four_state || ft.four_state;
    field_types.push_back(std::move(ft));
  }

  if (dt.kind == BaseTypeKind::kStructPacked) {
    uint32_t total_bits = 0;
    for (const ResolvedType& ft : field_types) {
      total_bits += ft.width;
    }
    uint32_t cursor = total_bits;
    for (size_t i = 0; i < dt.struct_fields.size(); ++i) {
      const ResolvedType& ft = field_types[i];
      cursor -= ft.width;
      rt.struct_fields.push_back(ResolvedStructField{
          .name = dt.struct_fields[i].name,
          .lsb_offset = cursor,
          .width = ft.width,
          .is_signed = ft.is_signed,
          .four_state = ft.four_state,
          .is_void = false,
          .tag_index = 0,
          .packed_elem_width = ft.packed_elem_width,
          .sub_fields = ft.struct_fields,
      });
    }
    rt.width = std::max<uint32_t>(1, total_bits);
    rt.msb = static_cast<int32_t>(rt.width - 1);
    rt.lsb = 0;
    rt.four_state = any_four_state;
    return rt;
  }

  // Packed union (`union packed`) or Tagged union (`union tagged`, IEEE 1800-2023 §7.3).
  rt.is_union = true;
  uint32_t max_payload = 0;
  for (const ResolvedType& ft : field_types) {
    if (ft.kind != BaseTypeKind::kVoid) {
      max_payload = std::max(max_payload, ft.width);
    }
  }
  if (dt.kind == BaseTypeKind::kUnionTagged) {
    rt.is_tagged_union = true;
    const auto num_members = static_cast<uint32_t>(dt.struct_fields.size());
    rt.tag_width = std::max<uint32_t>(1u, Clog2U64(num_members));
    rt.tag_lsb = max_payload;
    for (size_t i = 0; i < dt.struct_fields.size(); ++i) {
      const ResolvedType& ft = field_types[i];
      const bool is_void_m = (ft.kind == BaseTypeKind::kVoid);
      rt.struct_fields.push_back(ResolvedStructField{
          .name = dt.struct_fields[i].name,
          .lsb_offset = 0,
          .width = is_void_m ? 0u : ft.width,
          .is_signed = ft.is_signed,
          .four_state = ft.four_state,
          .is_void = is_void_m,
          .tag_index = static_cast<uint32_t>(i),
          .packed_elem_width = ft.packed_elem_width,
          .sub_fields = ft.struct_fields,
      });
    }
    rt.width = std::max<uint32_t>(1u, rt.tag_width + max_payload);
    rt.msb = static_cast<int32_t>(rt.width - 1);
    rt.lsb = 0;
    rt.four_state = any_four_state;
    return rt;
  }

  // Packed union (`union packed`): all members alias at bit 0.
  for (size_t i = 0; i < dt.struct_fields.size(); ++i) {
    const ResolvedType& ft = field_types[i];
    rt.struct_fields.push_back(ResolvedStructField{
        .name = dt.struct_fields[i].name,
        .lsb_offset = 0,
        .width = ft.width,
        .is_signed = ft.is_signed,
        .four_state = ft.four_state,
        .is_void = false,
        .tag_index = 0,
        .packed_elem_width = ft.packed_elem_width,
        .sub_fields = ft.struct_fields,
    });
  }
  rt.width = std::max<uint32_t>(1u, max_payload);
  rt.msb = static_cast<int32_t>(rt.width - 1);
  rt.lsb = 0;
  rt.four_state = any_four_state;
  return rt;
}

Result<uint32_t> EvalTypeBitWidthElab(
    const DataType& dt, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs) {
  uint32_t base_w = 1;
  switch (dt.kind) {
    case BaseTypeKind::kLogic:
    case BaseTypeKind::kBit:
      base_w = 1;
      break;
    case BaseTypeKind::kByte:
      base_w = 8;
      break;
    case BaseTypeKind::kShortint:
      base_w = 16;
      break;
    case BaseTypeKind::kInt:
    case BaseTypeKind::kInteger:
      base_w = 32;
      break;
    case BaseTypeKind::kLongint:
    case BaseTypeKind::kTime:
    case BaseTypeKind::kReal:
      base_w = 64;
      break;
    case BaseTypeKind::kVoid:
      base_w = 0;
      break;
    case BaseTypeKind::kEnum:
      if (dt.enum_base != nullptr) {
        SVPP_ASSIGN_OR_RETURN(base_w, EvalTypeBitWidthElab(*dt.enum_base, env, pkg_envs));
      } else {
        base_w = 32;
      }
      break;
    case BaseTypeKind::kStructPacked: {
      uint32_t sum = 0;
      for (const StructFieldDecl& f : dt.struct_fields) {
        SVPP_ASSIGN_OR_RETURN(const uint32_t fw, EvalTypeBitWidthElab(*f.type, env, pkg_envs));
        sum += fw;
      }
      base_w = std::max<uint32_t>(1u, sum);
      break;
    }
    case BaseTypeKind::kUnionPacked:
    case BaseTypeKind::kUnionTagged: {
      uint32_t max_w = 0;
      for (const StructFieldDecl& f : dt.struct_fields) {
        if (f.type->kind == BaseTypeKind::kVoid) {
          continue;
        }
        SVPP_ASSIGN_OR_RETURN(const uint32_t fw, EvalTypeBitWidthElab(*f.type, env, pkg_envs));
        max_w = std::max(max_w, fw);
      }
      if (dt.kind == BaseTypeKind::kUnionTagged) {
        const uint32_t tw = std::max<uint32_t>(1u, Clog2U64(dt.struct_fields.size()));
        base_w = std::max<uint32_t>(1u, tw + max_w);
      } else {
        base_w = std::max<uint32_t>(1u, max_w);
      }
      break;
    }
    case BaseTypeKind::kNamed: {
      const ElabScopeEnv* lookup = &env;
      if (!dt.package_name.empty()) {
        if (const auto pit = pkg_envs.find(dt.package_name); pit != pkg_envs.end()) {
          lookup = &pit->second;
        }
      }
      if (const auto tit = lookup->typedefs.find(dt.type_name); tit != lookup->typedefs.end()) {
        base_w = tit->second.width;
      } else {
        base_w = 32;
      }
      break;
    }
    default:
      base_w = 32;
      break;
  }
  uint32_t total = base_w;
  if (!dt.packed_dims.empty()) {
    if (dt.kind == BaseTypeKind::kLogic || dt.kind == BaseTypeKind::kBit) {
      total = 1;
    }
    for (const RangeDim& d : dt.packed_dims) {
      if (d.kind == RangeDim::Kind::kRange && d.msb != nullptr && d.lsb != nullptr) {
        SVPP_ASSIGN_OR_RETURN(const int64_t hi, EvalElabConstI64(*d.msb, env, pkg_envs));
        SVPP_ASSIGN_OR_RETURN(const int64_t lo, EvalElabConstI64(*d.lsb, env, pkg_envs));
        total *= static_cast<uint32_t>(std::abs(hi - lo) + 1);
      } else if (d.kind == RangeDim::Kind::kSize && d.msb != nullptr) {
        SVPP_ASSIGN_OR_RETURN(const int64_t sz, EvalElabConstI64(*d.msb, env, pkg_envs));
        total *= static_cast<uint32_t>(std::max<int64_t>(1, sz));
      }
    }
  }
  return total;
}

}  // namespace svpp::lang::detail
