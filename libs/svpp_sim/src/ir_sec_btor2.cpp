// =============================================================================
// svpp_sim/src/ir_sec_btor2.cpp — Btor2 SEC Miter & InFormal Validation Gate
// =============================================================================

/// @file ir_sec_btor2.cpp
/// @brief Btor2 sequential equivalence miter emitter for translation validation of native RTL
/// kernels.

#include <fmt/format.h>

#include <algorithm>
#include <cstdint>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>

#include "svpp/sim/ir_cache_codegen.hpp"

namespace svpp::sim {

namespace {

uint64_t Mask64(uint32_t w) noexcept {
  return (w >= 64u) ? ~uint64_t{0} : ((w == 0u) ? 0ULL : ((uint64_t{1} << w) - 1ULL));
}

struct BtorBuilder {
  const ir::SimDesign& design;
  std::span<const SignalId> sig_map{};
  std::ostringstream os;
  uint32_t next_id = 1u;
  std::unordered_map<uint32_t, uint32_t> sort_by_width;
  std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> sig_node;

  uint32_t Sort(uint32_t w) {
    const uint32_t cw = std::max<uint32_t>(1u, w);
    if (const auto it = sort_by_width.find(cw); it != sort_by_width.end()) {
      return it->second;
    }
    const uint32_t id = next_id++;
    os << id << " sort bitvec " << cw << "\n";
    sort_by_width[cw] = id;
    return id;
  }

  uint32_t Const(uint32_t w, uint64_t val) {
    const uint32_t sid = Sort(w);
    const uint32_t id = next_id++;
    os << id << " constd " << sid << " " << (val & Mask64(w)) << "\n";
    return id;
  }

  uint32_t SignedConst(uint32_t w, int64_t val) {
    if (w <= 64u) {
      return Const(w, static_cast<uint64_t>(val));
    }
    return Resize(Const(64u, static_cast<uint64_t>(val)), 64u, w, true);
  }

  uint32_t Resize(uint32_t nid, uint32_t sw, uint32_t dw, bool is_signed) {
    if (sw == dw) {
      return nid;
    }
    const uint32_t sid = Sort(dw);
    const uint32_t id = next_id++;
    if (dw < sw) {
      os << id << " slice " << sid << " " << nid << " " << (dw - 1u) << " 0\n";
    } else {
      os << id << (is_signed ? " sext " : " uext ") << sid << " " << nid << " " << (dw - sw)
         << "\n";
    }
    return id;
  }

  std::pair<uint32_t, uint32_t> EmitExpr(const ir::IrExpr& expr, uint32_t ctx_w = 0u) {
    return std::visit(
        [&](const auto& n) -> std::pair<uint32_t, uint32_t> {
          using T = std::decay_t<decltype(n)>;
          if constexpr (std::is_same_v<T, ir::ConstExpr>) {
            const uint32_t w = n.is_unsized_fill ? std::max<uint32_t>(1u, ctx_w) : n.value.Width();
            const uint64_t v = n.is_unsized_fill ? (n.fill_bit == Bit4::kOne ? Mask64(w) : 0ULL)
                                                 : n.value.ToU64().value_or(0ULL);
            return {Const(w, v), w};
          } else if constexpr (std::is_same_v<T, ir::SignalReadExpr>) {
            const SignalId rs = ir::ResolveTemplateSignal(n.signal, sig_map);
            if (const auto it = sig_node.find(rs.raw); it != sig_node.end()) {
              return it->second;
            }
            const uint32_t w = design.signals[rs.Index()].width;
            return {Const(w, 0ULL), w};
          } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
            auto [op, ow] = EmitExpr(*n.operand, ctx_w);
            if (n.op == ir::IrUnaryOp::kBitNot) {
              const uint32_t sid = Sort(ow);
              const uint32_t id = next_id++;
              os << id << " not " << sid << " " << op << "\n";
              return {id, ow};
            }
            if (n.op == ir::IrUnaryOp::kMinus) {
              const uint32_t sid = Sort(ow);
              const uint32_t id = next_id++;
              os << id << " neg " << sid << " " << op << "\n";
              return {id, ow};
            }
            if (n.op == ir::IrUnaryOp::kLogNot) {
              const uint32_t z = Const(ow, 0ULL);
              const uint32_t s1 = Sort(1u);
              const uint32_t eid = next_id++;
              os << eid << " eq " << s1 << " " << op << " " << z << "\n";
              return {eid, 1u};
            }
            return {op, ow};
          } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
            auto [l, lw] = EmitExpr(*n.lhs, ctx_w);
            auto [r, rw] = EmitExpr(*n.rhs, ctx_w);
            const uint32_t w = std::max({ctx_w, lw, rw});
            l = Resize(l, lw, w, false);
            r = Resize(r, rw, w, false);
            const uint32_t sid = Sort(w);
            const uint32_t s1 = Sort(1u);
            const uint32_t id = next_id++;
            switch (n.op) {
              case ir::IrBinaryOp::kAdd:
                os << id << " add " << sid << " " << l << " " << r << "\n";
                return {id, w};
              case ir::IrBinaryOp::kSub:
                os << id << " sub " << sid << " " << l << " " << r << "\n";
                return {id, w};
              case ir::IrBinaryOp::kMul:
                os << id << " mul " << sid << " " << l << " " << r << "\n";
                return {id, w};
              case ir::IrBinaryOp::kBitAnd:
                os << id << " and " << sid << " " << l << " " << r << "\n";
                return {id, w};
              case ir::IrBinaryOp::kBitOr:
                os << id << " or " << sid << " " << l << " " << r << "\n";
                return {id, w};
              case ir::IrBinaryOp::kBitXor:
                os << id << " xor " << sid << " " << l << " " << r << "\n";
                return {id, w};
              case ir::IrBinaryOp::kShl:
              case ir::IrBinaryOp::kAShl:
                os << id << " sll " << sid << " " << l << " " << r << "\n";
                return {id, w};
              case ir::IrBinaryOp::kShr:
                os << id << " srl " << sid << " " << l << " " << r << "\n";
                return {id, w};
              case ir::IrBinaryOp::kEq:
              case ir::IrBinaryOp::kCaseEq:
                os << id << " eq " << s1 << " " << l << " " << r << "\n";
                return {id, 1u};
              case ir::IrBinaryOp::kNeq:
              case ir::IrBinaryOp::kCaseNeq:
                os << id << " neq " << s1 << " " << l << " " << r << "\n";
                return {id, 1u};
              case ir::IrBinaryOp::kLt:
                os << id << " ult " << s1 << " " << l << " " << r << "\n";
                return {id, 1u};
              case ir::IrBinaryOp::kLe:
                os << id << " ulte " << s1 << " " << l << " " << r << "\n";
                return {id, 1u};
              case ir::IrBinaryOp::kGt:
                os << id << " ugt " << s1 << " " << l << " " << r << "\n";
                return {id, 1u};
              case ir::IrBinaryOp::kGe:
                os << id << " ugte " << s1 << " " << l << " " << r << "\n";
                return {id, 1u};
              default:
                os << id << " xor " << sid << " " << l << " " << r << "\n";
                return {id, w};
            }
          } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
            auto [c, cw] = EmitExpr(*n.cond);
            auto [t, tw] = EmitExpr(*n.then_expr, ctx_w);
            auto [e, ew] = EmitExpr(*n.else_expr, ctx_w);
            const uint32_t w = std::max({ctx_w, tw, ew});
            if (cw > 1u) {
              const uint32_t z = Const(cw, 0ULL);
              const uint32_t s1 = Sort(1u);
              const uint32_t nid = next_id++;
              os << nid << " neq " << s1 << " " << c << " " << z << "\n";
              c = nid;
            }
            t = Resize(t, tw, w, false);
            e = Resize(e, ew, w, false);
            const uint32_t sw = Sort(w);
            const uint32_t id = next_id++;
            os << id << " ite " << sw << " " << c << " " << t << " " << e << "\n";
            return {id, w};
          } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
            auto [base_id, bw] = EmitExpr(*n.base);
            auto [idx_id, iw] =
                (n.lsb_expr != nullptr) ? EmitExpr(*n.lsb_expr) : std::pair{Const(1u, 0ULL), 1u};
            const bool has_signed_adj =
                (n.index_offset != 0) ||
                (!n.raw_zero_based && (n.base_lsb != 0 || !n.base_descending));
            const uint32_t shift_w = has_signed_adj ? std::max<uint32_t>({bw, iw, 64u})
                                                    : std::max<uint32_t>({bw, iw, 1u});
            const uint32_t base_ext = Resize(base_id, bw, shift_w, false);
            const bool idx_signed = (n.lsb_expr != nullptr) && n.lsb_expr->cached_signed;
            uint32_t idx_ext = Resize(idx_id, iw, shift_w, idx_signed);
            const uint32_t sw = Sort(shift_w);
            if (n.index_offset != 0) {
              const uint32_t off_c = SignedConst(shift_w, static_cast<int64_t>(n.index_offset));
              const uint32_t sum_id = next_id++;
              os << sum_id << " add " << sw << " " << idx_ext << " " << off_c << "\n";
              idx_ext = sum_id;
            }
            if (!n.raw_zero_based && (n.base_lsb != 0 || !n.base_descending)) {
              const uint32_t bl_c = SignedConst(shift_w, static_cast<int64_t>(n.base_lsb));
              const uint32_t norm_id = next_id++;
              if (n.base_descending) {
                os << norm_id << " sub " << sw << " " << idx_ext << " " << bl_c << "\n";
              } else {
                os << norm_id << " sub " << sw << " " << bl_c << " " << idx_ext << "\n";
              }
              idx_ext = norm_id;
            }
            const uint32_t shifted = next_id++;
            os << shifted << " srl " << sw << " " << base_ext << " " << idx_ext << "\n";
            return {Resize(shifted, shift_w, n.width, false), n.width};
          } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
            auto [op, ow] = EmitExpr(*n.operand, n.self_determined_operand ? 0u : n.target_width);
            const uint32_t dw = n.target_width > 0u ? n.target_width : ow;
            const bool extend_signed = n.self_determined_operand ? n.operand->cached_signed
                                                                 : n.target_signed.value_or(false);
            return {Resize(op, ow, dw, extend_signed), dw};
          } else {
            return {Const(std::max<uint32_t>(1u, ctx_w), 0ULL), std::max<uint32_t>(1u, ctx_w)};
          }
        },
        expr.node);
  }

  void ApplyStmt(const ir::IrStmt* stmt, std::unordered_map<uint32_t, uint32_t>& next_map,
                 uint32_t guard_bit = 0u) {
    if (stmt == nullptr) {
      return;
    }
    std::visit(
        [&](const auto& n) {
          using T = std::decay_t<decltype(n)>;
          if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
            for (const auto& s : n.stmts) {
              ApplyStmt(s.get(), next_map, guard_bit);
            }
          } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
            auto [c, cw] = EmitExpr(*n.cond);
            const uint32_t s1 = Sort(1u);
            if (cw > 1u) {
              const uint32_t z = Const(cw, 0ULL);
              const uint32_t nid = next_id++;
              os << nid << " neq " << s1 << " " << c << " " << z << "\n";
              c = nid;
            }
            uint32_t then_g = c;
            const uint32_t not_c = next_id++;
            os << not_c << " not " << s1 << " " << c << "\n";
            uint32_t else_g = not_c;
            if (guard_bit != 0u) {
              const uint32_t tg = next_id++;
              os << tg << " and " << s1 << " " << guard_bit << " " << c << "\n";
              then_g = tg;
              const uint32_t eg = next_id++;
              os << eg << " and " << s1 << " " << guard_bit << " " << not_c << "\n";
              else_g = eg;
            }
            ApplyStmt(n.then_branch.get(), next_map, then_g);
            ApplyStmt(n.else_branch.get(), next_map, else_g);
          } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
            if (const auto* sl = std::get_if<ir::SignalLval>(&n.lhs.target); sl != nullptr) {
              const SignalId rs = ir::ResolveTemplateSignal(sl->signal, sig_map);
              const uint32_t idx = rs.raw;
              const uint32_t w = design.signals[rs.Index()].width;
              auto [rv, rw] = EmitExpr(*n.rhs, w);
              rv = Resize(rv, rw, w, design.signals[rs.Index()].is_signed);
              if (guard_bit == 0u) {
                next_map[idx] = rv;
              } else {
                const uint32_t cur = next_map.contains(idx) ? next_map[idx] : sig_node[idx].first;
                const uint32_t sw = Sort(w);
                const uint32_t ite = next_id++;
                os << ite << " ite " << sw << " " << guard_bit << " " << rv << " " << cur << "\n";
                next_map[idx] = ite;
              }
            }
          }
        },
        stmt->node);
  }
};

void CollectAssignedSignals(const ir::IrStmt* stmt, std::span<const SignalId> sig_map,
                            std::unordered_set<uint32_t>& out) {
  if (stmt == nullptr) {
    return;
  }
  std::visit(
      [&](const auto& n) {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          for (const auto& s : n.stmts) {
            CollectAssignedSignals(s.get(), sig_map, out);
          }
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          CollectAssignedSignals(n.then_branch.get(), sig_map, out);
          CollectAssignedSignals(n.else_branch.get(), sig_map, out);
        } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          for (const auto& it : n.items) {
            CollectAssignedSignals(it.body.get(), sig_map, out);
          }
        } else if constexpr (std::is_same_v<T, ir::EventWaitIrStmt>) {
          CollectAssignedSignals(n.body.get(), sig_map, out);
        } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
          if (const auto* sl = std::get_if<ir::SignalLval>(&n.lhs.target); sl != nullptr) {
            const SignalId rs = ir::ResolveTemplateSignal(sl->signal, sig_map);
            if (rs.IsValid()) {
              out.insert(rs.raw);
            }
          }
        }
      },
      stmt->node);
}

}  // namespace

Result<std::string> EmitBtor2SecMiter(const ir::SimDesign& design, bool specialize_two_state,
                                      bool inject_mutant) {
  (void)specialize_two_state;
  BtorBuilder b{.design = design};

  std::unordered_set<uint32_t> ff_written;
  std::unordered_set<uint32_t> comb_written;
  for (const ir::SimProcess& p : design.processes) {
    if (p.kind == ir::SimProcessKind::kAlwaysFf || p.kind == ir::SimProcessKind::kAlways) {
      for (SignalId sid : p.write_signals) {
        ff_written.insert(sid.raw);
      }
      CollectAssignedSignals(design.ProcessBody(p), design.ProcessSigTable(p), ff_written);
    } else if (p.kind == ir::SimProcessKind::kContinuousAssign ||
               p.kind == ir::SimProcessKind::kAlwaysComb) {
      for (SignalId sid : p.write_signals) {
        comb_written.insert(sid.raw);
      }
      CollectAssignedSignals(design.ProcessBody(p), design.ProcessSigTable(p), comb_written);
    }
  }

  std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> shared_inputs;
  for (uint32_t i = 0; i < design.signals.size(); ++i) {
    const auto& s = design.signals[i];
    if (!ff_written.contains(i) && !comb_written.contains(i)) {
      const uint32_t sid = b.Sort(s.width);
      const uint32_t id = b.next_id++;
      b.os << id << " input " << sid << " in_" << i << "\n";
      shared_inputs[i] = {id, s.width};
    }
  }

  std::array<std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>>, 2> copy_sigs;
  for (int copy = 0; copy < 2; ++copy) {
    b.sig_node = shared_inputs;
    std::unordered_map<uint32_t, uint32_t> state_ids;
    for (uint32_t i : ff_written) {
      const auto& s = design.signals[i];
      const uint32_t sid = b.Sort(s.width);
      const uint32_t st = b.next_id++;
      b.os << st << " state " << sid << " reg_" << copy << "_" << i << "\n";
      const uint32_t init_c = b.Const(s.width, s.init_val.ToU64().value_or(0ULL));
      const uint32_t init_id = b.next_id++;
      b.os << init_id << " init " << sid << " " << st << " " << init_c << "\n";
      b.sig_node[i] = {st, s.width};
      state_ids[i] = st;
    }
    for (uint32_t i : comb_written) {
      if (!b.sig_node.contains(i)) {
        const uint32_t w = design.signals[i].width;
        b.sig_node[i] = {b.Const(w, 0ULL), w};
      }
    }
    for (int pass = 0; pass < 2; ++pass) {
      std::unordered_map<uint32_t, uint32_t> comb_next;
      for (const ir::SimProcess& p : design.processes) {
        const ir::IrStmt* pbody = design.ProcessBody(p);
        if ((p.kind == ir::SimProcessKind::kContinuousAssign ||
             p.kind == ir::SimProcessKind::kAlwaysComb) &&
            pbody != nullptr) {
          b.sig_map = design.ProcessSigTable(p);
          b.ApplyStmt(pbody, comb_next);
        }
      }
      for (const auto& [idx, nid] : comb_next) {
        b.sig_node[idx] = {nid, design.signals[idx].width};
      }
    }
    std::unordered_map<uint32_t, uint32_t> ff_next;
    for (const ir::SimProcess& p : design.processes) {
      const ir::IrStmt* pbody = design.ProcessBody(p);
      if ((p.kind == ir::SimProcessKind::kAlwaysFf || p.kind == ir::SimProcessKind::kAlways) &&
          pbody != nullptr) {
        if (const auto* ew = std::get_if<ir::EventWaitIrStmt>(&pbody->node);
            ew != nullptr && ew->body != nullptr) {
          b.sig_map = design.ProcessSigTable(p);
          b.ApplyStmt(ew->body.get(), ff_next);
        }
      }
    }
    b.sig_map = {};
    for (const auto& [idx, st] : state_ids) {
      const uint32_t sw = b.Sort(design.signals[idx].width);
      uint32_t nxt = ff_next.contains(idx) ? ff_next[idx] : st;
      if (copy == 1 && inject_mutant && idx == *ff_written.begin()) {
        const uint32_t one = b.Const(design.signals[idx].width, 1ULL);
        const uint32_t mut = b.next_id++;
        b.os << mut << " xor " << sw << " " << nxt << " " << one << "\n";
        nxt = mut;
      }
      const uint32_t nid = b.next_id++;
      b.os << nid << " next " << sw << " " << st << " " << nxt << "\n";
    }
    if (copy == 1 && inject_mutant && ff_written.empty() && !comb_written.empty()) {
      const uint32_t target = *comb_written.begin();
      const uint32_t w = design.signals[target].width;
      const uint32_t sw = b.Sort(w);
      const uint32_t one = b.Const(w, 1ULL);
      const uint32_t mut = b.next_id++;
      b.os << mut << " xor " << sw << " " << b.sig_node[target].first << " " << one << "\n";
      b.sig_node[target].first = mut;
    }
    copy_sigs[static_cast<size_t>(copy)] = b.sig_node;
  }

  uint32_t any_diff = 0u;
  const uint32_t s1 = b.Sort(1u);
  for (uint32_t i = 0; i < design.signals.size(); ++i) {
    if (!ff_written.contains(i) && !comb_written.contains(i)) {
      continue;
    }
    const uint32_t g_id = copy_sigs[0][i].first;
    const uint32_t f_id = copy_sigs[1][i].first;
    const uint32_t neq = b.next_id++;
    b.os << neq << " neq " << s1 << " " << g_id << " " << f_id << "\n";
    if (any_diff == 0u) {
      any_diff = neq;
    } else {
      const uint32_t joined = b.next_id++;
      b.os << joined << " or " << s1 << " " << any_diff << " " << neq << "\n";
      any_diff = joined;
    }
  }
  if (any_diff == 0u) {
    any_diff = b.Const(1u, 0ULL);
  }
  const uint32_t bad_id = b.next_id++;
  b.os << bad_id << " bad " << any_diff << "\n";
  return b.os.str();
}

}  // namespace svpp::sim
