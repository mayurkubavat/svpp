// =============================================================================
// libs/svpp_dpi/src/dpi_export_shims.cpp — IEEE 1800-2023 §35.8 Real C Export Shims
// =============================================================================
//
// @file dpi_export_shims.cpp
// @brief Provides 512 static C export trampoline stubs (`svpp_dpi_get_export_shim`)
//        supporting full IEEE 1800 §35 C ABI marshaling and cooperative task fibers.
//
// Invariants:
//   - System V AMD64 assembly is guarded with `&& !defined(_WIN32)`.
//   - All access to `ShimReg()` is serialized by a `std::mutex`.
//   - `kOutput` vector pointers (`kLogicVec`/`kBitVec`) are never dereferenced
//     on entry; export dispatch always restores `svScope` via `ScopedDpiScopeGuard`.
// =============================================================================

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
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

#elif defined(__x86_64__) && !defined(_WIN32)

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
#define SVPP_DEFINE_SHIM_8(A, B, C, D, E, F, G, H) \
  SVPP_DEFINE_SHIM(A) SVPP_DEFINE_SHIM(B) SVPP_DEFINE_SHIM(C) SVPP_DEFINE_SHIM(D) \
  SVPP_DEFINE_SHIM(E) SVPP_DEFINE_SHIM(F) SVPP_DEFINE_SHIM(G) SVPP_DEFINE_SHIM(H)

#define SVPP_SHIM_PTR_8(A, B, C, D, E, F, G, H) \
  &svpp_dpi_export_shim_##A, &svpp_dpi_export_shim_##B, &svpp_dpi_export_shim_##C, \
  &svpp_dpi_export_shim_##D, &svpp_dpi_export_shim_##E, &svpp_dpi_export_shim_##F, \
  &svpp_dpi_export_shim_##G, &svpp_dpi_export_shim_##H

#define SVPP_FOR_EACH_SHIM_GROUP_8(M) \
  M(0,1,2,3,4,5,6,7) M(8,9,10,11,12,13,14,15) M(16,17,18,19,20,21,22,23) M(24,25,26,27,28,29,30,31) \
  M(32,33,34,35,36,37,38,39) M(40,41,42,43,44,45,46,47) M(48,49,50,51,52,53,54,55) M(56,57,58,59,60,61,62,63) \
  M(64,65,66,67,68,69,70,71) M(72,73,74,75,76,77,78,79) M(80,81,82,83,84,85,86,87) M(88,89,90,91,92,93,94,95) \
  M(96,97,98,99,100,101,102,103) M(104,105,106,107,108,109,110,111) M(112,113,114,115,116,117,118,119) M(120,121,122,123,124,125,126,127) \
  M(128,129,130,131,132,133,134,135) M(136,137,138,139,140,141,142,143) M(144,145,146,147,148,149,150,151) M(152,153,154,155,156,157,158,159) \
  M(160,161,162,163,164,165,166,167) M(168,169,170,171,172,173,174,175) M(176,177,178,179,180,181,182,183) M(184,185,186,187,188,189,190,191) \
  M(192,193,194,195,196,197,198,199) M(200,201,202,203,204,205,206,207) M(208,209,210,211,212,213,214,215) M(216,217,218,219,220,221,222,223) \
  M(224,225,226,227,228,229,230,231) M(232,233,234,235,236,237,238,239) M(240,241,242,243,244,245,246,247) M(248,249,250,251,252,253,254,255) \
  M(256,257,258,259,260,261,262,263) M(264,265,266,267,268,269,270,271) M(272,273,274,275,276,277,278,279) M(280,281,282,283,284,285,286,287) \
  M(288,289,290,291,292,293,294,295) M(296,297,298,299,300,301,302,303) M(304,305,306,307,308,309,310,311) M(312,313,314,315,316,317,318,319) \
  M(320,321,322,323,324,325,326,327) M(328,329,330,331,332,333,334,335) M(336,337,338,339,340,341,342,343) M(344,345,346,347,348,349,350,351) \
  M(352,353,354,355,356,357,358,359) M(360,361,362,363,364,365,366,367) M(368,369,370,371,372,373,374,375) M(376,377,378,379,380,381,382,383) \
  M(384,385,386,387,388,389,390,391) M(392,393,394,395,396,397,398,399) M(400,401,402,403,404,405,406,407) M(408,409,410,411,412,413,414,415) \
  M(416,417,418,419,420,421,422,423) M(424,425,426,427,428,429,430,431) M(432,433,434,435,436,437,438,439) M(440,441,442,443,444,445,446,447) \
  M(448,449,450,451,452,453,454,455) M(456,457,458,459,460,461,462,463) M(464,465,466,467,468,469,470,471) M(472,473,474,475,476,477,478,479) \
  M(480,481,482,483,484,485,486,487) M(488,489,490,491,492,493,494,495) M(496,497,498,499,500,501,502,503) M(504,505,506,507,508,509,510,511)

#define SVPP_DEFINE_SHIM_GROUP_8(A, B, C, D, E, F, G, H) \
  SVPP_DEFINE_SHIM_8(A, B, C, D, E, F, G, H)

#define SVPP_SHIM_TABLE_GROUP_8(A, B, C, D, E, F, G, H) \
  SVPP_SHIM_PTR_8(A, B, C, D, E, F, G, H),

SVPP_FOR_EACH_SHIM_GROUP_8(SVPP_DEFINE_SHIM_GROUP_8)
// clang-format on

namespace svpp::dpi::detail {

namespace {

constexpr size_t kMaxExportShims = 512u;
constexpr size_t kExportStrRing = 512u;

using ShimFnPtr = void (*)();

const std::array<ShimFnPtr, kMaxExportShims>& ShimTable() noexcept {
  // clang-format off
  static const std::array<ShimFnPtr, kMaxExportShims> kTable = {
      SVPP_FOR_EACH_SHIM_GROUP_8(SVPP_SHIM_TABLE_GROUP_8)
  };
  // clang-format on
  return kTable;
}

struct ExportShimRegistry {
  std::mutex mu;
  std::array<std::string, kMaxExportShims> names;
  std::unordered_map<std::string, uint32_t> slot_by_name;
  uint32_t next_slot = 0;
};

ExportShimRegistry& ShimReg() {
  static ExportShimRegistry reg;
  return reg;
}

/// Thread-local string scratch ring matching IEEE 1800 §35.5.5 string lifetime without
/// cross-thread aliasing or mutex contention.
const char* InternExportStr(std::string s) {
  thread_local std::array<std::string, kExportStrRing> ring;
  thread_local size_t pos = 0;
  std::string& slot = ring[pos];
  pos = (pos + 1u) % kExportStrRing;
  slot = std::move(s);
  return slot.c_str();
}

struct AbiArgReadState {
  static constexpr size_t kGprLimit =
#if defined(__aarch64__)
      8u;
#elif defined(__x86_64__) && !defined(_WIN32)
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
    stack_off = AlignUp(stack_off, align);
    std::memcpy(&val, stack + stack_off, byte_size);
    stack_off += byte_size;
#else
    (void)byte_size;
    stack_off = AlignUp(stack_off, 8u);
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
    stack_off = AlignUp(stack_off, 8u);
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
    stack_off = AlignUp(stack_off, 4u);
    std::memcpy(&bits32, stack + stack_off, 4u);
    stack_off += 4u;
#else
    stack_off = AlignUp(stack_off, 8u);
    std::memcpy(&bits32, stack + stack_off, 4u);
    stack_off += 8u;
#endif
    return std::bit_cast<float>(bits32);
  }
};

}  // namespace

std::optional<uint32_t> RegisterExportShimSlotIndex(std::string c_name) {
  auto& reg = ShimReg();
  std::scoped_lock lk(reg.mu);
  if (const auto it = reg.slot_by_name.find(c_name); it != reg.slot_by_name.end()) {
    return it->second;
  }
  if (reg.next_slot >= kMaxExportShims) {
    return std::nullopt;
  }
  const uint32_t slot = reg.next_slot++;
  reg.names[slot] = c_name;
  reg.slot_by_name.emplace(std::move(c_name), slot);
  return slot;
}

void* RegisterExportShimSlot(std::string c_name) {
  const auto slot = RegisterExportShimSlotIndex(std::move(c_name));
  if (!slot.has_value()) {
    return nullptr;
  }
  return reinterpret_cast<void*>(ShimTable()[*slot]);
}

void* LookupExportShimSlot(std::string_view c_name) noexcept {
  auto& reg = ShimReg();
  std::scoped_lock lk(reg.mu);
  const auto it = reg.slot_by_name.find(std::string(c_name));
  if (it == reg.slot_by_name.end()) {
    return nullptr;
  }
  return reinterpret_cast<void*>(ShimTable()[it->second]);
}

size_t ExportShimCapacity() noexcept {
  return kMaxExportShims;
}

void ClearExportShimSlots() noexcept {
  auto& reg = ShimReg();
  std::scoped_lock lk(reg.mu);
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
  anchor ^= reinterpret_cast<uintptr_t>(&svIsDisabledState);
  anchor ^= reinterpret_cast<uintptr_t>(&svAckDisabledState);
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
  std::string c_name;
  {
    auto& reg = svpp::dpi::detail::ShimReg();
    std::scoped_lock lk(reg.mu);
    c_name = reg.names[slot];
  }
  if (c_name.empty()) {
    return;
  }
  svpp::dpi::detail::ScopedDpiScopeGuard scope_guard;
  const auto fe = svpp::dpi::detail::FindScopedExportForAbi(c_name);
  if (!fe.has_value() || fe->sub == nullptr) {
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

    if (!meta.dpi_fixed_dims.empty()) {
      const auto p = static_cast<uintptr_t>(reader.ReadGpr(sizeof(void*)));
      out_ptrs[i] = p;
      av.is_open_array = true;
      av.open_array.dims = meta.dpi_fixed_dims;
      av.open_array.elem_width = meta.width;
      av.open_array.elem_signed = meta.is_signed;
      av.open_array.elem_four_state = meta.four_state;
      av.open_array.elem_dpi_type = meta.dpi_type;
      if (p != 0u && meta.dir != svpp::ir::ArgDir::kOutput) {
        const size_t total_bytes = svpp::dpi::detail::ComputeDpiFixedArrayBytes(meta);
        if (total_bytes > 0u) {
          // NOLINTNEXTLINE(performance-no-int-to-ptr)
          svpp::dpi::detail::UnmarshalCToFixedArray(meta, reinterpret_cast<const uint8_t*>(p),
                                                    total_bytes, av.open_array);
        }
      }
      continue;
    }

    switch (meta.dpi_type) {
      case svpp::ir::DpiTypeKind::kUnpackedStruct: {
        out_ptrs[i] = static_cast<uintptr_t>(reader.ReadGpr(sizeof(void*)));
        const size_t struct_bytes =
            svpp::dpi::detail::ComputeDpiStructLayout(meta.dpi_struct_fields).size;
        if (out_ptrs[i] != 0u && meta.dir != svpp::ir::ArgDir::kOutput && struct_bytes > 0u) {
          // NOLINTNEXTLINE(performance-no-int-to-ptr)
          svpp::dpi::detail::UnmarshalCToUnpackedStruct(meta.dpi_struct_fields,
                                                        reinterpret_cast<const uint8_t*>(out_ptrs[i]),
                                                        struct_bytes, meta.width, av.bits,
                                                        av.struct_strings);
        } else {
          av.bits = svpp::Logic4::Zero(std::max<uint32_t>(1u, meta.width), false);
        }
        break;
      }
      case svpp::ir::DpiTypeKind::kInt8: {
        int8_t v = 0;
        if (is_out) {
          out_ptrs[i] = static_cast<uintptr_t>(reader.ReadGpr(sizeof(void*)));
          // NOLINTNEXTLINE(performance-no-int-to-ptr)
          if (out_ptrs[i] != 0u && meta.dir != svpp::ir::ArgDir::kOutput)
            v = *reinterpret_cast<const int8_t*>(out_ptrs[i]);
        } else {
          v = static_cast<int8_t>(reader.ReadGpr(sizeof(int8_t)) & 0xFFu);
        }
        av.bits = meta.is_signed ? svpp::Logic4::FromI64(meta.width, v, true)
                                 : svpp::Logic4::FromU64(meta.width, static_cast<uint8_t>(v), false);
        break;
      }
      case svpp::ir::DpiTypeKind::kInt16: {
        int16_t v = 0;
        if (is_out) {
          out_ptrs[i] = static_cast<uintptr_t>(reader.ReadGpr(sizeof(void*)));
          // NOLINTNEXTLINE(performance-no-int-to-ptr)
          if (out_ptrs[i] != 0u && meta.dir != svpp::ir::ArgDir::kOutput)
            v = *reinterpret_cast<const int16_t*>(out_ptrs[i]);
        } else {
          v = static_cast<int16_t>(reader.ReadGpr(sizeof(int16_t)) & 0xFFFFu);
        }
        av.bits =
            meta.is_signed ? svpp::Logic4::FromI64(meta.width, v, true)
                           : svpp::Logic4::FromU64(meta.width, static_cast<uint16_t>(v), false);
        break;
      }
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
        if (meta.dir == svpp::ir::ArgDir::kOutput) {
          av.bits = svpp::Logic4::AllX(meta.width, meta.is_signed);
        } else {
          // NOLINTNEXTLINE(performance-no-int-to-ptr)
          const auto* vec = reinterpret_cast<const svLogicVecVal*>(out_ptrs[i]);
          av.bits = svpp::dpi::SvLogicVecToLogic4(vec, meta.width, meta.is_signed);
        }
        break;
      }
      case svpp::ir::DpiTypeKind::kBitVec: {
        out_ptrs[i] = static_cast<uintptr_t>(reader.ReadGpr(sizeof(void*)));
        if (meta.dir == svpp::ir::ArgDir::kOutput) {
          av.bits = svpp::Logic4::Zero(meta.width, meta.is_signed);
        } else {
          // NOLINTNEXTLINE(performance-no-int-to-ptr)
          av.bits = svpp::dpi::SvBitVecToLogic4(reinterpret_cast<const svBitVecVal*>(out_ptrs[i]),
                                                meta.width, meta.is_signed);
        }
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
        lv.SetBit(0u, svpp::dpi::detail::SvLogicToBit4(v));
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
      if (sub.is_task && (failed || svIsDisabledState() != 0)) ret->gpr0 = 1u;
      return;
    }
  } else if (fe->invoke_dpi) {
    auto r = fe->invoke_dpi(sv_args);
    if (!r.has_value()) {
      if (sub.is_task && svIsDisabledState() != 0) ret->gpr0 = 1u;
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
      if (sub.is_task && svIsDisabledState() != 0) ret->gpr0 = 1u;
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
      svpp::dpi::detail::WritebackOpenArrayToBoxInPlace(av.open_array, *box);
      continue;
    }
    if (!meta.dpi_fixed_dims.empty()) {
      const size_t n = svpp::dpi::detail::SafeDimProduct(meta.dpi_fixed_dims);
      std::vector<uint8_t> buf;
      if (n > 0u) {
        svpp::dpi::detail::MarshalFixedArrayToC(meta, av.open_array, buf,
                                                svpp::dpi::detail::InternExportStr);
      }
      if (!buf.empty()) {
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        std::memcpy(reinterpret_cast<uint8_t*>(out_ptrs[i]), buf.data(), buf.size());
      }
      continue;
    }
    switch (meta.dpi_type) {
      case svpp::ir::DpiTypeKind::kUnpackedStruct: {
        std::vector<uint8_t> buf;
        svpp::dpi::detail::MarshalUnpackedStructToC(meta.dpi_struct_fields, av.bits,
                                                    av.struct_strings, buf,
                                                    svpp::dpi::detail::InternExportStr);
        if (!buf.empty()) {
          // NOLINTNEXTLINE(performance-no-int-to-ptr)
          std::memcpy(reinterpret_cast<uint8_t*>(out_ptrs[i]), buf.data(), buf.size());
        }
        break;
      }
      case svpp::ir::DpiTypeKind::kInt8:
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        *reinterpret_cast<int8_t*>(out_ptrs[i]) =
            static_cast<int8_t>(av.bits.ToTwoState().Resize(8, meta.is_signed).ToU64().value_or(0));
        break;
      case svpp::ir::DpiTypeKind::kInt16:
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        *reinterpret_cast<int16_t*>(out_ptrs[i]) = static_cast<int16_t>(
            av.bits.ToTwoState().Resize(16, meta.is_signed).ToU64().value_or(0));
        break;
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
            svpp::dpi::detail::Bit4ToSvLogic(av.bits.Bit(0u));
        break;
      case svpp::ir::DpiTypeKind::kBitScalar:
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        *reinterpret_cast<svBit*>(out_ptrs[i]) =
            (av.bits.Bit(0u) == svpp::Bit4::kOne) ? sv_1 : sv_0;
        break;
      case svpp::ir::DpiTypeKind::kInt64:
      case svpp::ir::DpiTypeKind::kChandle:
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        *reinterpret_cast<int64_t*>(out_ptrs[i]) = static_cast<int64_t>(
            av.bits.ToTwoState().Resize(64, meta.is_signed).ToU64().value_or(0));
        break;
      case svpp::ir::DpiTypeKind::kUint32:
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        *reinterpret_cast<uint32_t*>(out_ptrs[i]) =
            static_cast<uint32_t>(av.bits.ToTwoState().Resize(32, false).ToU64().value_or(0));
        break;
      case svpp::ir::DpiTypeKind::kVoid:
      case svpp::ir::DpiTypeKind::kInt32:
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        *reinterpret_cast<int32_t*>(out_ptrs[i]) = static_cast<int32_t>(
            av.bits.ToTwoState().Resize(32, meta.is_signed).ToU64().value_or(0));
        break;
    }
  }

  if (sub.returns_void || sub.is_task || sub.return_dpi_type == svpp::ir::DpiTypeKind::kVoid) {
    if (sub.is_task && (failed || svIsDisabledState() != 0)) {
      ret->gpr0 = 1u;
    }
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
    ret->gpr0 = static_cast<uint64_t>(svpp::dpi::detail::Bit4ToSvLogic(call_ret.bits.Bit(0u)));
  } else if (sub.return_dpi_type == svpp::ir::DpiTypeKind::kBitScalar) {
    ret->gpr0 = (call_ret.bits.Bit(0u) == svpp::Bit4::kOne) ? 1u : 0u;
  } else if (sub.return_dpi_type == svpp::ir::DpiTypeKind::kLogicVec) {
    const auto vec =
        svpp::dpi::Logic4ToSvLogicVec(call_ret.bits.Resize(sub.return_width, sub.return_signed));
    const uint32_t aval = vec.empty() ? 0u : vec[0].aval;
    const uint32_t bval = vec.empty() ? 0u : vec[0].bval;
    ret->gpr0 = static_cast<uint64_t>(aval) | (static_cast<uint64_t>(bval) << 32u);
  } else if (sub.return_dpi_type == svpp::ir::DpiTypeKind::kBitVec) {
    const uint32_t rw = std::min<uint32_t>(sub.return_width, 64u);
    ret->gpr0 = call_ret.bits.ToTwoState().Resize(rw, sub.return_signed).ToU64().value_or(0);
  } else if (sub.return_dpi_type == svpp::ir::DpiTypeKind::kInt64 ||
             sub.return_dpi_type == svpp::ir::DpiTypeKind::kChandle) {
    ret->gpr0 = call_ret.bits.ToTwoState().Resize(64, sub.return_signed).ToU64().value_or(0);
  } else if (sub.return_dpi_type == svpp::ir::DpiTypeKind::kUint32) {
    ret->gpr0 = call_ret.bits.ToTwoState().Resize(32, false).ToU64().value_or(0);
  } else {
    ret->gpr0 = call_ret.bits.ToTwoState().Resize(32, sub.return_signed).ToU64().value_or(0);
  }
}

}  // extern "C"
