// =============================================================================
// svpp_sim/src/kernel_template_bc_internal.hpp — Private Bytecode Compiler Seam
// =============================================================================

/// @file kernel_template_bc_internal.hpp
/// @brief Private `BcCompiler` declaration shared between `kernel_template_bc.cpp`,
///        `kernel_template_bc_ops.cpp`, `kernel_template_bc_stmt.cpp`, and
///        `kernel_template_bc_build.cpp`.

#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <variant>
#include <vector>

#include "kernel_fastpath_4s.hpp"
#include "kernel_internal.hpp"
#include "kernel_template_bc.hpp"

namespace svpp::sim::detail {

struct BcType {
  uint8_t width = 1u;
  bool is_signed = false;
};

struct BcExprRes {
  uint16_t reg = 0u;
  BcType type{};
};

struct LoopPatchFrame {
  std::vector<uint32_t> break_pcs;
  std::vector<uint32_t> continue_pcs;
};

[[nodiscard]] constexpr uint8_t PackBcSigFlags(const SignalLayout& lay) noexcept {
  uint8_t f = 0u;
  if (lay.is_signed) f |= BcSigBinding::kFlagSigned;
  if (lay.four_state) f |= BcSigBinding::kFlagFourState;
  if (lay.word_count == 2u) f |= BcSigBinding::kFlagTwoWords;
  return f;
}

[[nodiscard]] constexpr uint8_t PackBcArrayFlags(const ir::SimArray& arr) noexcept {
  uint8_t f = 0u;
  if (arr.elem_signed) f |= BcArrayBinding::kFlagSigned;
  if (arr.elem_four_state) f |= BcArrayBinding::kFlagFourState;
  return f;
}

[[nodiscard]] inline std::optional<int64_t> TryEvalConstSliceIndex(
    const ir::SliceIrExpr& st) noexcept {
  if (st.lsb_expr == nullptr) {
    return int64_t{0};
  }
  const auto* ce = std::get_if<ir::ConstExpr>(&st.lsb_expr->node);
  if (ce == nullptr || ce->is_unsized_fill || ce->is_real || !ce->value.IsKnown() ||
      ce->value.Width() == 0u || ce->value.Width() > 64u) {
    return std::nullopt;
  }
  const Fast4Val cv = UnpackLogic4ToFast4(ce->value);
  return cv.is_signed ? Fast4SignExtend64(cv.val, cv.width) : static_cast<int64_t>(cv.val);
}

[[nodiscard]] inline int64_t ComputePhysSliceLsb(const ir::SliceIrExpr& st,
                                                 int64_t raw_idx) noexcept {
  const int64_t adj = AddI64Wrap(raw_idx, static_cast<int64_t>(st.index_offset));
  if (st.raw_zero_based) {
    return adj;
  }
  return st.base_descending ? SubI64Wrap(adj, static_cast<int64_t>(st.base_lsb))
                            : SubI64Wrap(static_cast<int64_t>(st.base_lsb), adj);
}

class BcCompiler {
 public:
  BcCompiler(const ir::SimDesign& design, const StateBuffer& state,
             const std::vector<ir::LocalSlotMeta>& locals, std::span<const SignalId> sig_map,
             std::span<const ArrayId> arr_map, BcProgram& prog);

  [[nodiscard]] bool Ok() const noexcept { return !failed_; }
  bool CompileContNet(const ir::IrExpr& rhs, uint32_t target_width);
  bool CompileBody(const ir::IrStmt& body);

 private:
  [[nodiscard]] uint16_t AllocTemp() noexcept;
  uint32_t Emit(const BcInst& inst);
  void PatchImm(uint32_t pc, uint16_t target) noexcept {
    if (!failed_ && pc < prog_.code.size()) prog_.code[pc].imm = target;
  }
  uint16_t AddConst(uint64_t val, uint64_t xz, uint32_t w);
  uint16_t RegisterSigRef(SignalId raw_sig);
  uint16_t RegisterWideSigRef(SignalId raw_sig);
  uint16_t RegisterArrayRef(ArrayId raw_arr);
  [[nodiscard]] uint32_t InferRawWidth(const ir::IrExpr& expr) noexcept;
  [[nodiscard]] BcType InferType(const ir::IrExpr& expr) noexcept;
  uint16_t EmitResizeInto(uint16_t dst, uint16_t src, BcType src_t, uint32_t dst_w, bool dst_sg);
  uint16_t EmitResizeTemp(const BcExprRes& src, uint32_t dst_w, bool dst_sg);
  uint16_t EmitResizeForAssign(const BcExprRes& rhs, uint32_t target_w);
  BcExprRes CompileWideSliceExpr(const ir::SliceIrExpr& outer);
  BcExprRes CompileSysFuncExpr(const ir::SysFuncIrExpr& node);
  BcExprRes CompileInsideExpr(const ir::InsideIrExpr& node);
  BcExprRes CompileArrayReadExpr(const ir::ArrayReadExpr& node);
  BcExprRes CompileExpr(const ir::IrExpr& expr, std::optional<uint32_t> ctx_w = std::nullopt,
                        std::optional<bool> ctx_sg = std::nullopt);
  static std::optional<ClippedSlice> ResolveStaticSlice(const ir::BitSliceTarget& leaf,
                                                        uint32_t target_w) noexcept;
  void CompileStoreLval(const ir::IrLvalue& lv, const BcExprRes& rhs, bool non_blocking);
  void CompileStmt(const ir::IrStmt& stmt);

  const ir::SimDesign& design_;
  const StateBuffer& state_;
  const std::vector<ir::LocalSlotMeta>& locals_;
  std::span<const SignalId> sig_map_;
  std::span<const ArrayId> arr_map_;
  BcProgram& prog_;
  std::vector<LoopPatchFrame> loops_;
  uint16_t next_temp_ = 0u;
  uint16_t max_regs_used_ = 0u;
  bool failed_ = false;
};

}  // namespace svpp::sim::detail
