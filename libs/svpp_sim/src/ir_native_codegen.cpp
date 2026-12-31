// =============================================================================
// svpp_sim/src/ir_native_codegen.cpp — Native Fused C++20 4-State/2-State Tier,
// Shared-Template Process Emission & Standalone C/DPI-C Library Export
// =============================================================================

/// @file ir_native_codegen.cpp
/// @brief Native fused C++20 4-state/2-state RTL code generator and standalone C/DPI-C library
/// exporter with O(1) shared `ProcessTemplate` function emission.

#include <fmt/format.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "ir_native_codegen_internal.hpp"
#include "ir_native_runtime_templates.hpp"
#include "svpp/ir/partition.hpp"
#include "svpp/sim/ir_cache_codegen.hpp"

namespace svpp::sim {

namespace native_detail {

namespace {

struct BinaryOpMeta {
  const char* fn = "v_add";
  bool l_ctx = true;
  bool r_ctx = true;
  bool is_cmp = false;
};

[[nodiscard]] const char* UnaryOpFn(ir::IrUnaryOp op) noexcept {
  switch (op) {
    case ir::IrUnaryOp::kPlus: return "v_plus";
    case ir::IrUnaryOp::kMinus: return "v_neg";
    case ir::IrUnaryOp::kBitNot: return "v_not";
    case ir::IrUnaryOp::kLogNot: return "v_lnot";
    case ir::IrUnaryOp::kRedAnd: return "v_red_and";
    case ir::IrUnaryOp::kRedNand: return "v_red_nand";
    case ir::IrUnaryOp::kRedOr: return "v_red_or";
    case ir::IrUnaryOp::kRedNor: return "v_red_nor";
    case ir::IrUnaryOp::kRedXor: return "v_red_xor";
    case ir::IrUnaryOp::kRedXnor: return "v_red_xnor";
    default: return "v_plus";
  }
}

[[nodiscard]] BinaryOpMeta LookupBinaryOp(ir::IrBinaryOp op) noexcept {
  switch (op) {
    case ir::IrBinaryOp::kAdd: return {"v_add", true, true};
    case ir::IrBinaryOp::kSub: return {"v_sub", true, true};
    case ir::IrBinaryOp::kMul: return {"v_mul", true, true};
    case ir::IrBinaryOp::kDiv: return {"v_div", true, true};
    case ir::IrBinaryOp::kMod: return {"v_mod", true, true};
    case ir::IrBinaryOp::kBitAnd: return {"v_and", true, true};
    case ir::IrBinaryOp::kBitOr: return {"v_or", true, true};
    case ir::IrBinaryOp::kBitXor: return {"v_xor", true, true};
    case ir::IrBinaryOp::kBitXnor: return {"v_xnor", true, true};
    case ir::IrBinaryOp::kLogAnd: return {"v_land", false, false};
    case ir::IrBinaryOp::kLogOr: return {"v_lor", false, false};
    case ir::IrBinaryOp::kEq: return {"v_eq", false, false, true};
    case ir::IrBinaryOp::kNeq: return {"v_neq", false, false, true};
    case ir::IrBinaryOp::kCaseEq: return {"v_ceq", false, false, true};
    case ir::IrBinaryOp::kCaseNeq: return {"v_cneq", false, false, true};
    case ir::IrBinaryOp::kWildEq: return {"v_weq", false, false, true};
    case ir::IrBinaryOp::kWildNeq: return {"v_wneq", false, false, true};
    case ir::IrBinaryOp::kLt: return {"v_lt", false, false, true};
    case ir::IrBinaryOp::kLe: return {"v_le", false, false, true};
    case ir::IrBinaryOp::kGt: return {"v_gt", false, false, true};
    case ir::IrBinaryOp::kGe: return {"v_ge", false, false, true};
    case ir::IrBinaryOp::kShl:
    case ir::IrBinaryOp::kAShl: return {"v_shl", true, false};
    case ir::IrBinaryOp::kShr: return {"v_shr", true, false};
    case ir::IrBinaryOp::kAShr: return {"v_ashr", true, false};
    case ir::IrBinaryOp::kImplies: return {"v_implies", false, false};
    case ir::IrBinaryOp::kIff: return {"v_iff", false, false};
    default: return {"v_add", true, true};
  }
}

void EmitSliceChainResolve(const CodegenCtx& ctx, const ir::BitSliceTarget& leaf,
                           const std::string& target_w_expr, uint32_t tmp_id,
                           std::ostringstream& os, const std::string& pad) {
  std::vector<const ir::BitSliceTarget*> chain;
  for (const ir::BitSliceTarget* cur = &leaf; cur != nullptr && chain.size() < 65u;
       cur = cur->parent.get()) {
    chain.push_back(cur);
  }
  std::ranges::reverse(chain);

  os << pad << "bool _ok_" << tmp_id << " = true; int64_t _clo_" << tmp_id << " = 0LL;\n"
     << pad << "int64_t _chi_" << tmp_id << " = static_cast<int64_t>(" << target_w_expr
     << "); int64_t _base_" << tmp_id << " = 0LL; int64_t _lsb_" << tmp_id << " = 0LL;\n";

  for (size_t i = 0u; i < chain.size(); ++i) {
    const ir::BitSliceTarget* st = chain[i];
    const uint32_t sid = ctx.next_tmp++;
    if (st->lsb_expr != nullptr) {
      os << pad << "int64_t _off_" << sid << " = 0LL;\n"
         << pad << "if (_ok_" << tmp_id << ") { _off_" << sid << " = v_to_i64("
         << ctx.EmitExpr(*st->lsb_expr) << ", _ok_" << tmp_id << "); }\n";
    } else {
      os << pad << "const int64_t _off_" << sid << " = " << static_cast<int64_t>(st->lsb)
         << "LL;\n";
    }
    os << pad << "if (_ok_" << tmp_id << ") {\n"
       << pad << "  const int64_t _slo_" << sid << " = v_sat_add_i64(_base_" << tmp_id << ", _off_"
       << sid << ");\n";
    if (i + 1u < chain.size()) {
      os << pad << "  const int64_t _shi_" << sid << " = v_sat_add_i64(_slo_" << sid << ", "
         << static_cast<int64_t>(st->width) << "LL);\n"
         << pad << "  if (_slo_" << sid << " > _clo_" << tmp_id << ") _clo_" << tmp_id << " = _slo_"
         << sid << ";\n"
         << pad << "  if (_shi_" << sid << " < _chi_" << tmp_id << ") _chi_" << tmp_id << " = _shi_"
         << sid << ";\n"
         << pad << "  _base_" << tmp_id << " = _slo_" << sid << ";\n";
    } else {
      os << pad << "  _lsb_" << tmp_id << " = _slo_" << sid << ";\n";
    }
    os << pad << "}\n";
  }
}

}  // namespace

std::string CodegenCtx::EmitExpr(const ir::IrExpr& expr, uint32_t ctx_w,
                                 std::optional<bool> ctx_sg) const {
  const bool force_u = ctx_sg.has_value() && !*ctx_sg;
  return std::visit(
      [&](const auto& n) -> std::string {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, ir::ConstExpr>) {
          const uint32_t w = n.is_unsized_fill ? std::max<uint32_t>(1u, ctx_w) : n.value.Width();
          const uint64_t m = Mask64(w);
          const bool sg = (!force_u) && (!n.is_unsized_fill) && n.value.IsSigned();
          if (two_state) {
            uint64_t v = 0ULL;
            if (n.is_unsized_fill) {
              v = (n.fill_bit == Bit4::kOne) ? m : 0ULL;
            } else {
              const auto [av, bv] = Logic4ToAvalBval(n.value);
              v = (av & ~bv) & m;
            }
            return fmt::format("V2{{{}ULL, {}u, {}}}", v, w, sg ? "true" : "false");
          }
          uint64_t av = 0;
          uint64_t bv = 0;
          if (n.is_unsized_fill) {
            if (n.fill_bit == Bit4::kOne) {
              av = m;
            } else if (n.fill_bit == Bit4::kZ) {
              bv = m;
            } else if (n.fill_bit == Bit4::kX) {
              av = m;
              bv = m;
            }
          } else {
            std::tie(av, bv) = Logic4ToAvalBval(n.value);
          }
          return fmt::format("V4{{{}ULL, {}ULL, {}u, {}}}", av, bv, w, sg ? "true" : "false");
        } else if constexpr (std::is_same_v<T, ir::SignalReadExpr>) {
          if (template_mode && tmpl_plan != nullptr && ir::IsTemplateSignalSlot(n.signal)) {
            const auto it_lslot =
                tmpl_plan->slot_to_local.find(ir::TemplateSignalSlotIndex(n.signal));
            if (it_lslot == tmpl_plan->slot_to_local.end()) {
              return two_state ? "V2{0ULL, 1u, false}" : "V4{0ULL, 0ULL, 1u, false}";
            }
            const uint32_t lslot = it_lslot->second;
            const SlotTypeSpec& spec = tmpl_plan->slot_specs[lslot];
            if (spec.uniform) {
              const bool sg = !force_u && spec.is_signed;
              if (two_state) {
                return fmt::format("V2{{st->a[sig_slots[{}u]], {}u, {}}}", lslot, spec.width,
                                   sg ? "true" : "false");
              }
              return fmt::format("V4{{st->a[sig_slots[{}u]], st->b[sig_slots[{}u]], {}u, {}}}",
                                 lslot, lslot, spec.width, sg ? "true" : "false");
            }
            const std::string sg_expr =
                force_u ? std::string("false")
                        : fmt::format("(st->sig_flags[sig_slots[{}u]] & 1u) != 0u", lslot);
            if (two_state) {
              return fmt::format(
                  "V2{{st->a[sig_slots[{}u]], static_cast<uint32_t>(st->sig_width[sig_slots[{}u]]), "
                  "{}}}",
                  lslot, lslot, sg_expr);
            }
            return fmt::format(
                "V4{{st->a[sig_slots[{}u]], st->b[sig_slots[{}u]], "
                "static_cast<uint32_t>(st->sig_width[sig_slots[{}u]]), {}}}",
                lslot, lslot, lslot, sg_expr);
          }
          const SignalId rs = ir::ResolveTemplateSignal(n.signal, sig_map);
          if (!rs.IsValid() || rs.Index() >= design.signals.size()) {
            return two_state ? "V2{0ULL, 1u, false}" : "V4{0ULL, 0ULL, 1u, false}";
          }
          const size_t idx = rs.Index();
          const ir::SimSignal& s = design.signals[idx];
          const bool sg = !force_u && s.is_signed;
          if (two_state) {
            return fmt::format("V2{{st->a[{}u], {}u, {}}}", idx, s.width, sg ? "true" : "false");
          }
          return fmt::format("V4{{st->a[{}u], st->b[{}u], {}u, {}}}", idx, idx, s.width,
                             sg ? "true" : "false");
        } else if constexpr (std::is_same_v<T, ir::LocalReadExpr>) {
          return force_u ? fmt::format("v_cast(loc_{}, 0u, 0)", n.slot)
                         : fmt::format("loc_{}", n.slot);
        } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
          const bool ctx_op = (n.op == ir::IrUnaryOp::kPlus || n.op == ir::IrUnaryOp::kMinus ||
                               n.op == ir::IrUnaryOp::kBitNot);
          return fmt::format("{}({})", UnaryOpFn(n.op),
                             EmitExpr(*n.operand, ctx_op ? ctx_w : 0u,
                                      ctx_op ? ctx_sg : std::nullopt));
        } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
          const BinaryOpMeta meta = LookupBinaryOp(n.op);
          if (meta.is_cmp) {
            const NativeTypeInfo li = InferExprType(*n.lhs);
            const NativeTypeInfo ri = InferExprType(*n.rhs);
            const uint32_t cmp_w =
                (li.width_known && ri.width_known) ? std::max(li.width, ri.width) : 0u;
            const bool cmp_sg = li.is_signed && ri.is_signed;
            if (two_state) {
              if (n.op == ir::IrBinaryOp::kWildEq || n.op == ir::IrBinaryOp::kWildNeq) {
                if (const auto rc = TryEvalConst4State(*n.rhs, 0u);
                    rc.has_value() && (rc->b != 0ULL || rc->is_unsized_fill)) {
                  const std::string call = fmt::format(
                      "v_casex_c({}, {}ULL, {}ULL, {}u, {}, {})", EmitExpr(*n.lhs, cmp_w, cmp_sg),
                      rc->a, rc->b, rc->w, (rc->sg && cmp_sg) ? "true" : "false",
                      rc->is_unsized_fill ? "true" : "false");
                  return (n.op == ir::IrBinaryOp::kWildNeq) ? fmt::format("v_lnot({})", call)
                                                            : call;
                }
              } else if (n.op == ir::IrBinaryOp::kCaseEq || n.op == ir::IrBinaryOp::kCaseNeq) {
                if (const auto rc = TryEvalConst4State(*n.rhs, 0u);
                    rc.has_value() && (rc->b != 0ULL || rc->is_unsized_fill)) {
                  const std::string call = fmt::format(
                      "v_ceq_c({}, {}ULL, {}ULL, {}u, {}, {})", EmitExpr(*n.lhs, cmp_w, cmp_sg),
                      rc->a, rc->b, rc->w, (rc->sg && cmp_sg) ? "true" : "false",
                      rc->is_unsized_fill ? "true" : "false");
                  return (n.op == ir::IrBinaryOp::kCaseNeq) ? fmt::format("v_lnot({})", call)
                                                            : call;
                }
                if (const auto lc = TryEvalConst4State(*n.lhs, 0u);
                    lc.has_value() && (lc->b != 0ULL || lc->is_unsized_fill)) {
                  const std::string call = fmt::format(
                      "v_ceq_c({}, {}ULL, {}ULL, {}u, {}, {})", EmitExpr(*n.rhs, cmp_w, cmp_sg),
                      lc->a, lc->b, lc->w, (lc->sg && cmp_sg) ? "true" : "false",
                      lc->is_unsized_fill ? "true" : "false");
                  return (n.op == ir::IrBinaryOp::kCaseNeq) ? fmt::format("v_lnot({})", call)
                                                            : call;
                }
              }
            }
            return fmt::format("{}({}, {}, 0u)", meta.fn, EmitExpr(*n.lhs, cmp_w, cmp_sg),
                               EmitExpr(*n.rhs, cmp_w, cmp_sg));
          }
          if (meta.l_ctx && meta.r_ctx) {
            const NativeTypeInfo li = InferExprType(*n.lhs);
            const NativeTypeInfo ri = InferExprType(*n.rhs);
            const uint32_t eff_w =
                (li.width_known && ri.width_known) ? std::max({ctx_w, li.width, ri.width}) : ctx_w;
            const bool op_sg = force_u ? false : (li.is_signed && ri.is_signed);
            return fmt::format("{}({}, {}, {}u)", meta.fn, EmitExpr(*n.lhs, eff_w, op_sg),
                               EmitExpr(*n.rhs, eff_w, op_sg), eff_w);
          }
          const std::string l =
              EmitExpr(*n.lhs, meta.l_ctx ? ctx_w : 0u, meta.l_ctx ? ctx_sg : std::nullopt);
          const std::string r = EmitExpr(*n.rhs, 0u, std::nullopt);
          return fmt::format("{}({}, {}, {}u)", meta.fn, l, r, ctx_w);
        } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
          const NativeTypeInfo ti = InferExprType(*n.then_expr);
          const NativeTypeInfo ei = InferExprType(*n.else_expr);
          const uint32_t eff_w =
              (ti.width_known && ei.width_known) ? std::max({ctx_w, ti.width, ei.width}) : ctx_w;
          const bool op_sg = force_u ? false : (ti.is_signed && ei.is_signed);
          return fmt::format("v_ternary({}, {}, {}, {}u)", EmitExpr(*n.cond),
                             EmitExpr(*n.then_expr, eff_w, op_sg),
                             EmitExpr(*n.else_expr, eff_w, op_sg), eff_w);
        } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
          std::string base_call = fmt::format(
              "v_slice({}, {}, {}u, {}, {}, {}, {}, {})", EmitExpr(*n.base), EmitExpr(*n.lsb_expr),
              n.width, n.base_lsb, n.base_descending ? "true" : "false",
              n.raw_zero_based ? "true" : "false", n.index_offset, n.four_state ? "true" : "false");
          return (!force_u && n.result_signed) ? fmt::format("v_cast({}, {}u, 1)", base_call, n.width)
                                               : base_call;
        } else if constexpr (std::is_same_v<T, ir::ConcatIrExpr>) {
          std::string acc = two_state ? "V2{0ULL, 0u, false}" : "V4{0ULL, 0ULL, 0u, false}";
          for (const auto& p : n.parts) {
            acc = fmt::format("v_concat({}, {})", acc, EmitExpr(*p));
          }
          return acc;
        } else if constexpr (std::is_same_v<T, ir::ReplicateIrExpr>) {
          std::string acc = two_state ? "V2{0ULL, 0u, false}" : "V4{0ULL, 0ULL, 0u, false}";
          for (const auto& p : n.parts) {
            acc = fmt::format("v_concat({}, {})", acc, EmitExpr(*p));
          }
          return fmt::format("v_replicate({}, {}u)", acc, n.count);
        } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
          const std::string inner =
              EmitExpr(*n.operand, n.self_determined_operand ? 0u : n.target_width);
          const std::string sg_str =
              force_u ? "0" : (n.target_signed.has_value() ? (*n.target_signed ? "1" : "0") : "-1");
          return fmt::format("v_cast_ex({}, {}u, {}, {})", inner, n.target_width, sg_str,
                             n.to_two_state ? "true" : "false");
        } else {
          return two_state ? "V2{0ULL, 1u, false}" : "V4{0ULL, 0ULL, 1u, false}";
        }
      },
      expr.node);
}

void CodegenCtx::EmitSignalWrite(SignalId raw_sig, const ir::BitSliceTarget* slice,
                                 const std::string& rhs_expr, bool non_blocking,
                                 std::ostringstream& os, uint32_t indent) const {
  const std::string pad(static_cast<size_t>(indent) * 2u, ' ');
  const uint32_t tid = next_tmp++;
  const bool use_nba = in_ff && non_blocking;
  const char* arr_a = use_nba ? "st->nba_a" : "st->a";
  const char* arr_b = use_nba ? "st->nba_b" : "st->b";

  std::string idx_expr;
  std::string w_expr;
  std::string sg_expr;
  std::string fs_expr;

  if (template_mode && tmpl_plan != nullptr && ir::IsTemplateSignalSlot(raw_sig)) {
    const auto it_lslot = tmpl_plan->slot_to_local.find(ir::TemplateSignalSlotIndex(raw_sig));
    if (it_lslot == tmpl_plan->slot_to_local.end()) {
      return;
    }
    const uint32_t lslot = it_lslot->second;
    const SlotTypeSpec& spec = tmpl_plan->slot_specs[lslot];
    idx_expr = fmt::format("sig_slots[{}u]", lslot);
    if (spec.uniform) {
      w_expr = fmt::format("{}u", spec.width);
      sg_expr = spec.is_signed ? "true" : "false";
      fs_expr = spec.four_state ? "true" : "false";
    } else {
      w_expr = fmt::format("static_cast<uint32_t>(st->sig_width[_s_{}])", tid);
      sg_expr = fmt::format("((st->sig_flags[_s_{}] & 1u) != 0u)", tid);
      fs_expr = fmt::format("((st->sig_flags[_s_{}] & 2u) != 0u)", tid);
    }
  } else {
    const SignalId rs = ir::ResolveTemplateSignal(raw_sig, sig_map);
    if (!rs.IsValid() || rs.Index() >= design.signals.size()) {
      return;
    }
    const ir::SimSignal& s = design.signals[rs.Index()];
    idx_expr = fmt::format("{}u", rs.Index());
    w_expr = fmt::format("{}u", s.width);
    sg_expr = s.is_signed ? "true" : "false";
    fs_expr = s.four_state ? "true" : "false";
  }

  os << pad << "{\n" << pad << "  const uint32_t _s_" << tid << " = " << idx_expr << ";\n";
  if (slice == nullptr) {
    os << pad << "  const auto _v_" << tid << " = v_assign(" << rhs_expr << ", " << w_expr << ", "
       << sg_expr << ", " << fs_expr << ");\n"
       << pad << "  " << arr_a << "[_s_" << tid << "] = _v_" << tid << ".a;\n";
    if (!two_state) {
      os << pad << "  " << arr_b << "[_s_" << tid << "] = _v_" << tid << ".b;\n";
    }
    if (use_nba) {
      os << pad << "  st->nba_dirty[_s_" << tid << "] = 1u;\n";
    }
    os << pad << "}\n";
    return;
  }

  os << pad << "  const uint32_t _w_" << tid << " = " << w_expr << "; const bool _sg_" << tid
     << " = " << sg_expr << "; const bool _fs_" << tid << " = " << fs_expr << ";\n";

  const bool simple_const = (slice->parent == nullptr && slice->lsb_expr == nullptr);
  const std::string inner_pad = pad + (simple_const ? "  " : "    ");
  if (!simple_const) {
    EmitSliceChainResolve(*this, *slice, fmt::format("_w_{}", tid), tid, os, pad + "  ");
    os << pad << "  if (_ok_" << tid << ") {\n";
  }

  if (two_state) {
    const std::string cur_a =
        use_nba ? fmt::format("st->nba_dirty[_s_{}] ? st->nba_a[_s_{}] : st->a[_s_{}]", tid, tid, tid)
                : fmt::format("st->a[_s_{}]", tid);
    os << inner_pad << "const V2 _cur_" << tid << "{" << cur_a << ", _w_" << tid << ", _sg_" << tid
       << "};\n";
  } else {
    const std::string cur_a =
        use_nba ? fmt::format("st->nba_dirty[_s_{}] ? st->nba_a[_s_{}] : st->a[_s_{}]", tid, tid, tid)
                : fmt::format("st->a[_s_{}]", tid);
    const std::string cur_b =
        use_nba ? fmt::format("st->nba_dirty[_s_{}] ? st->nba_b[_s_{}] : st->b[_s_{}]", tid, tid, tid)
                : fmt::format("st->b[_s_{}]", tid);
    os << inner_pad << "const V4 _cur_" << tid << "{" << cur_a << ", " << cur_b << ", _w_" << tid
       << ", _sg_" << tid << "};\n";
  }

  if (simple_const) {
    os << inner_pad << "const auto _v_" << tid << " = v_slice_write(_cur_" << tid << ", "
       << rhs_expr << ", " << static_cast<int64_t>(slice->lsb) << "LL, " << slice->width
       << "u, 0LL, static_cast<int64_t>(_w_" << tid << "), _fs_" << tid << ");\n";
  } else {
    os << inner_pad << "const auto _v_" << tid << " = v_slice_write(_cur_" << tid << ", "
       << rhs_expr << ", _lsb_" << tid << ", " << slice->width << "u, _clo_" << tid << ", _chi_"
       << tid << ", _fs_" << tid << ");\n";
  }
  os << inner_pad << arr_a << "[_s_" << tid << "] = _v_" << tid << ".a;\n";
  if (!two_state) {
    os << inner_pad << arr_b << "[_s_" << tid << "] = _v_" << tid << ".b;\n";
  }
  if (use_nba) {
    os << inner_pad << "st->nba_dirty[_s_" << tid << "] = 1u;\n";
  }
  if (!simple_const) {
    os << pad << "  }\n";
  }
  os << pad << "}\n";
}

void CodegenCtx::EmitLvalWrite(const ir::IrLvalue& lv, const std::string& rhs_expr,
                               bool non_blocking, std::ostringstream& os, uint32_t indent) const {
  const std::string pad(static_cast<size_t>(indent) * 2u, ' ');
  if (const auto* sl = std::get_if<ir::SignalLval>(&lv.target); sl != nullptr) {
    EmitSignalWrite(sl->signal, sl->slice.get(), rhs_expr, non_blocking, os, indent);
  } else if (const auto* ll = std::get_if<ir::LocalLval>(&lv.target); ll != nullptr) {
    if (!ll->slice.has_value()) {
      os << pad << "loc_" << ll->slot << " = v_assign(" << rhs_expr << ", " << ll->width << "u, "
         << (ll->is_signed ? "true" : "false") << ", " << (ll->four_state ? "true" : "false")
         << ");\n";
    } else {
      const uint32_t tid = next_tmp++;
      const ir::BitSliceTarget* sl_ptr = ll->slice.get();
      if (sl_ptr->parent == nullptr && sl_ptr->lsb_expr == nullptr) {
        os << pad << "loc_" << ll->slot << " = v_slice_write(loc_" << ll->slot << ", " << rhs_expr
           << ", " << static_cast<int64_t>(sl_ptr->lsb) << "LL, " << sl_ptr->width << "u, 0LL, "
           << static_cast<int64_t>(ll->width) << "LL, " << (ll->four_state ? "true" : "false")
           << ");\n";
      } else {
        os << pad << "{\n";
        EmitSliceChainResolve(*this, *sl_ptr, fmt::format("{}u", ll->width), tid, os, pad + "  ");
        os << pad << "  if (_ok_" << tid << ") { loc_" << ll->slot << " = v_slice_write(loc_"
           << ll->slot << ", " << rhs_expr << ", _lsb_" << tid << ", " << sl_ptr->width
           << "u, _clo_" << tid << ", _chi_" << tid << ", " << (ll->four_state ? "true" : "false")
           << "); }\n"
           << pad << "}\n";
      }
    }
  } else if (const auto* cl = std::get_if<ir::ConcatLval>(&lv.target); cl != nullptr) {
    const uint32_t tid = next_tmp++;
    os << pad << "{\n"
       << pad << "  const auto _cat_" << tid << " = v_resize(" << rhs_expr << ", " << lv.width
       << "u, false);\n";
    uint32_t cursor = lv.width;
    for (const ir::IrLvalue& part : cl->parts) {
      if (cursor < part.width) {
        break;
      }
      cursor -= part.width;
      const std::string piece = fmt::format("v_extract_concat(_cat_{}, {}u, {}u, {})", tid, cursor,
                                            part.width, part.is_signed ? "true" : "false");
      EmitLvalWrite(part, piece, non_blocking, os, indent + 1u);
    }
    os << pad << "}\n";
  }
}

void CodegenCtx::EmitStmt(const ir::IrStmt* stmt, std::ostringstream& os, uint32_t indent) const {
  if (stmt == nullptr) {
    return;
  }
  const std::string pad(static_cast<size_t>(indent) * 2u, ' ');
  std::visit(
      [&](const auto& n) {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, ir::NopStmt>) {
          return;
        } else if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          for (const auto& s : n.stmts) {
            EmitStmt(s.get(), os, indent);
          }
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          os << pad << "if (v_is_true(" << EmitExpr(*n.cond) << ")) {\n";
          EmitStmt(n.then_branch.get(), os, indent + 1u);
          if (n.else_branch != nullptr) {
            os << pad << "} else {\n";
            EmitStmt(n.else_branch.get(), os, indent + 1u);
          }
          os << pad << "}\n";
        } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          const uint32_t tid = next_tmp++;
          const NativeTypeInfo sel_ti = InferExprType(*n.selector);
          uint32_t case_w = sel_ti.width;
          bool all_signed = sel_ti.is_signed;
          bool all_w_known = sel_ti.width_known;
          for (const auto& it : n.items) {
            if (it.is_default) {
              continue;
            }
            for (const auto& pat : it.patterns) {
              const NativeTypeInfo pi = InferExprType(*pat);
              case_w = std::max(case_w, pi.width);
              all_signed = all_signed && pi.is_signed;
              all_w_known = all_w_known && pi.width_known;
            }
          }
          const uint32_t eff_w = all_w_known ? case_w : 0u;
          const std::string sel_raw = EmitExpr(*n.selector, eff_w, all_signed);
          const std::string sel_init =
              all_w_known
                  ? fmt::format("v_resize({}, {}u, {})", sel_raw, case_w,
                                all_signed ? "true" : "false")
                  : (all_signed ? sel_raw : fmt::format("v_cast({}, 0u, 0)", sel_raw));
          os << pad << "{\n" << pad << "  const auto _sel_" << tid << " = " << sel_init << ";\n";
          bool first = true;
          const ir::CaseIrItem* def_item = nullptr;
          const char* cmp = (n.kind == ir::IrCaseKind::kCasez)
                                ? "v_casez_eq"
                                : ((n.kind == ir::IrCaseKind::kCasex) ? "v_casex_eq" : "v_ceq");
          for (const auto& it : n.items) {
            if (it.is_default) {
              def_item = &it;
              continue;
            }
            os << pad << (first ? "  if (" : "  } else if (");
            first = false;
            for (size_t i = 0u; i < it.patterns.size(); ++i) {
              if (i > 0u) {
                os << " || ";
              }
              if (two_state) {
                if (const auto pc = TryEvalConst4State(*it.patterns[i], 0u);
                    pc.has_value() && (pc->b != 0ULL || pc->is_unsized_fill)) {
                  const char* ccmp =
                      (n.kind == ir::IrCaseKind::kCasez)
                          ? "v_casez_c"
                          : ((n.kind == ir::IrCaseKind::kCasex) ? "v_casex_c" : "v_ceq_c");
                  os << "v_is_true(" << ccmp << "(_sel_" << tid << ", " << pc->a << "ULL, "
                     << pc->b << "ULL, " << pc->w << "u, "
                     << ((pc->sg && all_signed) ? "true" : "false") << ", "
                     << (pc->is_unsized_fill ? "true" : "false") << "))";
                  continue;
                }
              }
              const std::string pat_raw = EmitExpr(*it.patterns[i], eff_w, all_signed);
              const std::string pat_cmp =
                  all_w_known
                      ? fmt::format("v_resize({}, {}u, {})", pat_raw, case_w,
                                    all_signed ? "true" : "false")
                      : (all_signed ? pat_raw : fmt::format("v_cast({}, 0u, 0)", pat_raw));
              os << "v_is_true(" << cmp << "(_sel_" << tid << ", " << pat_cmp << ", 0u))";
            }
            os << ") {\n";
            EmitStmt(it.body.get(), os, indent + 2u);
          }
          if (def_item != nullptr) {
            if (!first) {
              os << pad << "  } else {\n";
              EmitStmt(def_item->body.get(), os, indent + 2u);
              os << pad << "  }\n";
            } else {
              EmitStmt(def_item->body.get(), os, indent + 1u);
            }
          } else if (!first) {
            os << pad << "  }\n";
          }
          os << pad << "}\n";
        } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
          const uint32_t tid = next_tmp++;
          os << pad << "{\n";
          for (const auto& init_s : n.init) {
            EmitStmt(init_s.get(), os, indent + 1u);
          }
          os << pad << "  bool _first_" << tid << " = true;\n"
             << pad << "  for (;;) {\n"
             << pad << "    if (!_first_" << tid << ") {\n";
          for (const auto& step_s : n.step) {
            EmitStmt(step_s.get(), os, indent + 3u);
          }
          os << pad << "    }\n" << pad << "    _first_" << tid << " = false;\n";
          if (n.cond != nullptr) {
            os << pad << "    if (!v_is_true(" << EmitExpr(*n.cond) << ")) break;\n";
          }
          EmitStmt(n.body.get(), os, indent + 2u);
          os << pad << "  }\n" << pad << "}\n";
        } else if constexpr (std::is_same_v<T, ir::BreakIrStmt>) {
          os << pad << "break;\n";
        } else if constexpr (std::is_same_v<T, ir::ContinueIrStmt>) {
          os << pad << "continue;\n";
        } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
          EmitLvalWrite(n.lhs, EmitExpr(*n.rhs, n.lhs.width), n.non_blocking, os, indent);
        }
      },
      stmt->node);
}

}  // namespace native_detail

bool CanSpecializeDesignTwoState(const ir::SimDesign& design) noexcept {
  const ir::PartitionPlan plan = ir::BuildPartitionPlan(design, 1u);
  if (plan.design_has_procedural_force) {
    return false;
  }
  for (const ir::SimSignal& s : design.signals) {
    if (s.hvl_kind != ir::HvlKind::kNone || s.is_real || s.four_state || s.width > 64u) {
      return false;
    }
    if (s.backing_net.IsValid() && s.backing_net.Index() < design.nets.size()) {
      const ir::SimNet& net = design.nets[s.backing_net.Index()];
      if (net.drivers.size() > 1u || net.kind != NetKind::kWire) {
        return false;
      }
    }
  }
  return !design.signals.empty();
}

Result<NativeExportArtifacts> EmitNativeFusedModel(const ir::SimDesign& design,
                                                   const std::filesystem::path& output_dir,
                                                   const NativeCodegenOptions& opts) {
  std::error_code ec;
  std::filesystem::create_directories(output_dir, ec);
  if (ec) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed creating dir '{}'", output_dir.string())));
  }

  const bool proved_2s = CanSpecializeDesignTwoState(design);
  const bool emit_2s = (opts.mode == NativeCodegenMode::kFused2State);
  const std::string& pfx = opts.model_prefix;
  const std::filesystem::path hdr_path = output_dir / (pfx + ".h");
  const std::filesystem::path src_path = output_dir / (pfx + ".cpp");

  const native_detail::NativeTemplateAnalysis tmpl_analysis =
      native_detail::AnalyzeProcessTemplates(design);

  // 1. Standalone C99 ABI header (zero svpp header dependency).
  std::ostringstream hdr;
  hdr << "#pragma once\n#include <stdint.h>\n#ifdef __cplusplus\nextern \"C\" {\n#endif\n"
      << "typedef struct " << pfx << "_state " << pfx << "_t;\n"
      << pfx << "_t* " << pfx << "_create(void);\n"
      << "void " << pfx << "_reset(" << pfx << "_t* m);\n"
      << "void " << pfx << "_set_u64(" << pfx << "_t* m, uint32_t idx, uint64_t val);\n"
      << "void " << pfx << "_set_4state(" << pfx
      << "_t* m, uint32_t idx, uint64_t aval, uint64_t bval);\n"
      << "void " << pfx << "_eval(" << pfx << "_t* m);\n"
      << "void " << pfx << "_step(" << pfx << "_t* m);\n"
      << "uint64_t " << pfx << "_get_u64(const " << pfx << "_t* m, uint32_t idx);\n"
      << "void " << pfx << "_get_4state(const " << pfx
      << "_t* m, uint32_t idx, uint64_t* aval, uint64_t* bval);\n"
      << "uint32_t " << pfx << "_signal_count(const " << pfx << "_t* m);\n"
      << "const char* " << pfx << "_signal_name(const " << pfx << "_t* m, uint32_t idx);\n"
      << "int " << pfx << "_is_two_state(const " << pfx << "_t* m);\n"
      << "void " << pfx << "_destroy(" << pfx << "_t* m);\n"
      << "#ifdef __cplusplus\n}\n#endif\n";

  // 2. Standalone fused C++20 implementation.
  std::ostringstream src;
  src << "#include \"" << hdr_path.filename().string() << "\"\n"
      << native_detail::kNativeRuntimeCommon
      << (emit_2s ? native_detail::kNativeRuntime2State : native_detail::kNativeRuntime4State)
      << native_detail::kNativeRuntimeStateView
      << (emit_2s ? native_detail::kNativeRuntimeExt2State
                  : native_detail::kNativeRuntimeExt4State);

  const size_t nsig = std::max<size_t>(1u, design.signals.size());
  const uint32_t max_eval_iters =
      std::max<uint32_t>(64u, std::min<uint32_t>(4096u, static_cast<uint32_t>(nsig) + 16u));

  src << "\nstruct " << pfx << "_state {\n"
      << "  uint64_t a[" << nsig << "]{}; uint64_t b[" << nsig << "]{};\n"
      << "  uint64_t prev_a[" << nsig << "]{}; uint64_t prev_b[" << nsig << "]{};\n"
      << "  uint64_t next_a[" << nsig << "]{}; uint64_t next_b[" << nsig << "]{};\n"
      << "  uint8_t dirty[" << nsig << "]{};\n"
      << "};\n\n";

  src << "static constexpr uint32_t kSigCount = " << design.signals.size() << "u;\n"
      << "static constexpr uint32_t kMaxEvalIters = " << max_eval_iters << "u;\n"
      << "static constexpr bool kIsTwoState = " << (emit_2s ? "true" : "false") << ";\n";
  std::vector<std::string> exported_names;
  native_detail::EmitCompactSignalNames(design, exported_names, src);

  native_detail::EmitCompactInitSignals(design, emit_2s, pfx, src);
  native_detail::EmitSharedTemplateDecls(design, tmpl_analysis, emit_2s, src);

  const char* sw_ptr = tmpl_analysis.need_sig_meta_tables ? "kSigWidth" : "nullptr";
  const char* sf_ptr = tmpl_analysis.need_sig_meta_tables ? "kSigFlags" : "nullptr";

  // Fused combinational cone evaluation (`always_comb` + `assign` fixpoint loop).
  src << "static void eval_comb_pass(" << pfx << "_state* m) noexcept {\n"
      << "  StateView st_val{m->a, m->b, nullptr, nullptr, nullptr, " << sw_ptr << ", " << sf_ptr
      << "};\n"
      << "  StateView* st = &st_val; (void)st;\n";
  native_detail::EmitPhaseDispatch(design, tmpl_analysis, native_detail::NativeTmplPhase::kComb,
                                   emit_2s, src);
  src << "}\n\n";

  // Standalone C ABI entry points.
  src << "extern \"C\" {\n"
      << pfx << "_t* " << pfx << "_create(void) { auto* m = new " << pfx
      << "_state{}; init_signals(m); " << pfx << "_eval(m); return m; }\n"
      << "void " << pfx << "_reset(" << pfx << "_t* m) { if (!m) return; init_signals(m); " << pfx
      << "_eval(m); }\n"
      << "void " << pfx << "_set_u64(" << pfx
      << "_t* m, uint32_t idx, uint64_t val) { if (m && idx < kSigCount) { m->a[idx] = val; "
         "m->b[idx] = 0ULL; } }\n"
      << "void " << pfx << "_set_4state(" << pfx
      << "_t* m, uint32_t idx, uint64_t aval, uint64_t bval) { if (m && idx < kSigCount) { "
         "m->a[idx] = "
      << (emit_2s ? "(aval & ~bval)" : "aval") << "; m->b[idx] = " << (emit_2s ? "0ULL" : "bval")
      << "; } }\n"
      << "void " << pfx << "_eval(" << pfx << "_t* m) {\n"
      << "  if (!m) return;\n"
      << "  for (uint32_t it = 0u; it < kMaxEvalIters; ++it) {\n"
      << "    std::memcpy(m->prev_a, m->a, sizeof(m->prev_a));\n"
      << "    if constexpr (!kIsTwoState) { std::memcpy(m->prev_b, m->b, sizeof(m->prev_b)); }\n"
      << "    eval_comb_pass(m);\n"
      << "    if (std::memcmp(m->prev_a, m->a, sizeof(m->prev_a)) == 0 &&\n"
      << "        (kIsTwoState || std::memcmp(m->prev_b, m->b, sizeof(m->prev_b)) == 0)) break;\n"
      << "  }\n"
      << "}\n"
      << "void " << pfx << "_step(" << pfx << "_t* m) {\n"
      << "  if (!m) return;\n"
      << "  " << pfx << "_eval(m);\n"
      << "  StateView st_val{m->a, m->b, m->next_a, m->next_b, m->dirty, " << sw_ptr << ", "
      << sf_ptr << "};\n"
      << "  StateView* st = &st_val; (void)st;\n";
  native_detail::EmitPhaseDispatch(design, tmpl_analysis, native_detail::NativeTmplPhase::kFf,
                                   emit_2s, src);
  src << "  for (uint32_t i = 0u; i < kSigCount; ++i) {\n"
      << "    if (m->dirty[i]) {\n"
      << "      m->a[i] = m->next_a[i];\n";
  if (!emit_2s) {
    src << "      m->b[i] = m->next_b[i];\n";
  }
  src << "      m->dirty[i] = 0u;\n"
      << "    }\n"
      << "  }\n"
      << "  " << pfx << "_eval(m);\n"
      << "}\n"
      << "uint64_t " << pfx << "_get_u64(const " << pfx
      << "_t* m, uint32_t idx) { return (m && idx < kSigCount) ? m->a[idx] : 0ULL; }\n"
      << "void " << pfx << "_get_4state(const " << pfx
      << "_t* m, uint32_t idx, uint64_t* aval, uint64_t* bval) {\n"
      << "  if (!m || idx >= kSigCount) return;\n"
      << "  if (aval) *aval = m->a[idx];\n"
      << "  if (bval) *bval = m->b[idx];\n"
      << "}\n"
      << "uint32_t " << pfx << "_signal_count(const " << pfx << "_t*) { return kSigCount; }\n"
      << "const char* " << pfx << "_signal_name(const " << pfx
      << "_t*, uint32_t idx) { return lookup_sig_name(idx); }\n"
      << "int " << pfx << "_is_two_state(const " << pfx << "_t*) { return " << (emit_2s ? 1 : 0)
      << "; }\n"
      << "void " << pfx << "_destroy(" << pfx << "_t* m) { delete m; }\n"
      << "}  // extern \"C\"\n";

  {
    std::ofstream hfs(hdr_path, std::ios::binary | std::ios::trunc);
    std::ofstream cfs(src_path, std::ios::binary | std::ios::trunc);
    if (!hfs.is_open() || !cfs.is_open()) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "failed writing native export files"));
    }
    hfs << hdr.str();
    cfs << src.str();
  }
  return NativeExportArtifacts{
      .header_path = hdr_path,
      .source_path = src_path,
      .mode = opts.mode,
      .proved_two_state = proved_2s,
      .exported_signals = std::move(exported_names),
  };
}

}  // namespace svpp::sim
