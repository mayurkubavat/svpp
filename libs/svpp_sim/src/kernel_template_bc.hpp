// =============================================================================
// svpp_sim/src/kernel_template_bc.hpp — Template-Compiled 4-State RTL Bytecode
// =============================================================================
//
// Compiles eligible narrow (`<= 64`-bit) 4-state `ProcessTemplate`s ONCE at
// `Kernel` initialization (and standalone narrow RTL processes) into a flat
// register-based 4-state `(val, xz)` bytecode VM with pre-resolved per-instance
// `BcSigBinding` tables and unboxed 32-byte `NarrowWrite64` write logs.
// =============================================================================

/// @file kernel_template_bc.hpp
/// @brief Flat 4-state register bytecode ISA, pre-resolved signal bindings,
///        unboxed `NarrowWrite64` write log, and `TemplateBytecodeRuntime`.

#pragma once

#include <cstdint>
#include <limits>
#include <span>
#include <vector>

#include "svpp/base/ids.hpp"
#include "svpp/base/state_buffer.hpp"
#include "svpp/ir/design.hpp"
#include "svpp/ir/partition.hpp"

namespace svpp::sim::detail {

/// Compact 32-byte unboxed write record for narrow (`<= 64`-bit) 4-state RTL commits.
struct NarrowWrite64 {
  SignalId sig = SignalId::Invalid();
  ProcessId driver = ProcessId::Invalid();
  uint64_t val = 0u;
  uint64_t xz = 0u;
  uint8_t width = 0u;
  uint8_t is_signed = 0u;
  uint8_t slice_lsb = 0u;    ///< 0 when full-width.
  uint8_t slice_width = 0u;  ///< 0 => full-width write; >0 => partial slice `[slice_lsb +: width]`.
};
static_assert(sizeof(NarrowWrite64) == 32u, "NarrowWrite64 must remain compact (32 B)");

/// Cache-line-isolated unboxed 64-bit write log paired 1-to-1 with `SimWriteLog`.
struct alignas(128) NarrowWriteLog {
  std::vector<NarrowWrite64> narrow_blocking_writes;
  std::vector<NarrowWrite64> narrow_nba_writes;

  void Clear() noexcept {
    narrow_blocking_writes.clear();
    narrow_nba_writes.clear();
  }
};
static_assert(alignof(NarrowWriteLog) == 128u, "NarrowWriteLog must be 128-byte aligned");

/// 16-byte register-file slot holding a normalized `<= 64`-bit 4-state value.
struct BcReg {
  uint64_t val = 0u;
  uint64_t xz = 0u;
};

/// Pre-resolved per-instance signal binding for direct `StateBuffer` word indexing.
struct BcSigBinding {
  static constexpr uint8_t kFlagSigned = 1u << 0;
  static constexpr uint8_t kFlagFourState = 1u << 1;
  static constexpr uint8_t kFlagTwoWords = 1u << 2;

  SignalId sig = SignalId::Invalid();
  uint32_t word_offset = 0u;
  uint64_t width_mask = 1u;
  uint8_t width = 1u;
  uint8_t flags = 0u;
  uint16_t pad = 0u;

  [[nodiscard]] constexpr bool IsSigned() const noexcept { return (flags & kFlagSigned) != 0u; }
  [[nodiscard]] constexpr bool IsFourState() const noexcept {
    return (flags & kFlagFourState) != 0u;
  }
  [[nodiscard]] constexpr bool IsTwoWords() const noexcept { return (flags & kFlagTwoWords) != 0u; }
};

/// Static signal slot type signature verified when binding a template instance.
struct BcSigMeta {
  uint8_t width = 1u;
  uint8_t flags = 0u;
};

/// Static local variable slot metadata for entry/exit sync with `ProcRuntime::locals`.
struct BcLocalMeta {
  uint8_t width = 1u;
  uint8_t flags = 0u;
};

/// Metadata for dynamic `SliceIrExpr` extraction (`kSliceDyn`).
struct BcSliceMeta {
  static constexpr uint8_t kRawZeroBased = 1u << 0;
  static constexpr uint8_t kBaseDescending = 1u << 1;
  static constexpr uint8_t kFourState = 1u << 2;
  static constexpr uint8_t kIdxSigned = 1u << 3;

  int32_t base_lsb = 0;
  int32_t index_offset = 0;
  uint8_t base_width = 1u;
  uint8_t width = 1u;
  uint8_t idx_width = 32u;
  uint8_t flags = 0u;
};

/// Flat 4-state register bytecode opcodes.
enum class BcOp : uint8_t {
  kConst = 0,         ///< `regs[dst] = consts[imm]`
  kLoadSig,           ///< `regs[dst] = Signal(bindings[imm])` (shadow + force aware)
  kMove,              ///< `regs[dst] = regs[src1]`
  kResize,            ///< `regs[dst] = ResizeFast4(regs[src1], src2->width, flags)`
  kCast2State,        ///< `regs[dst] = {val & ~xz, 0}`
  kUnary,             ///< `regs[dst] = Unary(subop, regs[src1], width, flags)`
  kBinary,            ///< `regs[dst] = Binary(subop, regs[src1], regs[src2], width, flags)`
  kTernarySelect,     ///< `regs[dst] = Select4(cond=regs[imm], t=regs[src1], e=regs[src2], width)`
  kSliceConst,        ///< `regs[dst] = (regs[src1] >> subop) & mask(width)`
  kSliceDyn,          ///< `regs[dst] = DynSlice(base=regs[src1], idx=regs[src2], slice_metas[imm])`
  kConcatAccum,       ///< `regs[dst] = (regs[dst] << width) | (regs[src1] & mask(width))`
  kReplicate,         ///< `regs[dst] = Replicate(regs[src1], unit_w=width, count=src2)`
  kJump,              ///< `pc = imm`
  kJumpIfFalse,       ///< `if (!IsTrue(regs[src1])) pc = imm`
  kCaseEqJump,        ///< `if (CaseMatch(subop, regs[src1], regs[src2], width)) pc = imm`
  kStoreLocal,        ///< `regs[dst] = AssignLocal(regs[src1], width, flags)`
  kStoreLocalSlice,   ///< Update constant slice `[subop +: width]` of local `regs[dst]`
  kStoreLocalDynSl,   ///< Update dynamic slice `[regs[src2] +: width]` of local `regs[dst]`
  kStoreSigBlock,     ///< Blocking write full (`src2==0`) or const slice `[subop +: src2]`
  kStoreSigBlockDyn,  ///< Blocking write dynamic slice `[regs[src2] +: width]`
  kStoreSigNba,       ///< NBA write full (`src2==0`) or const slice `[subop +: src2]`
  kStoreSigNbaDyn,    ///< NBA write dynamic slice `[regs[src2] +: width]`
  kStoreNetCont,      ///< Continuous-assign net-driver write from `regs[src1]`
};

/// Compact 12-byte flat register-VM instruction (zero `std::variant`, zero pointers).
struct BcInst {
  static constexpr uint8_t kFlagDstSigned = 1u << 0;
  static constexpr uint8_t kFlagSrcSigned = 1u << 1;
  static constexpr uint8_t kFlagFourState = 1u << 2;

  BcOp op = BcOp::kConst;
  uint8_t subop = 0u;
  uint8_t width = 1u;
  uint8_t flags = 0u;
  uint16_t dst = 0u;
  uint16_t src1 = 0u;
  uint16_t src2 = 0u;
  uint16_t imm = 0u;
};
static_assert(sizeof(BcInst) == 12u, "BcInst must remain 12 bytes");

/// Compiled flat bytecode program shared across all instances of a `ProcessTemplate`
/// (or owned by a standalone narrow RTL process).
struct BcProgram {
  std::vector<BcInst> code;
  std::vector<BcReg> consts;
  std::vector<BcSliceMeta> slice_metas;
  std::vector<SignalId> template_sig_refs;
  std::vector<BcSigMeta> sig_metas;
  std::vector<BcLocalMeta> local_metas;
  uint16_t num_regs = 0u;
  uint16_t num_locals = 0u;
  bool has_blocking_sig_writes = false;
  bool is_cont_net = false;
  bool from_template = false;
};

/// Per-Kernel compiled template & standalone bytecode program pool and flat binding arena.
class TemplateBytecodeRuntime {
 public:
  static constexpr uint32_t kInvalidProgram = std::numeric_limits<uint32_t>::max();
  static constexpr uint16_t kMaxRegs = 256u;
  static constexpr uint16_t kMaxSigBindings = 256u;
  static constexpr uint32_t kMaxCodeSize = 65530u;

  /// Compiles each eligible `ProcessTemplate` ONCE and binds every eligible process instance.
  void Build(const ir::SimDesign& design, const StateBuffer& state,
             const DesignLayoutCertificate& cert, const ir::PartitionPlan& plan);

  [[nodiscard]] bool HasProcessProgram(ProcessId pid) const noexcept {
    return pid.IsValid() && pid.Index() < proc_to_program_.size() &&
           proc_to_program_[pid.Index()] != kInvalidProgram;
  }

  [[nodiscard]] const BcProgram* ProgramForProcess(ProcessId pid) const noexcept {
    if (!HasProcessProgram(pid)) {
      return nullptr;
    }
    return &programs_[proc_to_program_[pid.Index()]];
  }

  [[nodiscard]] std::span<const BcSigBinding> BindingsForProcess(ProcessId pid) const noexcept {
    if (!HasProcessProgram(pid)) {
      return {};
    }
    const size_t idx = pid.Index();
    const uint32_t off = proc_binding_offset_[idx];
    const uint32_t cnt = proc_binding_count_[idx];
    return std::span<const BcSigBinding>(all_bindings_.data() + off, cnt);
  }

  [[nodiscard]] uint32_t CompiledProgramCount() const noexcept {
    return static_cast<uint32_t>(programs_.size());
  }

  [[nodiscard]] uint32_t CompiledTemplateProgramCount() const noexcept {
    return compiled_template_programs_;
  }

  [[nodiscard]] uint32_t CompiledProcessCount() const noexcept { return compiled_process_count_; }

 private:
  std::vector<BcProgram> programs_;
  std::vector<uint32_t> template_to_program_;
  std::vector<uint32_t> proc_to_program_;
  std::vector<uint32_t> proc_binding_offset_;
  std::vector<uint32_t> proc_binding_count_;
  std::vector<BcSigBinding> all_bindings_;
  uint32_t compiled_template_programs_ = 0u;
  uint32_t compiled_process_count_ = 0u;
};

}  // namespace svpp::sim::detail
