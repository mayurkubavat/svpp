#include <fmt/format.h>

#include <algorithm>
#include <crave/ir/visitor/FixWidthVisitor.hpp>
#include <sstream>
#include <utility>

#include "crave_internal.hpp"

namespace svpp::crave_adapter::detail {

namespace {

/// Arbitrary-width (1..64 bit) runtime `dist` reference expression for CRAVE.
/// Unlike `crave::DistReferenceExpr<Integer>`, this preserves exact SV bitwidths
/// (e.g., 3-bit, 5-bit, 12-bit) without C++ template dispatch.
class DynamicDistRefExpr final : public crave::ReferenceExpression {
 public:
  DynamicDistRefExpr(crave::distribution<int64_t> signed_dist,
                     crave::distribution<uint64_t> unsigned_dist, unsigned width, bool is_signed,
                     crave::NodePtr var_node)
      : signed_dist_(std::move(signed_dist)),
        unsigned_dist_(std::move(unsigned_dist)),
        width_(width),
        is_signed_(is_signed),
        var_node_(std::move(var_node)) {}

  crave::ReferenceExpression::result_type expr() const override {
    if (is_signed_) {
      if (signed_dist_.isAllZero()) {
        return new crave::Constant(true);
      }
      const int64_t val = signed_dist_.nextValue();
      return new crave::EqualOpr(var_node_,
                                 new crave::Constant(static_cast<uint64_t>(val), width_, true));
    }
    if (unsigned_dist_.isAllZero()) {
      return new crave::Constant(true);
    }
    const uint64_t val = unsigned_dist_.nextValue();
    return new crave::EqualOpr(var_node_, new crave::Constant(val, width_, false));
  }

  std::string distSignature() const override {
    std::ostringstream os;
    os << "dyn:" << width_ << ":" << is_signed_ << ":";
    if (is_signed_) {
      os << crave::dist_signature_impl<int64_t>(signed_dist_);
    } else {
      os << crave::dist_signature_impl<uint64_t>(unsigned_dist_);
    }
    return os.str();
  }

  std::shared_ptr<crave::ReferenceExpression> cloneWithVar(
      crave::ReferenceExpression::result_type const& new_var) const override {
    return std::make_shared<DynamicDistRefExpr>(signed_dist_, unsigned_dist_, width_, is_signed_,
                                                new_var);
  }

 private:
  crave::distribution<int64_t> signed_dist_;
  crave::distribution<uint64_t> unsigned_dist_;
  unsigned width_ = 32;
  bool is_signed_ = false;
  crave::NodePtr var_node_;
};

void CollectConstraintVarNames(const ir::ConstraintExpr& expr,
                               std::unordered_set<std::string>& out) {
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::CVarRefExpr>) {
          out.insert(node.name);
        } else if constexpr (std::is_same_v<T, ir::CArrayIndexExpr>) {
          out.insert(node.array_name);
          if (node.index) {
            CollectConstraintVarNames(*node.index, out);
          }
        } else if constexpr (std::is_same_v<T, ir::CArraySizeExpr>) {
          out.insert(node.array_name);
        } else if constexpr (std::is_same_v<T, ir::CArrayReduceExpr>) {
          out.insert(node.array_name);
          if (node.with_expr) {
            CollectConstraintVarNames(*node.with_expr, out);
          }
        } else if constexpr (std::is_same_v<T, ir::CUnaryExpr>) {
          if (node.operand) {
            CollectConstraintVarNames(*node.operand, out);
          }
        } else if constexpr (std::is_same_v<T, ir::CBinaryExpr>) {
          if (node.lhs) {
            CollectConstraintVarNames(*node.lhs, out);
          }
          if (node.rhs) {
            CollectConstraintVarNames(*node.rhs, out);
          }
        } else if constexpr (std::is_same_v<T, ir::CTernaryExpr>) {
          if (node.cond) {
            CollectConstraintVarNames(*node.cond, out);
          }
          if (node.then_expr) {
            CollectConstraintVarNames(*node.then_expr, out);
          }
          if (node.else_expr) {
            CollectConstraintVarNames(*node.else_expr, out);
          }
        } else if constexpr (std::is_same_v<T, ir::CSliceExpr>) {
          if (node.base) {
            CollectConstraintVarNames(*node.base, out);
          }
        } else if constexpr (std::is_same_v<T, ir::CCastExpr>) {
          if (node.operand) {
            CollectConstraintVarNames(*node.operand, out);
          }
        } else if constexpr (std::is_same_v<T, ir::CSysFuncExpr>) {
          if (node.arg) {
            CollectConstraintVarNames(*node.arg, out);
          }
        } else if constexpr (std::is_same_v<T, ir::CInsideExpr>) {
          if (node.value) {
            CollectConstraintVarNames(*node.value, out);
          }
          for (const ir::CInsideRange& r : node.ranges) {
            if (r.low) {
              CollectConstraintVarNames(*r.low, out);
            }
            if (r.high) {
              CollectConstraintVarNames(*r.high, out);
            }
          }
        }
      },
      expr.node);
}

void EmitConstraintNode(LowerContext& lc, const std::string& block_name, const crave::NodePtr& body,
                        const crave::NodePtr& guard, bool is_soft,
                        const std::unordered_set<std::string>* soft_vars = nullptr) {
  crave::NodePtr full =
      guard ? crave::NodePtr(new crave::LogicalOrOpr(new crave::NotOpr(guard), body)) : body;
  crave::FixWidthVisitor fwv;
  crave::NodePtr fixed(fwv.fixWidth(*full));
  const int cid = lc.AllocLocalConstraintId();
  const std::string cname =
      (lc.item_seq == 0u) ? block_name : fmt::format("{}#{}", block_name, lc.item_seq);
  ++lc.item_seq;
  lc.cm.makeConstraint(cname, cid, fixed, &lc.ctx, is_soft, false);
  if (is_soft && soft_vars != nullptr) {
    for (const std::string& vname : *soft_vars) {
      lc.soft_constraints_by_var[vname].push_back(cname);
    }
  }
}

}  // namespace

/// Converts a `Logic4` scalar (up to 64 bits; truncating/zero-extending above 64) to
/// `crave::Constant`.
crave::NodePtr MakeCraveConstant(const Logic4& v) {
  const uint32_t w = std::max<uint32_t>(1u, v.Width());
  if (w <= 64u) {
    const uint64_t raw = v.ToU64().value_or(0);
    return {new crave::Constant(raw, w, v.IsSigned())};
  }
  // Wide constant > 64 bits: synthesize via shifts and bitwise OR of 64-bit chunks.
  crave::NodePtr acc;
  for (uint32_t offset = 0; offset < w; offset += 64u) {
    const uint32_t chunk_w = std::min<uint32_t>(64u, w - offset);
    uint64_t chunk_val = 0;
    for (uint32_t b = 0; b < chunk_w; ++b) {
      if (v.Bit(offset + b) == Bit4::kOne) {
        chunk_val |= (uint64_t{1} << b);
      }
    }
    crave::NodePtr chunk(new crave::Constant(chunk_val, chunk_w, false));
    if (chunk_w < w) {
      chunk = crave::NodePtr(new crave::ExtendExpression(chunk, w - chunk_w));
    }
    if (offset > 0u) {
      chunk =
          crave::NodePtr(new crave::ShiftLeftOpr(chunk, new crave::Constant(offset, 32u, false)));
    }
    acc = acc ? crave::NodePtr(new crave::OrOpr(acc, chunk)) : chunk;
  }
  return acc;
}

uint64_t MaskForWidth(uint32_t w) noexcept {
  if (w >= 64u) {
    return ~uint64_t{0};
  }
  return (uint64_t{1} << w) - 1u;
}

std::string ArrayElemKey(std::string_view arr_name, size_t idx) {
  return fmt::format("{}__elem_{}", arr_name, idx);
}

/// Evaluates a constant-foldable `ConstraintExpr` (e.g., dist bounds/weights or foreach index).
std::optional<int64_t> TryEvalConstI64(const ir::ConstraintExpr& expr,
                                       const std::unordered_map<std::string, Logic4>& state_values,
                                       const std::unordered_map<std::string, int64_t>& iter_env,
                                       const std::unordered_map<std::string, size_t>& array_sizes) {
  return std::visit(
      [&](const auto& node) -> std::optional<int64_t> {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::CConstExpr>) {
          return static_cast<int64_t>(
              node.value.Resize(64, node.value.IsSigned()).ToU64().value_or(0));
        } else if constexpr (std::is_same_v<T, ir::CVarRefExpr>) {
          if (const auto iit = iter_env.find(node.name); iit != iter_env.end()) {
            return iit->second;
          }
          if (const auto sit = state_values.find(node.name); sit != state_values.end()) {
            return static_cast<int64_t>(
                sit->second.Resize(64, sit->second.IsSigned()).ToU64().value_or(0));
          }
          return std::nullopt;
        } else if constexpr (std::is_same_v<T, ir::CArraySizeExpr>) {
          if (const auto it = array_sizes.find(node.array_name); it != array_sizes.end()) {
            return static_cast<int64_t>(it->second);
          }
          return std::nullopt;
        } else if constexpr (std::is_same_v<T, ir::CUnaryExpr>) {
          const auto v = TryEvalConstI64(*node.operand, state_values, iter_env, array_sizes);
          if (!v.has_value()) {
            return std::nullopt;
          }
          switch (node.op) {
            case ir::CUnaryOp::kPlus:
              return v;
            case ir::CUnaryOp::kMinus:
              return -*v;
            case ir::CUnaryOp::kBitNot:
              return static_cast<int64_t>(~static_cast<uint64_t>(*v));
            case ir::CUnaryOp::kLogNot:
              return (*v == 0) ? 1 : 0;
            default:
              return std::nullopt;
          }
        } else if constexpr (std::is_same_v<T, ir::CBinaryExpr>) {
          const auto lv = TryEvalConstI64(*node.lhs, state_values, iter_env, array_sizes);
          const auto rv = TryEvalConstI64(*node.rhs, state_values, iter_env, array_sizes);
          if (!lv.has_value() || !rv.has_value()) {
            return std::nullopt;
          }
          switch (node.op) {
            case ir::CBinaryOp::kAdd:
              return *lv + *rv;
            case ir::CBinaryOp::kSub:
              return *lv - *rv;
            case ir::CBinaryOp::kMul:
              return *lv * *rv;
            case ir::CBinaryOp::kDiv:
              return (*rv != 0) ? std::optional<int64_t>(*lv / *rv) : std::nullopt;
            case ir::CBinaryOp::kMod:
              return (*rv != 0) ? std::optional<int64_t>(*lv % *rv) : std::nullopt;
            default:
              return std::nullopt;
          }
        } else {
          return std::nullopt;
        }
      },
      expr.node);
}

Result<crave::NodePtr> LowerConstraintExpr(LowerContext& lc, const ir::ConstraintExpr& expr) {
  return std::visit(
      [&](const auto& node) -> Result<crave::NodePtr> {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::CConstExpr>) {
          return MakeCraveConstant(node.value);
        } else if constexpr (std::is_same_v<T, ir::CVarRefExpr>) {
          if (const auto iit = lc.iter_env.find(node.name); iit != lc.iter_env.end()) {
            return crave::NodePtr(
                new crave::Constant(static_cast<uint64_t>(iit->second), 32u, true));
          }
          if (const auto vit = lc.vars.find(node.name); vit != lc.vars.end()) {
            return vit->second.node;
          }
          if (const auto sit = lc.req.state_values.find(node.name);
              sit != lc.req.state_values.end()) {
            return MakeCraveConstant(sit->second.Resize(node.width, node.is_signed));
          }
          return crave::NodePtr(
              new crave::Constant(0u, std::max<uint32_t>(1u, node.width), node.is_signed));
        } else if constexpr (std::is_same_v<T, ir::CArraySizeExpr>) {
          if (lc.array_size_vars != nullptr) {
            if (const auto svit = lc.array_size_vars->find(node.array_name);
                svit != lc.array_size_vars->end()) {
              return svit->second.node;
            }
          }
          const size_t sz =
              lc.array_sizes.contains(node.array_name) ? lc.array_sizes.at(node.array_name) : 0u;
          return crave::NodePtr(new crave::Constant(static_cast<uint64_t>(sz), 32u, true));
        } else if constexpr (std::is_same_v<T, ir::CArrayIndexExpr>) {
          const size_t sz =
              lc.array_sizes.contains(node.array_name) ? lc.array_sizes.at(node.array_name) : 0u;
          if (sz == 0u) {
            return crave::NodePtr(new crave::Constant(0u, node.elem_width, node.elem_signed));
          }
          auto lookup_elem = [&](size_t idx) -> crave::NodePtr {
            std::string ename = ArrayElemKey(node.array_name, idx);
            if (!node.field_suffix.empty()) {
              ename.push_back('.');
              ename.append(node.field_suffix);
            }
            if (const auto vit = lc.vars.find(ename); vit != lc.vars.end()) {
              return vit->second.node;
            }
            if (const auto sit = lc.req.state_values.find(ename);
                sit != lc.req.state_values.end()) {
              return MakeCraveConstant(sit->second.Resize(node.elem_width, node.elem_signed));
            }
            return crave::NodePtr(new crave::Constant(0u, node.elem_width, node.elem_signed));
          };
          if (const auto cidx =
                  TryEvalConstI64(*node.index, lc.req.state_values, lc.iter_env, lc.array_sizes);
              cidx.has_value()) {
            if (*cidx >= 0 && static_cast<size_t>(*cidx) < sz) {
              return lookup_elem(static_cast<size_t>(*cidx));
            }
            return crave::NodePtr(new crave::Constant(0u, node.elem_width, node.elem_signed));
          }
          // Dynamic index into array: build ITE mux over `0..sz-1`.
          SVPP_ASSIGN_OR_RETURN(crave::NodePtr idx_node, LowerConstraintExpr(lc, *node.index));
          crave::NodePtr acc = lookup_elem(sz - 1u);
          for (size_t k = sz - 1u; k > 0u; --k) {
            const size_t i = k - 1u;
            crave::NodePtr cond(new crave::EqualOpr(
                idx_node, new crave::Constant(static_cast<uint64_t>(i), 32u, false)));
            acc = crave::NodePtr(new crave::IfThenElse(cond, lookup_elem(i), acc));
          }
          return acc;
        } else if constexpr (std::is_same_v<T, ir::CArrayReduceExpr>) {
          const size_t sz =
              lc.array_sizes.contains(node.array_name) ? lc.array_sizes.at(node.array_name) : 0u;
          const uint32_t ew = std::max<uint32_t>(1u, node.elem_width);
          if (sz == 0u) {
            return crave::NodePtr(new crave::Constant(0u, ew, node.elem_signed));
          }
          std::vector<crave::NodePtr> terms;
          terms.reserve(sz);
          const auto saved_iter = lc.iter_env;
          for (size_t i = 0; i < sz; ++i) {
            if (node.with_expr != nullptr) {
              lc.iter_env[node.index_var] = static_cast<int64_t>(i);
              auto tres = LowerConstraintExpr(lc, *node.with_expr);
              if (!tres.has_value()) {
                lc.iter_env = saved_iter;
                return std::unexpected(std::move(tres).error());
              }
              terms.push_back(std::move(*tres));
            } else {
              const std::string ename = ArrayElemKey(node.array_name, i);
              if (const auto vit = lc.vars.find(ename); vit != lc.vars.end()) {
                terms.push_back(vit->second.node);
              } else {
                terms.push_back(crave::NodePtr(new crave::Constant(0u, ew, node.elem_signed)));
              }
            }
          }
          lc.iter_env = saved_iter;
          const bool is_bool = crave::is_boolean_ir_node(*terms[0]);
          crave::NodePtr acc;
          if (node.op == ir::CArrayReduceOp::kSum && is_bool) {
            for (const crave::NodePtr& t : terms) {
              crave::NodePtr elem(new crave::IfThenElse(t, new crave::Constant(1u, 32u, true),
                                                        new crave::Constant(0u, 32u, true)));
              acc = acc ? crave::NodePtr(new crave::PlusOpr(acc, elem)) : elem;
            }
          } else if (is_bool) {
            acc = terms[0];
            for (size_t i = 1u; i < terms.size(); ++i) {
              switch (node.op) {
                case ir::CArrayReduceOp::kProduct:
                case ir::CArrayReduceOp::kAnd:
                  acc = crave::NodePtr(new crave::LogicalAndOpr(acc, terms[i]));
                  break;
                case ir::CArrayReduceOp::kOr:
                  acc = crave::NodePtr(new crave::LogicalOrOpr(acc, terms[i]));
                  break;
                case ir::CArrayReduceOp::kXor:
                  acc = crave::NodePtr(new crave::NotEqualOpr(acc, terms[i]));
                  break;
                case ir::CArrayReduceOp::kSum:
                  break;
              }
            }
          } else {
            acc = terms[0];
            for (size_t i = 1u; i < terms.size(); ++i) {
              switch (node.op) {
                case ir::CArrayReduceOp::kSum:
                  acc = crave::NodePtr(new crave::PlusOpr(acc, terms[i]));
                  break;
                case ir::CArrayReduceOp::kProduct:
                  acc = crave::NodePtr(new crave::MultipliesOpr(acc, terms[i]));
                  break;
                case ir::CArrayReduceOp::kAnd:
                  acc = crave::NodePtr(new crave::AndOpr(acc, terms[i]));
                  break;
                case ir::CArrayReduceOp::kOr:
                  acc = crave::NodePtr(new crave::OrOpr(acc, terms[i]));
                  break;
                case ir::CArrayReduceOp::kXor:
                  acc = crave::NodePtr(new crave::XorOpr(acc, terms[i]));
                  break;
              }
            }
          }
          return (!is_bool || node.op == ir::CArrayReduceOp::kSum)
                     ? crave::NodePtr(new crave::SelfDeterminedExpr(acc))
                     : acc;
        } else if constexpr (std::is_same_v<T, ir::CUnaryExpr>) {
          SVPP_ASSIGN_OR_RETURN(crave::NodePtr op, LowerConstraintExpr(lc, *node.operand));
          const unsigned ow = crave::expr_width_ir_node(*op, true);
          switch (node.op) {
            case ir::CUnaryOp::kPlus:
              return op;
            case ir::CUnaryOp::kMinus:
              return crave::NodePtr(new crave::NegOpr(op));
            case ir::CUnaryOp::kBitNot:
              return crave::NodePtr(new crave::ComplementOpr(op));
            case ir::CUnaryOp::kLogNot:
              return crave::NodePtr(new crave::NotOpr(op));
            case ir::CUnaryOp::kRedOr:
              return crave::NodePtr(
                  new crave::NotEqualOpr(op, new crave::Constant(0u, std::max(1u, ow), false)));
            case ir::CUnaryOp::kRedNor:
              return crave::NodePtr(
                  new crave::EqualOpr(op, new crave::Constant(0u, std::max(1u, ow), false)));
            case ir::CUnaryOp::kRedAnd:
              return crave::NodePtr(new crave::EqualOpr(
                  op,
                  new crave::Constant(MaskForWidth(std::max(1u, ow)), std::max(1u, ow), false)));
            case ir::CUnaryOp::kRedNand:
              return crave::NodePtr(new crave::NotEqualOpr(
                  op,
                  new crave::Constant(MaskForWidth(std::max(1u, ow)), std::max(1u, ow), false)));
            case ir::CUnaryOp::kRedXor: {
              crave::NodePtr cnt(new crave::CountOnesExpr(op));
              crave::NodePtr lsb(new crave::AndOpr(cnt, new crave::Constant(1u, 32u, false)));
              return crave::NodePtr(new crave::EqualOpr(lsb, new crave::Constant(1u, 32u, false)));
            }
            case ir::CUnaryOp::kRedXnor: {
              crave::NodePtr cnt(new crave::CountOnesExpr(op));
              crave::NodePtr lsb(new crave::AndOpr(cnt, new crave::Constant(1u, 32u, false)));
              return crave::NodePtr(new crave::EqualOpr(lsb, new crave::Constant(0u, 32u, false)));
            }
          }
          return op;
        } else if constexpr (std::is_same_v<T, ir::CBinaryExpr>) {
          SVPP_ASSIGN_OR_RETURN(crave::NodePtr lhs, LowerConstraintExpr(lc, *node.lhs));
          SVPP_ASSIGN_OR_RETURN(crave::NodePtr rhs, LowerConstraintExpr(lc, *node.rhs));
          switch (node.op) {
            case ir::CBinaryOp::kAdd:
              return crave::NodePtr(new crave::PlusOpr(lhs, rhs));
            case ir::CBinaryOp::kSub:
              return crave::NodePtr(new crave::MinusOpr(lhs, rhs));
            case ir::CBinaryOp::kMul:
              return crave::NodePtr(new crave::MultipliesOpr(lhs, rhs));
            case ir::CBinaryOp::kDiv:
              return crave::NodePtr(new crave::DevideOpr(lhs, rhs));
            case ir::CBinaryOp::kMod:
              return crave::NodePtr(new crave::ModuloOpr(lhs, rhs));
            case ir::CBinaryOp::kBitAnd:
              return crave::NodePtr(new crave::AndOpr(lhs, rhs));
            case ir::CBinaryOp::kBitOr:
              return crave::NodePtr(new crave::OrOpr(lhs, rhs));
            case ir::CBinaryOp::kBitXor:
              return crave::NodePtr(new crave::XorOpr(lhs, rhs));
            case ir::CBinaryOp::kBitXnor:
              return crave::NodePtr(new crave::ComplementOpr(new crave::XorOpr(lhs, rhs)));
            case ir::CBinaryOp::kLogAnd:
              return crave::NodePtr(new crave::LogicalAndOpr(lhs, rhs));
            case ir::CBinaryOp::kLogOr:
              return crave::NodePtr(new crave::LogicalOrOpr(lhs, rhs));
            case ir::CBinaryOp::kImplies:
              return crave::NodePtr(new crave::LogicalOrOpr(new crave::NotOpr(lhs), rhs));
            case ir::CBinaryOp::kIff:
              return crave::NodePtr(new crave::LogicalIffOpr(lhs, rhs));
            case ir::CBinaryOp::kEq:
              return crave::NodePtr(new crave::EqualOpr(lhs, rhs));
            case ir::CBinaryOp::kNeq:
              return crave::NodePtr(new crave::NotEqualOpr(lhs, rhs));
            case ir::CBinaryOp::kLt:
              return crave::NodePtr(new crave::LessOpr(lhs, rhs));
            case ir::CBinaryOp::kLe:
              return crave::NodePtr(new crave::LessEqualOpr(lhs, rhs));
            case ir::CBinaryOp::kGt:
              return crave::NodePtr(new crave::GreaterOpr(lhs, rhs));
            case ir::CBinaryOp::kGe:
              return crave::NodePtr(new crave::GreaterEqualOpr(lhs, rhs));
            case ir::CBinaryOp::kShl:
            case ir::CBinaryOp::kAShl:
              return crave::NodePtr(new crave::ShiftLeftOpr(lhs, rhs));
            case ir::CBinaryOp::kShr: {
              // Logical shift right is always zero-filling (unsigned LHS via Bitslice).
              const unsigned lw = crave::expr_width_ir_node(*lhs, true);
              if (crave::expr_signed_ir_node(*lhs, true) && lw > 0u) {
                lhs = crave::NodePtr(new crave::Bitslice(lhs, static_cast<int>(lw - 1u), 0));
              }
              return crave::NodePtr(new crave::ShiftRightOpr(lhs, rhs));
            }
            case ir::CBinaryOp::kAShr:
              return crave::NodePtr(new crave::ShiftRightOpr(lhs, rhs));
          }
          return lhs;
        } else if constexpr (std::is_same_v<T, ir::CTernaryExpr>) {
          SVPP_ASSIGN_OR_RETURN(crave::NodePtr c, LowerConstraintExpr(lc, *node.cond));
          SVPP_ASSIGN_OR_RETURN(crave::NodePtr t, LowerConstraintExpr(lc, *node.then_expr));
          SVPP_ASSIGN_OR_RETURN(crave::NodePtr e, LowerConstraintExpr(lc, *node.else_expr));
          return crave::NodePtr(new crave::IfThenElse(c, t, e));
        } else if constexpr (std::is_same_v<T, ir::CSliceExpr>) {
          SVPP_ASSIGN_OR_RETURN(crave::NodePtr base, LowerConstraintExpr(lc, *node.base));
          return crave::NodePtr(
              new crave::Bitslice(base, static_cast<int>(node.msb), static_cast<int>(node.lsb)));
        } else if constexpr (std::is_same_v<T, ir::CCastExpr>) {
          SVPP_ASSIGN_OR_RETURN(crave::NodePtr op, LowerConstraintExpr(lc, *node.operand));
          const unsigned ow = crave::expr_width_ir_node(*op, true);
          if (node.target_width > 0u) {
            if (node.target_width < ow) {
              op = crave::NodePtr(
                  new crave::Bitslice(op, static_cast<int>(node.target_width - 1u), 0));
            } else if (node.target_width > ow) {
              op = crave::NodePtr(new crave::ExtendExpression(op, node.target_width - ow));
            }
          }
          if (node.target_signed.has_value() && !*node.target_signed) {
            const unsigned cur_w = crave::expr_width_ir_node(*op, true);
            if (cur_w > 0u) {
              op = crave::NodePtr(new crave::Bitslice(op, static_cast<int>(cur_w - 1u), 0));
            }
          }
          return op;
        } else if constexpr (std::is_same_v<T, ir::CSysFuncExpr>) {
          SVPP_ASSIGN_OR_RETURN(crave::NodePtr arg, LowerConstraintExpr(lc, *node.arg));
          switch (node.kind) {
            case ir::CSysFunc::kOneHot:
              return crave::NodePtr(new crave::OneHotExpr(arg));
            case ir::CSysFunc::kOneHot0:
              return crave::NodePtr(new crave::OneHot0Expr(arg));
            case ir::CSysFunc::kCountOnes:
              return crave::NodePtr(new crave::CountOnesExpr(arg));
            case ir::CSysFunc::kClog2:
              return crave::NodePtr(new crave::Clog2Expr(arg));
            case ir::CSysFunc::kUnsigned: {
              const unsigned aw = crave::expr_width_ir_node(*arg, true);
              return aw > 0u
                         ? crave::NodePtr(new crave::Bitslice(arg, static_cast<int>(aw - 1u), 0))
                         : arg;
            }
            case ir::CSysFunc::kSigned:
              return arg;
          }
          return arg;
        } else if constexpr (std::is_same_v<T, ir::CInsideExpr>) {
          SVPP_ASSIGN_OR_RETURN(crave::NodePtr val, LowerConstraintExpr(lc, *node.value));
          crave::NodePtr acc;
          for (const ir::CInsideRange& r : node.ranges) {
            SVPP_ASSIGN_OR_RETURN(crave::NodePtr lo, LowerConstraintExpr(lc, *r.low));
            crave::NodePtr term;
            if (r.high == nullptr) {
              term = crave::NodePtr(new crave::EqualOpr(val, lo));
            } else {
              SVPP_ASSIGN_OR_RETURN(crave::NodePtr hi, LowerConstraintExpr(lc, *r.high));
              if (r.is_tol_plus_minus) {
                term = crave::NodePtr(new crave::TolPlusMinusExpr(val, lo, hi));
              } else if (r.is_tol_plus_pct) {
                term = crave::NodePtr(new crave::TolPlusPctExpr(val, lo, hi));
              } else {
                term = crave::NodePtr(new crave::RangeExpr(val, lo, hi));
              }
            }
            acc = acc ? crave::NodePtr(new crave::LogicalOrOpr(acc, term)) : term;
          }
          if (!acc) {
            return crave::NodePtr(new crave::Constant(false));
          }
          return crave::NodePtr(new crave::SelfDeterminedExpr(acc));
        }
      },
      expr.node);
}

Status EmitConstraintItem(LowerContext& lc, const std::string& bname,
                          const ir::ConstraintItem& item, const crave::NodePtr& guard,
                          bool block_soft) {
  return std::visit(
      [&](const auto& node) -> Status {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::ConstraintExprItem>) {
          if (node.is_disable_soft) {
            std::unordered_set<std::string> targets;
            if (node.expr) {
              CollectConstraintVarNames(*node.expr, targets);
            }
            for (const std::string& vname : targets) {
              if (const auto it = lc.soft_constraints_by_var.find(vname);
                  it != lc.soft_constraints_by_var.end()) {
                for (const std::string& cname : it->second) {
                  lc.cm.disableConstraint(cname);
                }
                it->second.clear();
              }
            }
            return OkStatus();
          }
          SVPP_ASSIGN_OR_RETURN(crave::NodePtr e, LowerConstraintExpr(lc, *node.expr));
          const bool soft = block_soft || node.is_soft;
          std::unordered_set<std::string> svars;
          if (soft && node.expr) {
            CollectConstraintVarNames(*node.expr, svars);
          }
          EmitConstraintNode(lc, bname, e, guard, soft, soft ? &svars : nullptr);
          return OkStatus();
        } else if constexpr (std::is_same_v<T, ir::DistConstraintItem>) {
          // Lower `x dist { v := w, [lo:hi] :/ w }` using CRAVE's distribution machinery.
          const VarInfo* target_vi = nullptr;
          if (const auto* vref = std::get_if<ir::CVarRefExpr>(&node.target->node);
              vref != nullptr && lc.vars.contains(vref->name) && lc.vars.at(vref->name).is_rand) {
            target_vi = &lc.vars.at(vref->name);
          } else if (const auto* szref = std::get_if<ir::CArraySizeExpr>(&node.target->node);
                     szref != nullptr && lc.array_size_vars != nullptr &&
                     lc.array_size_vars->contains(szref->array_name)) {
            target_vi = &lc.array_size_vars->at(szref->array_name);
          }
          if (target_vi == nullptr || guard) {
            // Fallback when target is a state var or under a conditional guard:
            // enforce membership in the non-zero-weight ranges.
            SVPP_ASSIGN_OR_RETURN(crave::NodePtr tgt, LowerConstraintExpr(lc, *node.target));
            crave::NodePtr any_range;
            for (const ir::DistItemIR& di : node.items) {
              const int64_t wval =
                  TryEvalConstI64(*di.weight, lc.req.state_values, lc.iter_env, lc.array_sizes)
                      .value_or(1);
              if (wval <= 0) {
                continue;
              }
              SVPP_ASSIGN_OR_RETURN(crave::NodePtr lo, LowerConstraintExpr(lc, *di.low));
              crave::NodePtr rnode;
              if (di.high == nullptr) {
                rnode = crave::NodePtr(new crave::EqualOpr(tgt, lo));
              } else {
                SVPP_ASSIGN_OR_RETURN(crave::NodePtr hi, LowerConstraintExpr(lc, *di.high));
                rnode = crave::NodePtr(new crave::RangeExpr(tgt, lo, hi));
              }
              any_range =
                  any_range ? crave::NodePtr(new crave::LogicalOrOpr(any_range, rnode)) : rnode;
            }
            const bool soft = block_soft || node.is_soft;
            std::unordered_set<std::string> svars;
            if (soft && node.target) {
              CollectConstraintVarNames(*node.target, svars);
            }
            EmitConstraintNode(lc, bname,
                               any_range ? any_range : crave::NodePtr(new crave::Constant(false)),
                               guard, soft, soft ? &svars : nullptr);
            return OkStatus();
          }

          const VarInfo& vi = *target_vi;
          crave::distribution<int64_t> sdist;
          crave::distribution<uint64_t> udist;
          bool has_nonzero = false;
          crave::NodePtr in_ranges;

          for (const ir::DistItemIR& di : node.items) {
            const auto lo_opt =
                TryEvalConstI64(*di.low, lc.req.state_values, lc.iter_env, lc.array_sizes);
            const auto hi_opt = di.high != nullptr ? TryEvalConstI64(*di.high, lc.req.state_values,
                                                                     lc.iter_env, lc.array_sizes)
                                                   : lo_opt;
            const auto w_opt =
                TryEvalConstI64(*di.weight, lc.req.state_values, lc.iter_env, lc.array_sizes);
            if (!lo_opt.has_value() || !hi_opt.has_value() || !w_opt.has_value()) {
              return std::unexpected(Error::Make(
                  ErrorCode::kRuntime,
                  "dist range bounds and weights must evaluate to compile/state constants",
                  item.loc));
            }
            if (*w_opt < 0) {
              return std::unexpected(
                  Error::Make(ErrorCode::kRuntime, "negative weight in dist constraint", item.loc));
            }
            const auto w_u64 = static_cast<uint64_t>(*w_opt);
            const crave::dist_weight_kind wk = (di.kind == ir::DistWeightKind::kPerRange)
                                                   ? crave::dist_weight_kind::per_range
                                                   : crave::dist_weight_kind::per_value;
            if (w_u64 > 0u) {
              has_nonzero = true;
              if (vi.is_signed) {
                const int64_t lo = std::min(*lo_opt, *hi_opt);
                const int64_t hi = std::max(*lo_opt, *hi_opt);
                sdist(crave::weighted_range<int64_t>(lo, hi, w_u64, wk));
                crave::NodePtr rn =
                    (lo == hi)
                        ? crave::NodePtr(new crave::EqualOpr(
                              vi.node,
                              new crave::Constant(static_cast<uint64_t>(lo), vi.width, true)))
                        : crave::NodePtr(new crave::RangeExpr(
                              vi.node,
                              new crave::Constant(static_cast<uint64_t>(lo), vi.width, true),
                              new crave::Constant(static_cast<uint64_t>(hi), vi.width, true)));
                in_ranges = in_ranges ? crave::NodePtr(new crave::LogicalOrOpr(in_ranges, rn)) : rn;
              } else {
                const uint64_t mask = MaskForWidth(vi.width);
                const uint64_t lo_u = static_cast<uint64_t>(*lo_opt) & mask;
                const uint64_t hi_u = static_cast<uint64_t>(*hi_opt) & mask;
                const uint64_t lo = std::min(lo_u, hi_u);
                const uint64_t hi = std::max(lo_u, hi_u);
                udist(crave::weighted_range<uint64_t>(lo, hi, w_u64, wk));
                crave::NodePtr rn = (lo == hi)
                                        ? crave::NodePtr(new crave::EqualOpr(
                                              vi.node, new crave::Constant(lo, vi.width, false)))
                                        : crave::NodePtr(new crave::RangeExpr(
                                              vi.node, new crave::Constant(lo, vi.width, false),
                                              new crave::Constant(hi, vi.width, false)));
                in_ranges = in_ranges ? crave::NodePtr(new crave::LogicalOrOpr(in_ranges, rn)) : rn;
              }
            }
          }

          if (!has_nonzero) {
            EmitConstraintNode(lc, bname, crave::NodePtr(new crave::Constant(false)), guard,
                               block_soft || node.is_soft);
            return OkStatus();
          }

          // Register `DynamicDistRefExpr` into `vcon` using CRAVE's exact Context protocol!
          const int tmp_id = lc.AllocLocalVarId();
          crave::NodePtr tmp_var =
              lc.ctx.new_var(static_cast<unsigned>(tmp_id), vi.width, vi.is_signed);
          auto ref_expr = std::make_shared<DynamicDistRefExpr>(std::move(sdist), std::move(udist),
                                                               vi.width, vi.is_signed, tmp_var);
          lc.vcon.dist_references.emplace_back(tmp_id, std::move(ref_expr));
          lc.vcon.user_dist_references.insert(tmp_id);
          lc.vcon.dist_ref_to_var_map[tmp_id] = vi.id;

          crave::NodePtr bind_eq(new crave::EqualOpr(vi.node, tmp_var));
          crave::NodePtr dist_node =
              in_ranges ? crave::NodePtr(new crave::LogicalAndOpr(bind_eq, in_ranges)) : bind_eq;
          const bool soft = block_soft || node.is_soft;
          std::unordered_set<std::string> svars;
          if (soft && node.target) {
            CollectConstraintVarNames(*node.target, svars);
          }
          EmitConstraintNode(lc, bname, dist_node, guard, soft, soft ? &svars : nullptr);
          return OkStatus();
        } else if constexpr (std::is_same_v<T, ir::SolveOrderItem>) {
          for (const std::string& bname_var : node.before) {
            const auto bit = lc.vars.find(bname_var);
            if (bit == lc.vars.end() || !bit->second.is_rand) {
              continue;
            }
            for (const std::string& aname_var : node.after) {
              const auto ait = lc.vars.find(aname_var);
              if (ait == lc.vars.end() || !ait->second.is_rand) {
                continue;
              }
              if (bit->second.id != ait->second.id) {
                lc.solve_order.add(bit->second.id, ait->second.id);
              }
            }
          }
          return OkStatus();
        } else if constexpr (std::is_same_v<T, ir::ImplicationConstraintItem>) {
          SVPP_ASSIGN_OR_RETURN(crave::NodePtr cond, LowerConstraintExpr(lc, *node.cond));
          crave::NodePtr combined =
              guard ? crave::NodePtr(new crave::LogicalAndOpr(guard, cond)) : cond;
          for (const ir::ConstraintItem& sub : node.body) {
            SVPP_RETURN_IF_ERROR(EmitConstraintItem(lc, bname, sub, combined, block_soft));
          }
          return OkStatus();
        } else if constexpr (std::is_same_v<T, ir::IfElseConstraintItem>) {
          SVPP_ASSIGN_OR_RETURN(crave::NodePtr cond, LowerConstraintExpr(lc, *node.cond));
          crave::NodePtr then_g =
              guard ? crave::NodePtr(new crave::LogicalAndOpr(guard, cond)) : cond;
          for (const ir::ConstraintItem& sub : node.then_body) {
            SVPP_RETURN_IF_ERROR(EmitConstraintItem(lc, bname, sub, then_g, block_soft));
          }
          if (!node.else_body.empty()) {
            crave::NodePtr not_c(new crave::NotOpr(cond));
            crave::NodePtr else_g =
                guard ? crave::NodePtr(new crave::LogicalAndOpr(guard, not_c)) : not_c;
            for (const ir::ConstraintItem& sub : node.else_body) {
              SVPP_RETURN_IF_ERROR(EmitConstraintItem(lc, bname, sub, else_g, block_soft));
            }
          }
          return OkStatus();
        } else if constexpr (std::is_same_v<T, ir::UniqueConstraintItem>) {
          std::vector<crave::NodePtr> elems;
          for (const ir::ConstraintExprPtr& t : node.targets) {
            if (const auto* vr = std::get_if<ir::CVarRefExpr>(&t->node);
                vr != nullptr && lc.array_elem_names.contains(vr->name)) {
              for (const std::string& en : lc.array_elem_names.at(vr->name)) {
                elems.push_back(lc.vars.at(en).node);
              }
            } else {
              SVPP_ASSIGN_OR_RETURN(crave::NodePtr enode, LowerConstraintExpr(lc, *t));
              elems.push_back(std::move(enode));
            }
          }
          for (size_t a = 0; a < elems.size(); ++a) {
            for (size_t b = a + 1u; b < elems.size(); ++b) {
              crave::NodePtr neq(new crave::NotEqualOpr(elems[a], elems[b]));
              EmitConstraintNode(lc, bname, neq, guard, block_soft);
            }
          }
          return OkStatus();
        } else if constexpr (std::is_same_v<T, ir::ForeachConstraintItem>) {
          const size_t sz =
              lc.array_sizes.contains(node.array_name) ? lc.array_sizes.at(node.array_name) : 0u;
          const auto saved = lc.iter_env;
          for (size_t i = 0; i < sz; ++i) {
            lc.iter_env[node.iter_var] = static_cast<int64_t>(i);
            for (const ir::ConstraintItem& sub : node.body) {
              SVPP_RETURN_IF_ERROR(EmitConstraintItem(lc, bname, sub, guard, block_soft));
            }
          }
          lc.iter_env = saved;
          return OkStatus();
        }
      },
      item.node);
}

}  // namespace svpp::crave_adapter::detail
