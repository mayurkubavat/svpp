// =============================================================================
// svpp_sim/src/kernel_template_bc_internal.hpp — Private Bytecode Compiler Seam
// =============================================================================

/// @file kernel_template_bc_internal.hpp
/// @brief Private `BcCompiler` declaration shared between `kernel_template_bc.cpp`
///        and `kernel_template_bc_stmt.cpp`.

#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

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

class BcCompiler {
 public:
  BcCompiler(const ir::SimDesign& design, const StateBuffer& state,
             const std::vector<ir::LocalSlotMeta>& locals, std::span<const SignalId> sig_map,
             BcProgram& prog);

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
  [[nodiscard]] BcType InferType(const ir::IrExpr& expr) noexcept;
  uint16_t EmitResizeInto(uint16_t dst, uint16_t src, BcType src_t, uint32_t dst_w, bool dst_sg);
  uint16_t EmitResizeTemp(const BcExprRes& src, uint32_t dst_w, bool dst_sg);
  uint16_t EmitResizeForAssign(const BcExprRes& rhs, uint32_t target_w);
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
  BcProgram& prog_;
  std::vector<LoopPatchFrame> loops_;
  uint16_t next_temp_ = 0u;
  uint16_t max_regs_used_ = 0u;
  bool failed_ = false;
};

}  // namespace svpp::sim::detail
