// =============================================================================
// svpp_sim/src/kernel_template_bc.hpp — Template-Compiled 4-State RTL Bytecode
// =============================================================================
//
// Compiles eligible narrow (`<= 64`-bit) 4-state `ProcessTemplate`s ONCE at
// `Kernel` initialization (and standalone narrow RTL processes) into a flat
// register-based 4-state `(val, xz)` bytecode VM with pre-resolved per-instance
// `BcSigBinding` / `BcWideSigBinding` / `BcArrayBinding` tables and unboxed
// 32-byte `NarrowWrite64` write logs.
// =============================================================================

/// @file kernel_template_bc.hpp
/// @brief Flat 4-state register bytecode ISA, pre-resolved signal/array bindings,
///        unboxed `NarrowWrite64` write log, and `TemplateBytecodeRuntime`.

#pragma once

#include <array>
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

/// Pre-resolved per-instance narrow signal binding for direct `StateBuffer` word indexing.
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

/// Pre-resolved per-instance wide (`> 64`-bit) read-only signal binding for slice extraction.
struct BcWideSigBinding {
  SignalId sig = SignalId::Invalid();
  uint32_t width = 0u;
  uint64_t word_offset = 0u;
};

/// Static wide signal slot type signature verified when binding a template instance.
struct BcWideSigMeta {
  uint32_t width = 0u;
};

/// Dimension descriptor for a fixed unpacked array bound into bytecode.
struct BcArrayDim {
  int32_t left = 0;
  int32_t right = 0;
  uint32_t count = 0u;
};

/// Pre-resolved per-instance fixed unpacked array binding (`elem_width <= 64`).
struct BcArrayBinding {
  static constexpr uint8_t kFlagSigned = 1u << 0;
  static constexpr uint8_t kFlagFourState = 1u << 1;

  ArrayId array = ArrayId::Invalid();
  uint32_t elem_count = 0u;
  uint64_t width_mask = 1u;
  uint8_t elem_width = 1u;
  uint8_t flags = 0u;
  uint16_t pad = 0u;

  [[nodiscard]] constexpr bool IsSigned() const noexcept { return (flags & kFlagSigned) != 0u; }
  [[nodiscard]] constexpr bool IsFourState() const noexcept {
    return (flags & kFlagFourState) != 0u;
  }
};

/// Static unpacked array slot signature verified when binding a template instance.
struct BcArrayMeta {
  uint8_t elem_width = 1u;
  uint8_t flags = 0u;
  uint8_t num_dims = 0u;
  uint8_t pad = 0u;
  uint32_t dim_offset = 0u;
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

/// Metadata for dynamic `SliceIrExpr` extraction on a `<= 64`-bit register (`kSliceDyn`).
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

/// Metadata for constant `> 64`-bit signal slice read down to `<= 64` bits (`kLoadWideSliceConst`).
struct BcWideConstSliceMeta {
  uint32_t bit_lo = 0u;
  uint16_t wide_slot = 0u;
  uint8_t width = 1u;
  uint8_t src_bit_offset = 0u;
  uint8_t write_width = 1u;
  uint8_t four_state = 1u;
};

/// Metadata for dynamic `> 64`-bit signal slice read down to `<= 64` bits (`kLoadWideSliceDyn`).
struct BcWideDynSliceMeta {
  int64_t clip_lo = 0;
  int64_t clip_hi = 0;
  int64_t cur_off = 0;
  int32_t base_lsb = 0;
  int32_t index_offset = 0;
  uint16_t wide_slot = 0u;
  uint8_t width = 1u;
  uint8_t idx_width = 32u;
  uint8_t flags = 0u;
};

/// Metadata for constant-index fixed array read (`kLoadArrConst`).
struct BcArrConstReadMeta {
  uint32_t linear = 0u;
  uint16_t arr_slot = 0u;
  uint16_t pad = 0u;
};

/// Metadata for dynamic 1D or multi-dimensional fixed array read (`kLoadArrDyn`).
struct BcArrReadMeta {
  static constexpr uint8_t kMaxDims = 8u;

  uint16_t arr_slot = 0u;
  uint8_t num_dims = 1u;
  uint8_t idx_signed_mask = 0u;
  std::array<uint16_t, kMaxDims> idx_regs{};
  std::array<uint8_t, kMaxDims> idx_widths{};
};

/// Metadata for IEEE 1800-2023 §11.4.13 inclusive range `[lo:hi]` check (`kInsideRange`).
struct BcInsideRangeMeta {
  static constexpr uint8_t kLhsSigned = 1u << 0;
  static constexpr uint8_t kLoSigned = 1u << 1;
  static constexpr uint8_t kHiSigned = 1u << 2;

  uint16_t lhs_reg = 0u;
  uint8_t lhs_width = 1u;
  uint8_t lo_width = 1u;
  uint8_t hi_width = 1u;
  uint8_t flags = 0u;
};

/// Pure bit-vector system function sub-opcodes for `BcOp::kSysFunc`.
enum class BcSysFuncOp : uint8_t {
  kOneHot = 0,
  kOneHot0,
  kCountOnes,
  kIsUnknown,
  kClog2,
};

/// Flat 4-state register bytecode opcodes.
enum class BcOp : uint8_t {
  kConst = 0,           ///< `regs[dst] = consts[imm]`
  kLoadSig,             ///< `regs[dst] = Signal(bindings[imm])` (shadow + force aware)
  kLoadWideSliceConst,  ///< `regs[dst] = WideSliceConst(wide_bindings, wide_const_slices[imm])`
  kLoadWideSliceDyn,    ///< `regs[dst] = WideSliceDyn(wide_bindings, regs[src1], wide_dyn_slices[imm])`
  kLoadArrConst,        ///< `regs[dst] = ArrayElem(arr_bindings, arr_const_reads[imm])`
  kLoadArrDyn,          ///< `regs[dst] = ArrayElemDyn(arr_bindings, regs, arr_read_metas[imm])`
  kMove,                ///< `regs[dst] = regs[src1]`
  kResize,              ///< `regs[dst] = ResizeFast4(regs[src1], src2->width, flags)`
  kCast2State,          ///< `regs[dst] = {val & ~xz, 0}`
  kUnary,               ///< `regs[dst] = Unary(subop, regs[src1], width, flags)`
  kBinary,              ///< `regs[dst] = Binary(subop, regs[src1], regs[src2], width, flags)`
  kSysFunc,             ///< `regs[dst] = PureSysFunc(subop, regs[src1], width)`
  kInsideRange,         ///< `regs[dst] = regs[dst] || InsideRange(lhs, regs[src1], regs[src2])`
  kTernarySelect,       ///< `regs[dst] = Select4(cond=regs[imm], t=regs[src1], e=regs[src2], width)`
  kSliceConst,          ///< `regs[dst] = (regs[src1] >> subop) & mask(width)`
  kSliceDyn,            ///< `regs[dst] = DynSlice(base=regs[src1], idx=regs[src2], slice_metas[imm])`
  kConcatAccum,         ///< `regs[dst] = (regs[dst] << width) | (regs[src1] & mask(width))`
  kReplicate,           ///< `regs[dst] = Replicate(regs[src1], unit_w=width, count=src2)`
  kJump,                ///< `pc = imm`
  kJumpIfFalse,         ///< `if ((regs[src1].val & ~regs[src1].xz) == 0) pc = imm` (F or X)
  kJumpIfTrue,          ///< `if ((regs[src1].val & ~regs[src1].xz) != 0) pc = imm` (known 1 only)
  kJumpIfKnownFalse,    ///< `if (regs[src1].val == 0 && regs[src1].xz == 0) pc = imm` (known 0 only)
  kCaseEqJump,          ///< `if (CaseMatch(subop, regs[src1], regs[src2], width)) pc = imm`
  kStoreLocal,          ///< `regs[dst] = AssignLocal(regs[src1], width, flags)`
  kStoreLocalSlice,     ///< Update constant slice `[subop +: width]` of local `regs[dst]`
  kStoreLocalDynSl,     ///< Update dynamic slice `[regs[src2] +: width]` of local `regs[dst]`
  kStoreSigBlock,       ///< Blocking write full (`src2==0`) or const slice `[subop +: src2]`
  kStoreSigBlockDyn,    ///< Blocking write dynamic slice `[regs[src2] +: width]`
  kStoreSigNba,         ///< NBA write full (`src2==0`) or const slice `[subop +: src2]`
  kStoreSigNbaDyn,      ///< NBA write dynamic slice `[regs[src2] +: width]`
  kStoreNetCont,        ///< Continuous-assign net-driver write from `regs[src1]`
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
  std::vector<BcWideConstSliceMeta> wide_const_slices;
  std::vector<BcWideDynSliceMeta> wide_dyn_slices;
  std::vector<BcArrConstReadMeta> arr_const_reads;
  std::vector<BcArrReadMeta> arr_read_metas;
  std::vector<BcInsideRangeMeta> inside_range_metas;
  std::vector<SignalId> template_sig_refs;
  std::vector<BcSigMeta> sig_metas;
  std::vector<SignalId> template_wide_sig_refs;
  std::vector<BcWideSigMeta> wide_sig_metas;
  std::vector<ArrayId> template_arr_refs;
  std::vector<BcArrayMeta> arr_metas;
  std::vector<BcArrayDim> array_dims;
  std::vector<BcLocalMeta> local_metas;
  uint64_t written_local_mask = 0u;
  uint16_t num_regs = 0u;
  uint16_t num_locals = 0u;
  bool repack_all_locals = false;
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
  static constexpr uint16_t kMaxWideSigBindings = 256u;
  static constexpr uint16_t kMaxArrayBindings = 256u;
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

  [[nodiscard]] std::span<const BcWideSigBinding> WideBindingsForProcess(
      ProcessId pid) const noexcept {
    if (!HasProcessProgram(pid)) {
      return {};
    }
    const size_t idx = pid.Index();
    const uint32_t cnt = proc_wide_binding_count_[idx];
    if (cnt == 0u) return {};
    const uint32_t off = proc_wide_binding_offset_[idx];
    return std::span<const BcWideSigBinding>(all_wide_bindings_.data() + off, cnt);
  }

  [[nodiscard]] std::span<const BcArrayBinding> ArrayBindingsForProcess(
      ProcessId pid) const noexcept {
    if (!HasProcessProgram(pid)) {
      return {};
    }
    const size_t idx = pid.Index();
    const uint32_t cnt = proc_arr_binding_count_[idx];
    if (cnt == 0u) return {};
    const uint32_t off = proc_arr_binding_offset_[idx];
    return std::span<const BcArrayBinding>(all_arr_bindings_.data() + off, cnt);
  }

  [[nodiscard]] uint32_t CompiledProgramCount() const noexcept {
    return static_cast<uint32_t>(programs_.size());
  }

  [[nodiscard]] uint32_t CompiledTemplateProgramCount() const noexcept {
    return compiled_template_programs_;
  }

  [[nodiscard]] uint32_t CompiledStandaloneFallbackCount() const noexcept {
    return compiled_standalone_fallbacks_;
  }

  [[nodiscard]] uint32_t CompiledProcessCount() const noexcept { return compiled_process_count_; }

  [[nodiscard]] std::span<const BcProgram> Programs() const noexcept { return programs_; }
  [[nodiscard]] std::span<const uint32_t> TemplateToProgram() const noexcept {
    return template_to_program_;
  }
  [[nodiscard]] std::span<const uint32_t> ProcToProgram() const noexcept {
    return proc_to_program_;
  }
  [[nodiscard]] std::span<const uint32_t> ProcBindingOffset() const noexcept {
    return proc_binding_offset_;
  }
  [[nodiscard]] std::span<const uint32_t> ProcBindingCount() const noexcept {
    return proc_binding_count_;
  }
  [[nodiscard]] std::span<const BcSigBinding> AllBindings() const noexcept { return all_bindings_; }
  [[nodiscard]] std::span<const uint32_t> ProcWideBindingOffset() const noexcept {
    return proc_wide_binding_offset_;
  }
  [[nodiscard]] std::span<const uint32_t> ProcWideBindingCount() const noexcept {
    return proc_wide_binding_count_;
  }
  [[nodiscard]] std::span<const BcWideSigBinding> AllWideBindings() const noexcept {
    return all_wide_bindings_;
  }
  [[nodiscard]] std::span<const uint32_t> ProcArrBindingOffset() const noexcept {
    return proc_arr_binding_offset_;
  }
  [[nodiscard]] std::span<const uint32_t> ProcArrBindingCount() const noexcept {
    return proc_arr_binding_count_;
  }
  [[nodiscard]] std::span<const BcArrayBinding> AllArrBindings() const noexcept {
    return all_arr_bindings_;
  }

  /// Replaces internal tables with pre-validated hydrated data from the derived-exec cache.
  void LoadHydrated(std::vector<BcProgram> programs, std::vector<uint32_t> template_to_program,
                    std::vector<uint32_t> proc_to_program,
                    std::vector<uint32_t> proc_binding_offset,
                    std::vector<uint32_t> proc_binding_count,
                    std::vector<BcSigBinding> all_bindings,
                    std::vector<uint32_t> proc_wide_binding_offset,
                    std::vector<uint32_t> proc_wide_binding_count,
                    std::vector<BcWideSigBinding> all_wide_bindings,
                    std::vector<uint32_t> proc_arr_binding_offset,
                    std::vector<uint32_t> proc_arr_binding_count,
                    std::vector<BcArrayBinding> all_arr_bindings,
                    uint32_t compiled_template_programs, uint32_t compiled_standalone_fallbacks,
                    uint32_t compiled_process_count) noexcept {
    programs_ = std::move(programs);
    template_to_program_ = std::move(template_to_program);
    proc_to_program_ = std::move(proc_to_program);
    proc_binding_offset_ = std::move(proc_binding_offset);
    proc_binding_count_ = std::move(proc_binding_count);
    all_bindings_ = std::move(all_bindings);
    proc_wide_binding_offset_ = std::move(proc_wide_binding_offset);
    proc_wide_binding_count_ = std::move(proc_wide_binding_count);
    all_wide_bindings_ = std::move(all_wide_bindings);
    proc_arr_binding_offset_ = std::move(proc_arr_binding_offset);
    proc_arr_binding_count_ = std::move(proc_arr_binding_count);
    all_arr_bindings_ = std::move(all_arr_bindings);
    compiled_template_programs_ = compiled_template_programs;
    compiled_standalone_fallbacks_ = compiled_standalone_fallbacks;
    compiled_process_count_ = compiled_process_count;
  }

 private:
  std::vector<BcProgram> programs_;
  std::vector<uint32_t> template_to_program_;
  std::vector<uint32_t> proc_to_program_;
  std::vector<uint32_t> proc_binding_offset_;
  std::vector<uint32_t> proc_binding_count_;
  std::vector<BcSigBinding> all_bindings_;
  std::vector<uint32_t> proc_wide_binding_offset_;
  std::vector<uint32_t> proc_wide_binding_count_;
  std::vector<BcWideSigBinding> all_wide_bindings_;
  std::vector<uint32_t> proc_arr_binding_offset_;
  std::vector<uint32_t> proc_arr_binding_count_;
  std::vector<BcArrayBinding> all_arr_bindings_;
  uint32_t compiled_template_programs_ = 0u;
  uint32_t compiled_standalone_fallbacks_ = 0u;
  uint32_t compiled_process_count_ = 0u;
};

}  // namespace svpp::sim::detail
