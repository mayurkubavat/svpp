// =============================================================================
// kernel_sva_fastpath_cert.cpp — SVA Fastpath Static Expression Certification
// =============================================================================

/// @file kernel_sva_fastpath_cert.cpp
/// @brief Static certification (`CertifySvaFastExpr`) and single-signal reset
///        predicate classification (`ClassifySimpleDisableExpr`) executed once
///        during `BuildSvaFastMeta`.

#include <algorithm>
#include <array>
#include <cstdint>
#include <variant>

#include "kernel_fastpath_4s_wide.hpp"
#include "kernel_sva_fastpath_expr.hpp"

namespace svpp::sim::detail {

namespace {

[[nodiscard]] bool IsPackedNonHvlSignal(const ir::SimSignal& s) noexcept {
  return s.hvl_kind == ir::HvlKind::kNone && s.embedded_handle_offsets.empty() && !s.is_real &&
         s.width > 0u;
}

[[nodiscard]] const ir::IrExpr* UnwrapSameWidthCast(const ir::IrExpr* expr,
                                                    const ir::SimDesign& design) noexcept {
  while (expr != nullptr) {
    const auto* c = std::get_if<ir::CastIrExpr>(&expr->node);
    if (c == nullptr || c->to_two_state || c->to_real || c->from_real_to_int || c->to_string ||
        c->to_string_id || c->operand == nullptr) {
      break;
    }
    if (c->target_width != 0u || c->target_signed.has_value()) {
      const auto* sr = std::get_if<ir::SignalReadExpr>(&c->operand->node);
      if (sr == nullptr || !sr->signal.IsValid() || sr->signal.Index() >= design.signals.size()) {
        break;
      }
      const ir::SimSignal& s = design.signals[sr->signal.Index()];
      if ((c->target_width != 0u && s.width != c->target_width) ||
          (c->target_signed.has_value() && s.is_signed != *c->target_signed)) {
        break;
      }
    }
    expr = c->operand.get();
  }
  return expr;
}

[[nodiscard]] const ir::SimSignal* TryGetNarrowSignalRead(const ir::IrExpr* expr,
                                                          const ir::SimDesign& design,
                                                          SignalId& out_sig) noexcept {
  expr = UnwrapSameWidthCast(expr, design);
  const auto* sr = (expr != nullptr) ? std::get_if<ir::SignalReadExpr>(&expr->node) : nullptr;
  if (sr == nullptr || !sr->signal.IsValid() || sr->signal.Index() >= design.signals.size()) {
    return nullptr;
  }
  const ir::SimSignal& s = design.signals[sr->signal.Index()];
  if (!IsPackedNonHvlSignal(s) || s.width > 64u) {
    return nullptr;
  }
  out_sig = sr->signal;
  return &s;
}

[[nodiscard]] bool VerifyWideExprPreponedSynced(const ir::IrExpr* expr,
                                                const SvaFastCertEnv& env) noexcept {
  if (expr == nullptr) return true;
  switch (expr->node.index()) {
    case kExprIdx<ir::SignalReadExpr>:
      return env.IsSignalSyncedInPreponed(std::get<kExprIdx<ir::SignalReadExpr>>(expr->node).signal);
    case kExprIdx<ir::UnaryIrExpr>:
      return VerifyWideExprPreponedSynced(
          std::get<kExprIdx<ir::UnaryIrExpr>>(expr->node).operand.get(), env);
    case kExprIdx<ir::BinaryIrExpr>: {
      const auto& n = std::get<kExprIdx<ir::BinaryIrExpr>>(expr->node);
      return VerifyWideExprPreponedSynced(n.lhs.get(), env) &&
             VerifyWideExprPreponedSynced(n.rhs.get(), env);
    }
    case kExprIdx<ir::TernaryIrExpr>: {
      const auto& n = std::get<kExprIdx<ir::TernaryIrExpr>>(expr->node);
      return VerifyWideExprPreponedSynced(n.cond.get(), env) &&
             VerifyWideExprPreponedSynced(n.then_expr.get(), env) &&
             VerifyWideExprPreponedSynced(n.else_expr.get(), env);
    }
    case kExprIdx<ir::SliceIrExpr>: {
      const auto& n = std::get<kExprIdx<ir::SliceIrExpr>>(expr->node);
      return VerifyWideExprPreponedSynced(n.base.get(), env) &&
             VerifyWideExprPreponedSynced(n.lsb_expr.get(), env);
    }
    case kExprIdx<ir::ConcatIrExpr>: {
      for (const ir::IrExprPtr& p : std::get<kExprIdx<ir::ConcatIrExpr>>(expr->node).parts) {
        if (!VerifyWideExprPreponedSynced(p.get(), env)) return false;
      }
      return true;
    }
    case kExprIdx<ir::ReplicateIrExpr>: {
      for (const ir::IrExprPtr& p : std::get<kExprIdx<ir::ReplicateIrExpr>>(expr->node).parts) {
        if (!VerifyWideExprPreponedSynced(p.get(), env)) return false;
      }
      return true;
    }
    case kExprIdx<ir::CastIrExpr>:
      return VerifyWideExprPreponedSynced(
          std::get<kExprIdx<ir::CastIrExpr>>(expr->node).operand.get(), env);
    default:
      return true;
  }
}

[[nodiscard]] uint32_t CertifyWidePureExpr(const ir::IrExpr* expr, const SvaFastCertEnv& env,
                                           bool reading_preponed) noexcept {
  const uint32_t w = CheckFast4WidePureExprWidth(expr, env.design);
  if (w == 0u) return 0u;
  if (reading_preponed && !VerifyWideExprPreponedSynced(expr, env)) {
    return 0u;
  }
  return w;
}

[[nodiscard]] SvaFastCertResult CertifySvaFastExprImpl(const ir::IrExpr* expr,
                                                       const SvaFastCertEnv& env,
                                                       bool reading_preponed,
                                                       bool in_history_arg) noexcept;

/// Checks if @p outer is a single or nested `SliceIrExpr` chain over a wide (`> 64b`)
/// packed `SignalReadExpr` yielding `<= 64` bits.
[[nodiscard]] SvaFastCertResult TryCertifyWideSignalSlice(const ir::SliceIrExpr& outer,
                                                          const SvaFastCertEnv& env,
                                                          bool reading_preponed,
                                                          bool in_history_arg) noexcept {
  if (outer.width == 0u || outer.width > 64u) return {};
  std::array<const ir::SliceIrExpr*, 16u> chain{};
  size_t len = 0u;
  const ir::IrExpr* cur_base = outer.base.get();
  chain[len++] = &outer;
  while (cur_base != nullptr && cur_base->node.index() == kExprIdx<ir::SliceIrExpr>) {
    if (len >= chain.size()) return {};
    const auto& st = std::get<kExprIdx<ir::SliceIrExpr>>(cur_base->node);
    if (st.tag_check != nullptr || st.is_real || st.is_string ||
        st.hvl_kind != ir::HvlKind::kNone || st.width == 0u || st.four_state != outer.four_state) {
      return {};
    }
    chain[len++] = &st;
    cur_base = st.base.get();
  }
  if (cur_base == nullptr || cur_base->node.index() != kExprIdx<ir::SignalReadExpr>) {
    return {};
  }
  const auto& sr = std::get<kExprIdx<ir::SignalReadExpr>>(cur_base->node);
  if (!sr.signal.IsValid() || sr.signal.Index() >= env.design.signals.size()) return {};
  const ir::SimSignal& s = env.design.signals[sr.signal.Index()];
  if (!IsPackedNonHvlSignal(s) || s.width <= 64u) return {};
  if (reading_preponed && !env.IsSignalSyncedInPreponed(sr.signal)) return {};
  if (in_history_arg && !env.IsSignalTrackedInHistory(sr.signal)) return {};
  bool uses_hist = false;
  for (size_t i = 0u; i < len; ++i) {
    if (chain[i]->lsb_expr != nullptr) {
      const SvaFastCertResult ir_res =
          CertifySvaFastExprImpl(chain[i]->lsb_expr.get(), env, reading_preponed, in_history_arg);
      if (ir_res.width == 0u) return {};
      uses_hist = uses_hist || ir_res.uses_history;
    }
  }
  return {.width = outer.width, .uses_ext = true, .uses_history = uses_hist};
}

[[nodiscard]] SvaFastCertResult CertifySvaFastExprImpl(const ir::IrExpr* expr,
                                                       const SvaFastCertEnv& env,
                                                       bool reading_preponed,
                                                       bool in_history_arg) noexcept {
  if (expr == nullptr) return {};
  switch (expr->node.index()) {
    case kExprIdx<ir::ConstExpr>: {
      const auto& node = std::get<kExprIdx<ir::ConstExpr>>(expr->node);
      if (node.is_real) return {};
      if (node.is_unsized_fill) {
        return (node.value.Width() >= 1u && node.value.Width() <= 64u)
                   ? SvaFastCertResult{.width = 1u}
                   : SvaFastCertResult{};
      }
      const uint32_t w = node.value.Width();
      return (w >= 1u && w <= 64u) ? SvaFastCertResult{.width = w} : SvaFastCertResult{};
    }
    case kExprIdx<ir::SignalReadExpr>: {
      const auto& node = std::get<kExprIdx<ir::SignalReadExpr>>(expr->node);
      if (!node.signal.IsValid() || node.signal.Index() >= env.design.signals.size()) return {};
      const ir::SimSignal& s = env.design.signals[node.signal.Index()];
      if (!IsPackedNonHvlSignal(s) || s.width > 64u) return {};
      if (reading_preponed && !env.IsSignalSyncedInPreponed(node.signal)) return {};
      if (in_history_arg && !env.IsSignalTrackedInHistory(node.signal)) return {};
      return {.width = s.width};
    }
    case kExprIdx<ir::ArrayReadExpr>: {
      const auto& node = std::get<kExprIdx<ir::ArrayReadExpr>>(expr->node);
      if (!node.array.IsValid() || node.array.Index() >= env.design.arrays.size()) return {};
      const ir::SimArray& arr = env.design.arrays[node.array.Index()];
      if (arr.hvl_elem_kind != ir::HvlKind::kNone || !arr.embedded_handle_offsets.empty() ||
          arr.elem_is_real || arr.elem_width == 0u || arr.elem_width > 64u ||
          node.indices.size() != arr.dims.size()) {
        return {};
      }
      if (reading_preponed && !env.IsArraySyncedInPreponed(node.array)) return {};
      if (in_history_arg && !env.IsArrayTrackedInHistory(node.array)) return {};
      bool uses_hist = false;
      for (const ir::IrExprPtr& idx : node.indices) {
        const SvaFastCertResult ir_res =
            CertifySvaFastExprImpl(idx.get(), env, reading_preponed, in_history_arg);
        if (ir_res.width == 0u) return {};
        uses_hist = uses_hist || ir_res.uses_history;
      }
      return {.width = arr.elem_width, .uses_ext = true, .uses_history = uses_hist};
    }
    case kExprIdx<ir::UnaryIrExpr>: {
      const auto& node = std::get<kExprIdx<ir::UnaryIrExpr>>(expr->node);
      if (node.op == ir::IrUnaryOp::kPostInc || node.op == ir::IrUnaryOp::kPreInc ||
          node.op == ir::IrUnaryOp::kPostDec || node.op == ir::IrUnaryOp::kPreDec ||
          node.operand == nullptr) {
        return {};
      }
      const bool preserves_width =
          (node.op == ir::IrUnaryOp::kPlus || node.op == ir::IrUnaryOp::kMinus ||
           node.op == ir::IrUnaryOp::kBitNot);
      const SvaFastCertResult op =
          CertifySvaFastExprImpl(node.operand.get(), env, reading_preponed, in_history_arg);
      if (op.width > 0u) {
        return {.width = preserves_width ? op.width : 1u,
                .uses_ext = op.uses_ext,
                .uses_history = op.uses_history};
      }
      if (!preserves_width && !in_history_arg &&
          CertifyWidePureExpr(node.operand.get(), env, reading_preponed) > 0u) {
        return {.width = 1u, .uses_ext = true, .uses_history = false};
      }
      return {};
    }
    case kExprIdx<ir::BinaryIrExpr>: {
      const auto& node = std::get<kExprIdx<ir::BinaryIrExpr>>(expr->node);
      if (node.op == ir::IrBinaryOp::kPow || node.lhs == nullptr || node.rhs == nullptr) {
        return {};
      }
      const bool is_div_mod = (node.op == ir::IrBinaryOp::kDiv || node.op == ir::IrBinaryOp::kMod);
      const bool is_bool_res =
          (node.op == ir::IrBinaryOp::kLogAnd || node.op == ir::IrBinaryOp::kLogOr ||
           node.op == ir::IrBinaryOp::kImplies || node.op == ir::IrBinaryOp::kIff ||
           node.op == ir::IrBinaryOp::kEq || node.op == ir::IrBinaryOp::kNeq ||
           node.op == ir::IrBinaryOp::kCaseEq || node.op == ir::IrBinaryOp::kCaseNeq ||
           node.op == ir::IrBinaryOp::kWildEq || node.op == ir::IrBinaryOp::kWildNeq ||
           node.op == ir::IrBinaryOp::kLt || node.op == ir::IrBinaryOp::kLe ||
           node.op == ir::IrBinaryOp::kGt || node.op == ir::IrBinaryOp::kGe);
      const SvaFastCertResult l =
          CertifySvaFastExprImpl(node.lhs.get(), env, reading_preponed, in_history_arg);
      const SvaFastCertResult r =
          CertifySvaFastExprImpl(node.rhs.get(), env, reading_preponed, in_history_arg);
      if (l.width > 0u && r.width > 0u) {
        const bool is_shift =
            (node.op == ir::IrBinaryOp::kShl || node.op == ir::IrBinaryOp::kShr ||
             node.op == ir::IrBinaryOp::kAShl || node.op == ir::IrBinaryOp::kAShr);
        const uint32_t rw = is_bool_res ? 1u : (is_shift ? l.width : std::max(l.width, r.width));
        return {.width = rw,
                .uses_ext = is_div_mod || l.uses_ext || r.uses_ext,
                .uses_history = l.uses_history || r.uses_history};
      }
      if (is_bool_res && !in_history_arg &&
          CertifyWidePureExpr(node.lhs.get(), env, reading_preponed) > 0u &&
          CertifyWidePureExpr(node.rhs.get(), env, reading_preponed) > 0u) {
        return {.width = 1u, .uses_ext = true, .uses_history = false};
      }
      return {};
    }
    case kExprIdx<ir::TernaryIrExpr>: {
      const auto& node = std::get<kExprIdx<ir::TernaryIrExpr>>(expr->node);
      if (node.cond == nullptr || node.then_expr == nullptr || node.else_expr == nullptr) return {};
      const SvaFastCertResult c =
          CertifySvaFastExprImpl(node.cond.get(), env, reading_preponed, in_history_arg);
      const SvaFastCertResult t =
          CertifySvaFastExprImpl(node.then_expr.get(), env, reading_preponed, in_history_arg);
      const SvaFastCertResult e =
          CertifySvaFastExprImpl(node.else_expr.get(), env, reading_preponed, in_history_arg);
      if (c.width == 0u || t.width == 0u || e.width == 0u) return {};
      return {.width = std::max(t.width, e.width),
              .uses_ext = c.uses_ext || t.uses_ext || e.uses_ext,
              .uses_history = c.uses_history || t.uses_history || e.uses_history};
    }
    case kExprIdx<ir::SliceIrExpr>: {
      const auto& node = std::get<kExprIdx<ir::SliceIrExpr>>(expr->node);
      if (node.tag_check != nullptr || node.is_real || node.is_string ||
          node.hvl_kind != ir::HvlKind::kNone || node.width == 0u || node.width > 64u ||
          node.base == nullptr) {
        return {};
      }
      const SvaFastCertResult b =
          CertifySvaFastExprImpl(node.base.get(), env, reading_preponed, in_history_arg);
      if (b.width > 0u) {
        bool ext = b.uses_ext;
        bool hist = b.uses_history;
        if (node.lsb_expr != nullptr) {
          const SvaFastCertResult idx =
              CertifySvaFastExprImpl(node.lsb_expr.get(), env, reading_preponed, in_history_arg);
          if (idx.width == 0u) return {};
          ext = ext || idx.uses_ext;
          hist = hist || idx.uses_history;
        }
        return {.width = node.width, .uses_ext = ext, .uses_history = hist};
      }
      if (const SvaFastCertResult ws =
              TryCertifyWideSignalSlice(node, env, reading_preponed, in_history_arg);
          ws.width > 0u) {
        return ws;
      }
      if (!in_history_arg && CertifyWidePureExpr(expr, env, reading_preponed) == node.width) {
        return {.width = node.width, .uses_ext = true, .uses_history = false};
      }
      return {};
    }
    case kExprIdx<ir::ConcatIrExpr>: {
      const auto& node = std::get<kExprIdx<ir::ConcatIrExpr>>(expr->node);
      if (node.parts.empty()) return {};
      uint32_t sum = 0u;
      bool ext = false, hist = false;
      for (const ir::IrExprPtr& p : node.parts) {
        if (p == nullptr) return {};
        if (const auto* rep = std::get_if<ir::ReplicateIrExpr>(&p->node);
            rep != nullptr && rep->count == 0u) {
          return {};
        }
        const SvaFastCertResult pr =
            CertifySvaFastExprImpl(p.get(), env, reading_preponed, in_history_arg);
        if (pr.width == 0u || pr.width > 64u - sum) return {};
        sum += pr.width;
        ext = ext || pr.uses_ext;
        hist = hist || pr.uses_history;
      }
      return (sum >= 1u && sum <= 64u)
                 ? SvaFastCertResult{.width = sum, .uses_ext = ext, .uses_history = hist}
                 : SvaFastCertResult{};
    }
    case kExprIdx<ir::ReplicateIrExpr>: {
      const auto& node = std::get<kExprIdx<ir::ReplicateIrExpr>>(expr->node);
      if (node.dyn_count != nullptr || node.count == 0u || node.count > 64u || node.parts.empty()) {
        return {};
      }
      uint32_t unit_w = 0u;
      const uint32_t max_unit = 64u / node.count;
      bool ext = false, hist = false;
      for (const ir::IrExprPtr& p : node.parts) {
        if (p == nullptr) return {};
        const SvaFastCertResult pr =
            CertifySvaFastExprImpl(p.get(), env, reading_preponed, in_history_arg);
        if (pr.width == 0u || pr.width > max_unit - unit_w) return {};
        unit_w += pr.width;
        ext = ext || pr.uses_ext;
        hist = hist || pr.uses_history;
      }
      const uint32_t total = unit_w * node.count;
      return (total >= 1u && total <= 64u)
                 ? SvaFastCertResult{.width = total, .uses_ext = ext, .uses_history = hist}
                 : SvaFastCertResult{};
    }
    case kExprIdx<ir::CastIrExpr>: {
      const auto& node = std::get<kExprIdx<ir::CastIrExpr>>(expr->node);
      if (node.to_real || node.from_real_to_int || node.to_string || node.to_string_id ||
          node.target_width > 64u || node.operand == nullptr) {
        return {};
      }
      const SvaFastCertResult op =
          CertifySvaFastExprImpl(node.operand.get(), env, reading_preponed, in_history_arg);
      if (op.width > 0u) {
        return {.width = (node.target_width > 0u) ? node.target_width : op.width,
                .uses_ext = op.uses_ext,
                .uses_history = op.uses_history};
      }
      if (!in_history_arg && node.target_width > 0u &&
          CertifyWidePureExpr(expr, env, reading_preponed) == node.target_width) {
        return {.width = node.target_width, .uses_ext = true, .uses_history = false};
      }
      return {};
    }
    case kExprIdx<ir::InsideIrExpr>: {
      const auto& node = std::get<kExprIdx<ir::InsideIrExpr>>(expr->node);
      if (node.value == nullptr) return {};
      const SvaFastCertResult lv =
          CertifySvaFastExprImpl(node.value.get(), env, reading_preponed, in_history_arg);
      if (lv.width == 0u) return {};
      bool hist = lv.uses_history;
      for (const ir::InsideIrRange& r : node.ranges) {
        if (r.low == nullptr) continue;
        if (r.is_tol_plus_minus || r.is_tol_plus_pct) return {};
        const SvaFastCertResult lo =
            CertifySvaFastExprImpl(r.low.get(), env, reading_preponed, in_history_arg);
        if (lo.width == 0u) return {};
        hist = hist || lo.uses_history;
        if (r.high != nullptr) {
          const SvaFastCertResult hi =
              CertifySvaFastExprImpl(r.high.get(), env, reading_preponed, in_history_arg);
          if (hi.width == 0u) return {};
          hist = hist || hi.uses_history;
        }
      }
      return {.width = 1u, .uses_ext = true, .uses_history = hist};
    }
    case kExprIdx<ir::SysFuncIrExpr>: {
      const auto& node = std::get<kExprIdx<ir::SysFuncIrExpr>>(expr->node);
      switch (node.kind) {
        case ir::SysFuncKind::kOneHot:
        case ir::SysFuncKind::kOneHot0:
        case ir::SysFuncKind::kIsUnknown:
        case ir::SysFuncKind::kCountOnes:
        case ir::SysFuncKind::kClog2: {
          if (node.args.size() != 1u || node.args[0] == nullptr) return {};
          const uint32_t rw = (node.kind == ir::SysFuncKind::kCountOnes ||
                               node.kind == ir::SysFuncKind::kClog2)
                                  ? 32u
                                  : 1u;
          const SvaFastCertResult a =
              CertifySvaFastExprImpl(node.args[0].get(), env, reading_preponed, in_history_arg);
          if (a.width > 0u) {
            return {.width = rw, .uses_ext = true, .uses_history = a.uses_history};
          }
          if (!in_history_arg &&
              CertifyWidePureExpr(node.args[0].get(), env, reading_preponed) > 0u) {
            return {.width = rw, .uses_ext = true, .uses_history = false};
          }
          return {};
        }
        case ir::SysFuncKind::kCountBits: {
          if (node.args.size() < 2u || node.args[0] == nullptr) return {};
          bool hist = false;
          const SvaFastCertResult a0 =
              CertifySvaFastExprImpl(node.args[0].get(), env, reading_preponed, in_history_arg);
          if (a0.width > 0u) {
            hist = a0.uses_history;
          } else if (in_history_arg ||
                     CertifyWidePureExpr(node.args[0].get(), env, reading_preponed) == 0u) {
            return {};
          }
          for (size_t i = 1u; i < node.args.size(); ++i) {
            const SvaFastCertResult ci =
                CertifySvaFastExprImpl(node.args[i].get(), env, reading_preponed, in_history_arg);
            if (ci.width == 0u) return {};
            hist = hist || ci.uses_history;
          }
          return {.width = 32u, .uses_ext = true, .uses_history = hist};
        }
        case ir::SysFuncKind::kSigned:
        case ir::SysFuncKind::kUnsigned: {
          if (node.args.size() != 1u || node.args[0] == nullptr) return {};
          const SvaFastCertResult a =
              CertifySvaFastExprImpl(node.args[0].get(), env, reading_preponed, in_history_arg);
          return (a.width > 0u)
                     ? SvaFastCertResult{
                           .width = a.width, .uses_ext = true, .uses_history = a.uses_history}
                     : SvaFastCertResult{};
        }
        case ir::SysFuncKind::kBits: {
          if (node.args.size() != 1u || node.args[0] == nullptr) return {};
          if (node.args[0]->node.index() == kExprIdx<ir::SignalReadExpr>) {
            const auto& sr = std::get<kExprIdx<ir::SignalReadExpr>>(node.args[0]->node);
            if (sr.signal.IsValid() && sr.signal.Index() < env.design.signals.size() &&
                IsPackedNonHvlSignal(env.design.signals[sr.signal.Index()])) {
              return {.width = 32u, .uses_ext = true, .uses_history = false};
            }
            return {};
          }
          const SvaFastCertResult a =
              CertifySvaFastExprImpl(node.args[0].get(), env, reading_preponed, in_history_arg);
          if (a.width > 0u) {
            return {.width = 32u, .uses_ext = true, .uses_history = a.uses_history};
          }
          if (CheckFast4WidePureExprWidth(node.args[0].get(), env.design) > 0u) {
            return {.width = 32u, .uses_ext = true, .uses_history = false};
          }
          return {};
        }
        case ir::SysFuncKind::kSampled: {
          if (node.args.size() != 1u || node.args[0] == nullptr) return {};
          const SvaFastCertResult a =
              CertifySvaFastExprImpl(node.args[0].get(), env, /*reading_preponed=*/true,
                                     /*in_history_arg=*/false);
          return (a.width > 0u)
                     ? SvaFastCertResult{
                           .width = a.width, .uses_ext = true, .uses_history = a.uses_history}
                     : SvaFastCertResult{};
        }
        case ir::SysFuncKind::kPast:
        case ir::SysFuncKind::kRose:
        case ir::SysFuncKind::kFell:
        case ir::SysFuncKind::kStable:
        case ir::SysFuncKind::kChanged: {
          if (!reading_preponed || in_history_arg || !env.assert_clk.IsValid() ||
              node.args.empty() || node.args[0] == nullptr) {
            return {};
          }
          if (node.clock_sig.IsValid() &&
              (node.clock_sig != env.assert_clk || node.clock_edge != env.assert_edge)) {
            return {};
          }
          if (node.kind == ir::SysFuncKind::kPast) {
            if (node.args.size() >= 3u && node.args[2] != nullptr) return {};
            if (node.args.size() >= 2u && node.args[1] != nullptr) {
              const auto* ce = std::get_if<ir::ConstExpr>(&node.args[1]->node);
              if (ce == nullptr || ce->is_real || ce->is_unsized_fill || !ce->value.IsKnown()) {
                return {};
              }
              const bool is_neg = ce->value.IsSigned() && ce->value.Width() > 0u &&
                                  ce->value.Bit(ce->value.Width() - 1u) == Bit4::kOne;
              if (is_neg || ce->value.ToU64().value_or(0u) != 1u) return {};
            }
          }
          const bool arg_prep = reading_preponed || node.clock_sig.IsValid();
          const SvaFastCertResult a =
              CertifySvaFastExprImpl(node.args[0].get(), env, arg_prep, /*in_history_arg=*/true);
          if (a.width == 0u) return {};
          return {.width = (node.kind == ir::SysFuncKind::kPast) ? a.width : 1u,
                  .uses_ext = true,
                  .uses_history = true};
        }
        default:
          return {};
      }
    }
    default:
      return {};
  }
}

}  // namespace

SimpleDisablePred ClassifySimpleDisableExpr(const ir::IrExpr* expr,
                                            const ir::SimDesign& design) noexcept {
  expr = UnwrapSameWidthCast(expr, design);
  if (expr == nullptr) return {};
  SignalId sig = SignalId::Invalid();
  if (TryGetNarrowSignalRead(expr, design, sig) != nullptr) {
    return {.sig = sig, .kind = DisablePredKind::kActiveHigh};
  }
  if (const auto* un = std::get_if<ir::UnaryIrExpr>(&expr->node);
      un != nullptr && TryGetNarrowSignalRead(un->operand.get(), design, sig) != nullptr) {
    if (un->op == ir::IrUnaryOp::kLogNot || un->op == ir::IrUnaryOp::kRedNor) {
      return {.sig = sig, .kind = DisablePredKind::kLogNot};
    }
    if (un->op == ir::IrUnaryOp::kBitNot) return {.sig = sig, .kind = DisablePredKind::kBitNot};
    if (un->op == ir::IrUnaryOp::kRedOr || un->op == ir::IrUnaryOp::kPlus) {
      return {.sig = sig, .kind = DisablePredKind::kActiveHigh};
    }
    return {};
  }
  if (const auto* bin = std::get_if<ir::BinaryIrExpr>(&expr->node);
      bin != nullptr && (bin->op == ir::IrBinaryOp::kEq || bin->op == ir::IrBinaryOp::kNeq ||
                         bin->op == ir::IrBinaryOp::kCaseEq)) {
    const ir::SimSignal* meta = TryGetNarrowSignalRead(bin->lhs.get(), design, sig);
    const ir::ConstExpr* c = (meta != nullptr && bin->rhs != nullptr)
                                 ? std::get_if<ir::ConstExpr>(&bin->rhs->node)
                                 : nullptr;
    if (meta == nullptr && (meta = TryGetNarrowSignalRead(bin->rhs.get(), design, sig)) != nullptr) {
      c = (bin->lhs != nullptr) ? std::get_if<ir::ConstExpr>(&bin->lhs->node) : nullptr;
    }
    if (meta == nullptr || c == nullptr || c->is_real) return {};
    const bool is_zero =
        c->is_unsized_fill ? (c->fill_bit == Bit4::kZero)
                           : (c->value.IsKnown() && c->value.Width() <= 64u &&
                              c->value.ToU64().value_or(1u) == 0u);
    if (is_zero) {
      return {.sig = sig,
              .kind = (bin->op == ir::IrBinaryOp::kNeq) ? DisablePredKind::kActiveHigh
                                                        : DisablePredKind::kLogNot};
    }
    const bool is_one =
        c->is_unsized_fill
            ? (c->fill_bit == Bit4::kOne && meta->width == 1u)
            : (c->value.IsKnown() && c->value.Width() <= 64u && c->value.ToU64().value_or(0u) == 1u);
    if (is_one && meta->width == 1u && !meta->is_signed) {
      return {.sig = sig,
              .kind = (bin->op == ir::IrBinaryOp::kNeq) ? DisablePredKind::kLogNot
                                                        : DisablePredKind::kActiveHigh};
    }
  }
  return {};
}

SvaFastCertResult CertifySvaFastExpr(const ir::IrExpr* expr, const SvaFastCertEnv& env,
                                     bool reading_preponed) noexcept {
  return CertifySvaFastExprImpl(expr, env, reading_preponed, /*in_history_arg=*/false);
}

}  // namespace svpp::sim::detail
