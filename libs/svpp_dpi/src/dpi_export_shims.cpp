// =============================================================================
// libs/svpp_dpi/src/dpi_export_shims.cpp — IEEE 1800-2023 §35.8 Real C Export Shims
// =============================================================================
//
// Provides 64 static compiled-in C export trampoline stubs (`svpp_dpi_get_export_shim`)
// that expose real callable C function pointers for `export "DPI-C"` SV functions
// and tasks with full IEEE-754 `real`/`shortreal`, >6-arg, `string`, open-array,
// `output`/`inout`, `svSetScope`/`svGetScope`, and cooperative fiber suspension
// support — with zero runtime JIT / W^X pages.
// =============================================================================

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "dpi_internal.hpp"

extern "C" {

struct SvppDpiShimRet {
  uint64_t gpr0;
  uint64_t fpr0;
};

void svpp_dpi_dispatch_export_shim(uint32_t slot, const uint64_t* gpr, const uint64_t* fpr,
                                   const uint8_t* caller_stack, SvppDpiShimRet* ret);

}  // extern "C"

#if defined(__APPLE__)
#define SVPP_SHIM_SYM(name) "_" #name
#else
#define SVPP_SHIM_SYM(name) #name
#endif

#if defined(__aarch64__)

__asm__(
    ".text\n"
    ".globl " SVPP_SHIM_SYM(svpp_dpi_export_shim_common) "\n"
    ".p2align 2\n"
    SVPP_SHIM_SYM(svpp_dpi_export_shim_common) ":\n"
    "  sub sp, sp, #160\n"
    "  stp x29, x30, [sp, #0]\n"
    "  mov x29, sp\n"
    "  stp x0, x1, [sp, #16]\n"
    "  stp x2, x3, [sp, #32]\n"
    "  stp x4, x5, [sp, #48]\n"
    "  stp x6, x7, [sp, #64]\n"
    "  stp d0, d1, [sp, #80]\n"
    "  stp d2, d3, [sp, #96]\n"
    "  stp d4, d5, [sp, #112]\n"
    "  stp d6, d7, [sp, #128]\n"
    "  str xzr, [sp, #144]\n"
    "  str xzr, [sp, #152]\n"
    "  mov x0, x16\n"
    "  add x1, sp, #16\n"
    "  add x2, sp, #80\n"
    "  add x3, sp, #160\n"
    "  add x4, sp, #144\n"
    "  bl " SVPP_SHIM_SYM(svpp_dpi_dispatch_export_shim) "\n"
    "  ldr x0, [sp, #144]\n"
    "  ldr d0, [sp, #152]\n"
    "  ldp x29, x30, [sp, #0]\n"
    "  add sp, sp, #160\n"
    "  ret\n");

#define SVPP_DEFINE_SHIM(N)                       \
  extern "C" void svpp_dpi_export_shim_##N(void); \
  __asm__(".text\n"                                                  \
          ".globl " SVPP_SHIM_SYM(svpp_dpi_export_shim_##N) "\n"     \
          ".p2align 2\n" SVPP_SHIM_SYM(svpp_dpi_export_shim_##N) ":\n" \
          "  mov x16, #" #N "\n"                                     \
          "  b " SVPP_SHIM_SYM(svpp_dpi_export_shim_common) "\n");

#elif defined(__x86_64__)

__asm__(
    ".text\n"
    ".globl " SVPP_SHIM_SYM(svpp_dpi_export_shim_common) "\n"
    ".p2align 4\n"
    SVPP_SHIM_SYM(svpp_dpi_export_shim_common) ":\n"
    "  pushq %rbp\n"
    "  movq %rsp, %rbp\n"
    "  subq $144, %rsp\n"
    "  movq %rdi, 0(%rsp)\n"
    "  movq %rsi, 8(%rsp)\n"
    "  movq %rdx, 16(%rsp)\n"
    "  movq %rcx, 24(%rsp)\n"
    "  movq %r8, 32(%rsp)\n"
    "  movq %r9, 40(%rsp)\n"
    "  movsd %xmm0, 48(%rsp)\n"
    "  movsd %xmm1, 56(%rsp)\n"
    "  movsd %xmm2, 64(%rsp)\n"
    "  movsd %xmm3, 72(%rsp)\n"
    "  movsd %xmm4, 80(%rsp)\n"
    "  movsd %xmm5, 88(%rsp)\n"
    "  movsd %xmm6, 96(%rsp)\n"
    "  movsd %xmm7, 104(%rsp)\n"
    "  movq $0, 112(%rsp)\n"
    "  movq $0, 120(%rsp)\n"
    "  movq %r11, %rdi\n"
    "  leaq 0(%rsp), %rsi\n"
    "  leaq 48(%rsp), %rdx\n"
    "  leaq 16(%rbp), %rcx\n"
    "  leaq 112(%rsp), %r8\n"
    "  call " SVPP_SHIM_SYM(svpp_dpi_dispatch_export_shim) "\n"
    "  movq 112(%rsp), %rax\n"
    "  movsd 120(%rsp), %xmm0\n"
    "  movq %rbp, %rsp\n"
    "  popq %rbp\n"
    "  ret\n");

#define SVPP_DEFINE_SHIM(N)                       \
  extern "C" void svpp_dpi_export_shim_##N(void); \
  __asm__(".text\n"                                                    \
          ".globl " SVPP_SHIM_SYM(svpp_dpi_export_shim_##N) "\n"       \
          ".p2align 4\n" SVPP_SHIM_SYM(svpp_dpi_export_shim_##N) ":\n" \
          "  movq $" #N ", %r11\n"                                     \
          "  jmp " SVPP_SHIM_SYM(svpp_dpi_export_shim_common) "\n");

#else
#define SVPP_DEFINE_SHIM(N) \
  extern "C" void svpp_dpi_export_shim_##N(void) {}
#endif

// clang-format off
#define SVPP_DEFINE_SHIM_8(BASE, A, B, C, D, E, F, G, H) \
  SVPP_DEFINE_SHIM(A)                                    \
  SVPP_DEFINE_SHIM(B)                                    \
  SVPP_DEFINE_SHIM(C)                                    \
  SVPP_DEFINE_SHIM(D)                                    \
  SVPP_DEFINE_SHIM(E)                                    \
  SVPP_DEFINE_SHIM(F)                                    \
  SVPP_DEFINE_SHIM(G)                                    \
  SVPP_DEFINE_SHIM(H)
// clang-format on

SVPP_DEFINE_SHIM_8(0, 0, 1, 2, 3, 4, 5, 6, 7)
SVPP_DEFINE_SHIM_8(8, 8, 9, 10, 11, 12, 13, 14, 15)
SVPP_DEFINE_SHIM_8(16, 16, 17, 18, 19, 20, 21, 22, 23)
SVPP_DEFINE_SHIM_8(24, 24, 25, 26, 27, 28, 29, 30, 31)
SVPP_DEFINE_SHIM_8(32, 32, 33, 34, 35, 36, 37, 38, 39)
SVPP_DEFINE_SHIM_8(40, 40, 41, 42, 43, 44, 45, 46, 47)
SVPP_DEFINE_SHIM_8(48, 48, 49, 50, 51, 52, 53, 54, 55)
SVPP_DEFINE_SHIM_8(56, 56, 57, 58, 59, 60, 61, 62, 63)

namespace svpp::dpi::detail {

namespace {

constexpr size_t kMaxExportShims = 64u;
constexpr size_t kExportStrRing = 64u;

using ShimFnPtr = void (*)();

const std::array<ShimFnPtr, kMaxExportShims>& ShimTable() noexcept {
  static const std::array<ShimFnPtr, kMaxExportShims> kTable = {
      &svpp_dpi_export_shim_0,  &svpp_dpi_export_shim_1,  &svpp_dpi_export_shim_2,
      &svpp_dpi_export_shim_3,  &svpp_dpi_export_shim_4,  &svpp_dpi_export_shim_5,
      &svpp_dpi_export_shim_6,  &svpp_dpi_export_shim_7,  &svpp_dpi_export_shim_8,
      &svpp_dpi_export_shim_9,  &svpp_dpi_export_shim_10, &svpp_dpi_export_shim_11,
      &svpp_dpi_export_shim_12, &svpp_dpi_export_shim_13, &svpp_dpi_export_shim_14,
      &svpp_dpi_export_shim_15, &svpp_dpi_export_shim_16, &svpp_dpi_export_shim_17,
      &svpp_dpi_export_shim_18, &svpp_dpi_export_shim_19, &svpp_dpi_export_shim_20,
      &svpp_dpi_export_shim_21, &svpp_dpi_export_shim_22, &svpp_dpi_export_shim_23,
      &svpp_dpi_export_shim_24, &svpp_dpi_export_shim_25, &svpp_dpi_export_shim_26,
      &svpp_dpi_export_shim_27, &svpp_dpi_export_shim_28, &svpp_dpi_export_shim_29,
      &svpp_dpi_export_shim_30, &svpp_dpi_export_shim_31, &svpp_dpi_export_shim_32,
      &svpp_dpi_export_shim_33, &svpp_dpi_export_shim_34, &svpp_dpi_export_shim_35,
      &svpp_dpi_export_shim_36, &svpp_dpi_export_shim_37, &svpp_dpi_export_shim_38,
      &svpp_dpi_export_shim_39, &svpp_dpi_export_shim_40, &svpp_dpi_export_shim_41,
      &svpp_dpi_export_shim_42, &svpp_dpi_export_shim_43, &svpp_dpi_export_shim_44,
      &svpp_dpi_export_shim_45, &svpp_dpi_export_shim_46, &svpp_dpi_export_shim_47,
      &svpp_dpi_export_shim_48, &svpp_dpi_export_shim_49, &svpp_dpi_export_shim_50,
      &svpp_dpi_export_shim_51, &svpp_dpi_export_shim_52, &svpp_dpi_export_shim_53,
      &svpp_dpi_export_shim_54, &svpp_dpi_export_shim_55, &svpp_dpi_export_shim_56,
      &svpp_dpi_export_shim_57, &svpp_dpi_export_shim_58, &svpp_dpi_export_shim_59,
      &svpp_dpi_export_shim_60, &svpp_dpi_export_shim_61, &svpp_dpi_export_shim_62,
      &svpp_dpi_export_shim_63,
  };
  return kTable;
}

struct ExportShimRegistry {
  std::array<std::string, kMaxExportShims> names;
  std::unordered_map<std::string, uint32_t> slot_by_name;
  uint32_t next_slot = 0;
  std::array<std::string, kExportStrRing> str_ring;
  size_t str_pos = 0;
};

ExportShimRegistry& ShimReg() {
  static ExportShimRegistry reg;
  return reg;
}

const char* InternExportStr(std::string s) {
  auto& reg = ShimReg();
  std::string& slot = reg.str_ring[reg.str_pos];
  reg.str_pos = (reg.str_pos + 1u) % kExportStrRing;
  slot = std::move(s);
  return slot.c_str();
}

size_t AlignUpShim(size_t offset, size_t align) noexcept {
  return (offset + align - 1u) & ~(align - 1u);
}

svLogic Bit4ToSvLogicShim(Bit4 b) noexcept {
  if (b == Bit4::kZero) {
    return sv_0;
  }
  if (b == Bit4::kOne) {
    return sv_1;
  }
  if (b == Bit4::kZ) {
    return sv_z;
  }
  return sv_x;
}

Bit4 SvLogicToBit4Shim(svLogic s) noexcept {
  switch (s & 3u) {
    case sv_0:
      return Bit4::kZero;
    case sv_1:
      return Bit4::kOne;
    case sv_z:
      return Bit4::kZ;
    default:
      return Bit4::kX;
  }
}

struct AbiArgReadState {
  static constexpr size_t kGprLimit =
#if defined(__aarch64__)
      8u;
#elif defined(__x86_64__)
      6u;
#else
      8u;
#endif
  static constexpr size_t kFprLimit = 8u;

  const uint64_t* gpr = nullptr;
  const uint64_t* fpr = nullptr;
  const uint8_t* stack = nullptr;
  size_t ngpr = 0;
  size_t nfpr = 0;
  size_t stack_off = 0;

  uint64_t ReadGpr(size_t byte_size) noexcept {
    if (ngpr < kGprLimit) {
      return gpr[ngpr++];
    }
    uint64_t val = 0;
#if defined(__aarch64__) && defined(__APPLE__)
    const size_t align = std::clamp<size_t>(byte_size, 1u, 8u);
    stack_off = AlignUpShim(stack_off, align);
    std::memcpy(&val, stack + stack_off, byte_size);
    stack_off += byte_size;
#else
    (void)byte_size;
    stack_off = AlignUpShim(stack_off, 8u);
    std::memcpy(&val, stack + stack_off, 8u);
    stack_off += 8u;
#endif
    return val;
  }

  double ReadDouble() noexcept {
    if (nfpr < kFprLimit) {
      return std::bit_cast<double>(fpr[nfpr++]);
    }
    uint64_t bits = 0;
    stack_off = AlignUpShim(stack_off, 8u);
    std::memcpy(&bits, stack + stack_off, 8u);
    stack_off += 8u;
    return std::bit_cast<double>(bits);
  }

  float ReadFloat() noexcept {
    if (nfpr < kFprLimit) {
      return std::bit_cast<float>(static_cast<uint32_t>(fpr[nfpr++] & 0xFFFF'FFFFu));
    }
    uint32_t bits32 = 0;
#if defined(__aarch64__) && defined(__APPLE__)
    stack_off = AlignUpShim(stack_off, 4u);
    std::memcpy(&bits32, stack + stack_off, 4u);
    stack_off += 4u;
#else
    stack_off = AlignUpShim(stack_off, 8u);
    std::memcpy(&bits32, stack + stack_off, 4u);
    stack_off += 8u;
#endif
    return std::bit_cast<float>(bits32);
  }
};

}  // namespace

void* RegisterExportShimSlot(std::string c_name) {
  auto& reg = ShimReg();
  if (const auto it = reg.slot_by_name.find(c_name); it != reg.slot_by_name.end()) {
    return reinterpret_cast<void*>(ShimTable()[it->second]);
  }
  if (reg.next_slot >= kMaxExportShims) {
    return nullptr;
  }
  const uint32_t slot = reg.next_slot++;
  reg.names[slot] = c_name;
  reg.slot_by_name.emplace(std::move(c_name), slot);
  return reinterpret_cast<void*>(ShimTable()[slot]);
}

void* LookupExportShimSlot(std::string_view c_name) noexcept {
  const auto& reg = ShimReg();
  const auto it = reg.slot_by_name.find(std::string(c_name));
  if (it == reg.slot_by_name.end()) {
    return nullptr;
  }
  return reinterpret_cast<void*>(ShimTable()[it->second]);
}

void ClearExportShimSlots() noexcept {
  auto& reg = ShimReg();
  for (uint32_t i = 0; i < reg.next_slot; ++i) {
    reg.names[i].clear();
  }
  reg.slot_by_name.clear();
  reg.next_slot = 0;
}

void RetainFiberAbiSymbols() noexcept {
  static volatile uintptr_t anchor = 0;
  anchor ^= reinterpret_cast<uintptr_t>(&svpp_dpi_get_export_shim);
  anchor ^= reinterpret_cast<uintptr_t>(&svpp_dpi_dispatch_export_shim);
  anchor ^= reinterpret_cast<uintptr_t>(ShimTable()[0]);
}

}  // namespace svpp::dpi::detail

extern "C" {

void* svpp_dpi_get_export_shim(const char* name) {
  if (name == nullptr) {
    return nullptr;
  }
  return svpp::dpi::detail::LookupExportShimSlot(name);
}

void svpp_dpi_dispatch_export_shim(uint32_t slot, const uint64_t* gpr, const uint64_t* fpr,
                                   const uint8_t* caller_stack, SvppDpiShimRet* ret) {
  if (ret == nullptr || slot >= svpp::dpi::detail::kMaxExportShims) {
    return;
  }
  ret->gpr0 = 0;
  ret->fpr0 = 0;
  const std::string& c_name = svpp::dpi::detail::ShimReg().names[slot];
  if (c_name.empty()) {
    return;
  }
  const svpp::dpi::ExportFullEntry* fe = svpp::dpi::detail::FindScopedExportForAbi(c_name);
  if (fe == nullptr || fe->sub == nullptr) {
    return;
  }
  const svpp::ir::SimSubprogram& sub = *fe->sub;

  svpp::dpi::detail::AbiArgReadState reader{.gpr = gpr, .fpr = fpr, .stack = caller_stack};
  std::vector<svpp::sim::DpiArgVal> sv_args(sub.args.size());
  std::vector<uintptr_t> out_ptrs(sub.args.size(), 0u);

  for (size_t i = 0; i < sub.args.size(); ++i) {
    const svpp::ir::SubprogramArgMeta& meta = sub.args[i];
    const bool is_out = (meta.dir != svpp::ir::ArgDir::kInput);
    auto& av = sv_args[i];

    if (meta.is_open_array) {
      const auto p = static_cast<uintptr_t>(reader.ReadGpr(sizeof(void*)));
      out_ptrs[i] = p;
      av.is_open_array = true;
      if (p != 0u) {
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        const auto* box = reinterpret_cast<const svpp::dpi::detail::OpenArrayBox*>(p);
        svpp::dpi::detail::MarshalBoxToOpenArray(*box, av.open_array);
      }
      continue;
    }

    switch (meta.dpi_type) {
      case svpp::ir::DpiTypeKind::kReal: {
        av.is_real = true;
        if (is_out) {
          out_ptrs[i] = static_cast<uintptr_t>(reader.ReadGpr(sizeof(void*)));
          if (out_ptrs[i] != 0u && meta.dir != svpp::ir::ArgDir::kOutput) {
            // NOLINTNEXTLINE(performance-no-int-to-ptr)
            av.real_val = *reinterpret_cast<const double*>(out_ptrs[i]);
          }
        } else {
          av.real_val = reader.ReadDouble();
        }
        av.bits = svpp::Logic4::FromU64(64u, std::bit_cast<uint64_t>(av.real_val), false);
        break;
      }
      case svpp::ir::DpiTypeKind::kShortReal: {
        av.is_real = true;
        if (is_out) {
          out_ptrs[i] = static_cast<uintptr_t>(reader.ReadGpr(sizeof(void*)));
          if (out_ptrs[i] != 0u && meta.dir != svpp::ir::ArgDir::kOutput) {
            // NOLINTNEXTLINE(performance-no-int-to-ptr)
            av.real_val = static_cast<double>(*reinterpret_cast<const float*>(out_ptrs[i]));
          }
        } else {
          av.real_val = static_cast<double>(reader.ReadFloat());
        }
        av.bits = svpp::Logic4::FromU64(64u, std::bit_cast<uint64_t>(av.real_val), false);
        break;
      }
      case svpp::ir::DpiTypeKind::kString: {
        av.is_string = true;
        const auto p = static_cast<uintptr_t>(reader.ReadGpr(sizeof(void*)));
        if (is_out) {
          out_ptrs[i] = p;
          if (p != 0u && meta.dir != svpp::ir::ArgDir::kOutput) {
            // NOLINTNEXTLINE(performance-no-int-to-ptr)
            const char* s = *reinterpret_cast<const char* const*>(p);
            av.str = (s != nullptr) ? std::string(s) : std::string{};
          }
        } else {
          // NOLINTNEXTLINE(performance-no-int-to-ptr)
          const char* s = reinterpret_cast<const char*>(p);
          av.str = (s != nullptr) ? std::string(s) : std::string{};
        }
        break;
      }
      case svpp::ir::DpiTypeKind::kLogicVec: {
        out_ptrs[i] = static_cast<uintptr_t>(reader.ReadGpr(sizeof(void*)));
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        av.bits = svpp::dpi::SvLogicVecToLogic4(reinterpret_cast<const svLogicVecVal*>(out_ptrs[i]),
                                                meta.width, meta.is_signed);
        break;
      }
      case svpp::ir::DpiTypeKind::kBitVec: {
        out_ptrs[i] = static_cast<uintptr_t>(reader.ReadGpr(sizeof(void*)));
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        av.bits = svpp::dpi::SvBitVecToLogic4(reinterpret_cast<const svBitVecVal*>(out_ptrs[i]),
                                              meta.width, meta.is_signed);
        break;
      }
      case svpp::ir::DpiTypeKind::kLogicScalar: {
        svLogic v = sv_0;
        if (is_out) {
          out_ptrs[i] = static_cast<uintptr_t>(reader.ReadGpr(sizeof(void*)));
          if (out_ptrs[i] != 0u && meta.dir != svpp::ir::ArgDir::kOutput) {
            // NOLINTNEXTLINE(performance-no-int-to-ptr)
            v = *reinterpret_cast<const svLogic*>(out_ptrs[i]);
          }
        } else {
          v = static_cast<svLogic>(reader.ReadGpr(sizeof(svLogic)) & 0xFFu);
        }
        svpp::Logic4 lv(1u, false);
        lv.SetBit(0u, svpp::dpi::detail::SvLogicToBit4Shim(v));
        av.bits = std::move(lv);
        break;
      }
      case svpp::ir::DpiTypeKind::kBitScalar: {
        svBit v = sv_0;
        if (is_out) {
          out_ptrs[i] = static_cast<uintptr_t>(reader.ReadGpr(sizeof(void*)));
          if (out_ptrs[i] != 0u && meta.dir != svpp::ir::ArgDir::kOutput) {
            // NOLINTNEXTLINE(performance-no-int-to-ptr)
            v = *reinterpret_cast<const svBit*>(out_ptrs[i]);
          }
        } else {
          v = static_cast<svBit>(reader.ReadGpr(sizeof(svBit)) & 1u);
        }
        av.bits = svpp::Logic4::FromU64(1u, v & 1u, false);
        break;
      }
      case svpp::ir::DpiTypeKind::kInt64:
      case svpp::ir::DpiTypeKind::kChandle: {
        int64_t v = 0;
        if (is_out) {
          out_ptrs[i] = static_cast<uintptr_t>(reader.ReadGpr(sizeof(void*)));
          if (out_ptrs[i] != 0u && meta.dir != svpp::ir::ArgDir::kOutput) {
            // NOLINTNEXTLINE(performance-no-int-to-ptr)
            v = *reinterpret_cast<const int64_t*>(out_ptrs[i]);
          }
        } else {
          v = static_cast<int64_t>(reader.ReadGpr(sizeof(int64_t)));
        }
        av.bits = svpp::Logic4::FromI64(meta.width, v, meta.is_signed);
        break;
      }
      case svpp::ir::DpiTypeKind::kUint32: {
        uint32_t v = 0;
        if (is_out) {
          out_ptrs[i] = static_cast<uintptr_t>(reader.ReadGpr(sizeof(void*)));
          if (out_ptrs[i] != 0u && meta.dir != svpp::ir::ArgDir::kOutput) {
            // NOLINTNEXTLINE(performance-no-int-to-ptr)
            v = *reinterpret_cast<const uint32_t*>(out_ptrs[i]);
          }
        } else {
          v = static_cast<uint32_t>(reader.ReadGpr(sizeof(uint32_t)) & 0xFFFF'FFFFu);
        }
        av.bits = svpp::Logic4::FromU64(meta.width, v, false);
        break;
      }
      case svpp::ir::DpiTypeKind::kVoid:
      case svpp::ir::DpiTypeKind::kInt32: {
        int32_t v = 0;
        if (is_out) {
          out_ptrs[i] = static_cast<uintptr_t>(reader.ReadGpr(sizeof(void*)));
          if (out_ptrs[i] != 0u && meta.dir != svpp::ir::ArgDir::kOutput) {
            // NOLINTNEXTLINE(performance-no-int-to-ptr)
            v = *reinterpret_cast<const int32_t*>(out_ptrs[i]);
          }
        } else {
          v = static_cast<int32_t>(reader.ReadGpr(sizeof(int32_t)) & 0xFFFF'FFFFu);
        }
        av.bits = svpp::Logic4::FromI64(meta.width, v, meta.is_signed);
        break;
      }
    }
  }

  svpp::sim::DpiArgVal call_ret;
  bool failed = false;
  if (sub.is_task && svpp::dpi::detail::TryYieldActiveFiberForExport(fe->subprogram_id, sv_args,
                                                                     call_ret, failed)) {
    if (failed) {
      return;
    }
  } else if (fe->invoke_dpi) {
    auto r = fe->invoke_dpi(sv_args);
    if (!r.has_value()) {
      return;
    }
    call_ret = std::move(*r);
  } else if (fe->invoke) {
    std::vector<svpp::Logic4> largs;
    largs.reserve(sv_args.size());
    for (const auto& a : sv_args) {
      largs.push_back(a.bits);
    }
    auto r = fe->invoke(largs);
    if (!r.has_value()) {
      return;
    }
    for (size_t i = 0; i < sv_args.size() && i < largs.size(); ++i) {
      sv_args[i].bits = largs[i];
    }
    call_ret.bits = std::move(*r);
  } else {
    return;
  }

  for (size_t i = 0; i < sub.args.size(); ++i) {
    const svpp::ir::SubprogramArgMeta& meta = sub.args[i];
    if (meta.dir == svpp::ir::ArgDir::kInput || out_ptrs[i] == 0u) {
      continue;
    }
    const auto& av = sv_args[i];
    if (meta.is_open_array && av.is_open_array) {
      // NOLINTNEXTLINE(performance-no-int-to-ptr)
      auto* box = reinterpret_cast<svpp::dpi::detail::OpenArrayBox*>(out_ptrs[i]);
      svpp::dpi::detail::MarshalOpenArrayToBox(av.open_array, *box);
      continue;
    }
    switch (meta.dpi_type) {
      case svpp::ir::DpiTypeKind::kReal: {
        const double d = av.is_real
                             ? av.real_val
                             : std::bit_cast<double>(av.bits.Resize(64, false).ToU64().value_or(0));
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        *reinterpret_cast<double*>(out_ptrs[i]) = d;
        break;
      }
      case svpp::ir::DpiTypeKind::kShortReal: {
        const double d = av.is_real
                             ? av.real_val
                             : std::bit_cast<double>(av.bits.Resize(64, false).ToU64().value_or(0));
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        *reinterpret_cast<float*>(out_ptrs[i]) = static_cast<float>(d);
        break;
      }
      case svpp::ir::DpiTypeKind::kString:
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        *reinterpret_cast<const char**>(out_ptrs[i]) = svpp::dpi::detail::InternExportStr(av.str);
        break;
      case svpp::ir::DpiTypeKind::kLogicVec: {
        const auto vec = svpp::dpi::Logic4ToSvLogicVec(av.bits.Resize(meta.width, meta.is_signed));
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        auto* dst = reinterpret_cast<svLogicVecVal*>(out_ptrs[i]);
        for (size_t w = 0; w < vec.size(); ++w) {
          dst[w] = vec[w];
        }
        break;
      }
      case svpp::ir::DpiTypeKind::kBitVec: {
        const auto vec = svpp::dpi::Logic4ToSvBitVec(av.bits.Resize(meta.width, meta.is_signed));
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        auto* dst = reinterpret_cast<svBitVecVal*>(out_ptrs[i]);
        for (size_t w = 0; w < vec.size(); ++w) {
          dst[w] = vec[w];
        }
        break;
      }
      case svpp::ir::DpiTypeKind::kLogicScalar:
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        *reinterpret_cast<svLogic*>(out_ptrs[i]) =
            svpp::dpi::detail::Bit4ToSvLogicShim(av.bits.Bit(0u));
        break;
      case svpp::ir::DpiTypeKind::kBitScalar:
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        *reinterpret_cast<svBit*>(out_ptrs[i]) =
            (av.bits.Bit(0u) == svpp::Bit4::kOne) ? sv_1 : sv_0;
        break;
      case svpp::ir::DpiTypeKind::kInt64:
      case svpp::ir::DpiTypeKind::kChandle:
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        *reinterpret_cast<int64_t*>(out_ptrs[i]) =
            static_cast<int64_t>(av.bits.Resize(64, meta.is_signed).ToU64().value_or(0));
        break;
      case svpp::ir::DpiTypeKind::kUint32:
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        *reinterpret_cast<uint32_t*>(out_ptrs[i]) =
            static_cast<uint32_t>(av.bits.Resize(32, false).ToU64().value_or(0));
        break;
      case svpp::ir::DpiTypeKind::kVoid:
      case svpp::ir::DpiTypeKind::kInt32:
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        *reinterpret_cast<int32_t*>(out_ptrs[i]) =
            static_cast<int32_t>(av.bits.Resize(32, meta.is_signed).ToU64().value_or(0));
        break;
    }
  }

  if (sub.returns_void || sub.is_task || sub.return_dpi_type == svpp::ir::DpiTypeKind::kVoid) {
    return;
  }
  if (sub.return_dpi_type == svpp::ir::DpiTypeKind::kReal) {
    const double d =
        call_ret.is_real
            ? call_ret.real_val
            : std::bit_cast<double>(call_ret.bits.Resize(64, false).ToU64().value_or(0));
    ret->fpr0 = std::bit_cast<uint64_t>(d);
  } else if (sub.return_dpi_type == svpp::ir::DpiTypeKind::kShortReal) {
    const double d =
        call_ret.is_real
            ? call_ret.real_val
            : std::bit_cast<double>(call_ret.bits.Resize(64, false).ToU64().value_or(0));
    ret->fpr0 = static_cast<uint64_t>(std::bit_cast<uint32_t>(static_cast<float>(d)));
  } else if (sub.return_dpi_type == svpp::ir::DpiTypeKind::kString) {
    ret->gpr0 = reinterpret_cast<uintptr_t>(svpp::dpi::detail::InternExportStr(call_ret.str));
  } else if (sub.return_dpi_type == svpp::ir::DpiTypeKind::kLogicScalar) {
    ret->gpr0 = static_cast<uint64_t>(svpp::dpi::detail::Bit4ToSvLogicShim(call_ret.bits.Bit(0u)));
  } else if (sub.return_dpi_type == svpp::ir::DpiTypeKind::kBitScalar) {
    ret->gpr0 = (call_ret.bits.Bit(0u) == svpp::Bit4::kOne) ? 1u : 0u;
  } else if (sub.return_dpi_type == svpp::ir::DpiTypeKind::kInt64 ||
             sub.return_dpi_type == svpp::ir::DpiTypeKind::kChandle) {
    ret->gpr0 = call_ret.bits.Resize(64, sub.return_signed).ToU64().value_or(0);
  } else {
    ret->gpr0 = call_ret.bits.Resize(32, sub.return_signed).ToU64().value_or(0);
  }
}

}  // extern "C"
