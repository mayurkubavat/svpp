// =============================================================================
// libs/svpp_dpi/src/dpi_abi_dispatch.cpp — Full C ABI Dispatch (>6 args & real)
// =============================================================================

#include <array>
#include <cstdint>
#include <cstring>

#include "dpi_internal.hpp"

namespace svpp::dpi::detail {

namespace {

#if defined(__clang__)
#define SVPP_NO_FN_SAN __attribute__((no_sanitize("function")))
#else
#define SVPP_NO_FN_SAN
#endif

SVPP_NO_FN_SAN
uint64_t InvokeIntOnly64(void* sym, size_t n, const std::array<uintptr_t, 16>& a) noexcept {
  using U = uintptr_t;
  switch (n) {
    case 0:
      return reinterpret_cast<uint64_t (*)()>(sym)();
    case 1:
      return reinterpret_cast<uint64_t (*)(U)>(sym)(a[0]);
    case 2:
      return reinterpret_cast<uint64_t (*)(U, U)>(sym)(a[0], a[1]);
    case 3:
      return reinterpret_cast<uint64_t (*)(U, U, U)>(sym)(a[0], a[1], a[2]);
    case 4:
      return reinterpret_cast<uint64_t (*)(U, U, U, U)>(sym)(a[0], a[1], a[2], a[3]);
    case 5:
      return reinterpret_cast<uint64_t (*)(U, U, U, U, U)>(sym)(a[0], a[1], a[2], a[3], a[4]);
    case 6:
      return reinterpret_cast<uint64_t (*)(U, U, U, U, U, U)>(sym)(a[0], a[1], a[2], a[3], a[4],
                                                                   a[5]);
    case 7:
      return reinterpret_cast<uint64_t (*)(U, U, U, U, U, U, U)>(sym)(a[0], a[1], a[2], a[3], a[4],
                                                                      a[5], a[6]);
    case 8:
      return reinterpret_cast<uint64_t (*)(U, U, U, U, U, U, U, U)>(sym)(a[0], a[1], a[2], a[3],
                                                                         a[4], a[5], a[6], a[7]);
    case 9:
      return reinterpret_cast<uint64_t (*)(U, U, U, U, U, U, U, U, U)>(sym)(
          a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8]);
    case 10:
      return reinterpret_cast<uint64_t (*)(U, U, U, U, U, U, U, U, U, U)>(sym)(
          a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9]);
    case 11:
      return reinterpret_cast<uint64_t (*)(U, U, U, U, U, U, U, U, U, U, U)>(sym)(
          a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10]);
    case 12:
      return reinterpret_cast<uint64_t (*)(U, U, U, U, U, U, U, U, U, U, U, U)>(sym)(
          a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11]);
    case 13:
      return reinterpret_cast<uint64_t (*)(U, U, U, U, U, U, U, U, U, U, U, U, U)>(sym)(
          a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12]);
    case 14:
      return reinterpret_cast<uint64_t (*)(U, U, U, U, U, U, U, U, U, U, U, U, U, U)>(sym)(
          a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12], a[13]);
    case 15:
      return reinterpret_cast<uint64_t (*)(U, U, U, U, U, U, U, U, U, U, U, U, U, U, U)>(sym)(
          a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12], a[13],
          a[14]);
    default:
      return reinterpret_cast<uint64_t (*)(U, U, U, U, U, U, U, U, U, U, U, U, U, U, U, U)>(sym)(
          a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12], a[13],
          a[14], a[15]);
  }
}

SVPP_NO_FN_SAN
void InvokeIntOnlyVoid(void* sym, size_t n, const std::array<uintptr_t, 16>& a) noexcept {
  using U = uintptr_t;
  switch (n) {
    case 0:
      reinterpret_cast<void (*)()>(sym)();
      return;
    case 1:
      reinterpret_cast<void (*)(U)>(sym)(a[0]);
      return;
    case 2:
      reinterpret_cast<void (*)(U, U)>(sym)(a[0], a[1]);
      return;
    case 3:
      reinterpret_cast<void (*)(U, U, U)>(sym)(a[0], a[1], a[2]);
      return;
    case 4:
      reinterpret_cast<void (*)(U, U, U, U)>(sym)(a[0], a[1], a[2], a[3]);
      return;
    case 5:
      reinterpret_cast<void (*)(U, U, U, U, U)>(sym)(a[0], a[1], a[2], a[3], a[4]);
      return;
    case 6:
      reinterpret_cast<void (*)(U, U, U, U, U, U)>(sym)(a[0], a[1], a[2], a[3], a[4], a[5]);
      return;
    case 7:
      reinterpret_cast<void (*)(U, U, U, U, U, U, U)>(sym)(a[0], a[1], a[2], a[3], a[4], a[5],
                                                           a[6]);
      return;
    case 8:
      reinterpret_cast<void (*)(U, U, U, U, U, U, U, U)>(sym)(a[0], a[1], a[2], a[3], a[4], a[5],
                                                              a[6], a[7]);
      return;
    case 9:
      reinterpret_cast<void (*)(U, U, U, U, U, U, U, U, U)>(sym)(a[0], a[1], a[2], a[3], a[4], a[5],
                                                                 a[6], a[7], a[8]);
      return;
    case 10:
      reinterpret_cast<void (*)(U, U, U, U, U, U, U, U, U, U)>(sym)(a[0], a[1], a[2], a[3], a[4],
                                                                    a[5], a[6], a[7], a[8], a[9]);
      return;
    case 11:
      reinterpret_cast<void (*)(U, U, U, U, U, U, U, U, U, U, U)>(sym)(
          a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10]);
      return;
    case 12:
      reinterpret_cast<void (*)(U, U, U, U, U, U, U, U, U, U, U, U)>(sym)(
          a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11]);
      return;
    case 13:
      reinterpret_cast<void (*)(U, U, U, U, U, U, U, U, U, U, U, U, U)>(sym)(
          a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12]);
      return;
    case 14:
      reinterpret_cast<void (*)(U, U, U, U, U, U, U, U, U, U, U, U, U, U)>(sym)(
          a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12], a[13]);
      return;
    case 15:
      reinterpret_cast<void (*)(U, U, U, U, U, U, U, U, U, U, U, U, U, U, U)>(sym)(
          a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12], a[13],
          a[14]);
      return;
    default:
      reinterpret_cast<void (*)(U, U, U, U, U, U, U, U, U, U, U, U, U, U, U, U)>(sym)(
          a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12], a[13],
          a[14], a[15]);
      return;
  }
}

// On both AAPCS64 (macOS arm64 / Linux aarch64) and SysV AMD64 (Linux x86-64), up to 6
// integer/pointer arguments and up to 8 double arguments occupy disjoint register banks
// (`x0..x5` / `rdi..r9` vs `d0..d7` / `xmm0..xmm7`) independent of parameter interleaving.
template <typename Ret>
SVPP_NO_FN_SAN Ret InvokeMixedRegBanks(void* sym, const std::array<uintptr_t, 16>& gi,
                                       const std::array<double, 8>& fp) noexcept {
  using U = uintptr_t;
  using Fn =
      Ret (*)(U, U, U, U, U, U, double, double, double, double, double, double, double, double);
  return reinterpret_cast<Fn>(sym)(gi[0], gi[1], gi[2], gi[3], gi[4], gi[5], fp[0], fp[1], fp[2],
                                   fp[3], fp[4], fp[5], fp[6], fp[7]);
}

// On Apple Silicon ARM64 (Darwin PCS), stack-spilled integer arguments (index >= 8) are
// packed at their natural byte alignment (1/4/8 bytes) rather than widened to 8-byte slots.
size_t PackStackArgsForAbi(size_t n_int, const std::array<uintptr_t, 16>& src,
                           const std::array<uint8_t, 16>& sizes,
                           std::array<uintptr_t, 16>& dst) noexcept {
  dst = src;
#if defined(__APPLE__) && defined(__aarch64__)
  if (n_int <= 8u) {
    return n_int;
  }
  std::array<uint8_t, 64> stack_bytes{};
  size_t off = 0u;
  for (size_t i = 8u; i < n_int && i < 16u; ++i) {
    const size_t sz = (sizes[i] == 1u || sizes[i] == 4u || sizes[i] == 8u) ? sizes[i] : 8u;
    off = (off + sz - 1u) & ~(sz - 1u);
    if (off + sz > stack_bytes.size()) {
      break;
    }
    const auto val = static_cast<uint64_t>(src[i]);
    std::memcpy(stack_bytes.data() + off, &val, sz);
    off += sz;
  }
  const size_t stack_slots = (off + 7u) / 8u;
  for (size_t s = 0u; s < stack_slots; ++s) {
    uint64_t slot = 0ULL;
    std::memcpy(&slot, stack_bytes.data() + s * 8u, 8u);
    dst[8u + s] = static_cast<uintptr_t>(slot);
  }
  return 8u + stack_slots;
#else
  (void)sizes;
  return n_int;
#endif
}

}  // namespace

uint64_t DispatchCAbiInt64(void* sym, size_t n_int, size_t n_fp,
                           const std::array<uintptr_t, 16>& int_args,
                           const std::array<uint8_t, 16>& int_sizes,
                           const std::array<double, 8>& fp_args) noexcept {
  if (n_fp == 0u) {
    std::array<uintptr_t, 16> packed{};
    const size_t eff_n = PackStackArgsForAbi(n_int, int_args, int_sizes, packed);
    return InvokeIntOnly64(sym, eff_n, packed);
  }
  return InvokeMixedRegBanks<uint64_t>(sym, int_args, fp_args);
}

double DispatchCAbiDouble(void* sym, size_t n_int, size_t n_fp,
                          const std::array<uintptr_t, 16>& int_args,
                          const std::array<uint8_t, 16>& int_sizes,
                          const std::array<double, 8>& fp_args) noexcept {
  (void)int_sizes;
  if (n_int == 0u && n_fp == 0u) {
    return reinterpret_cast<double (*)()>(sym)();
  }
  return InvokeMixedRegBanks<double>(sym, int_args, fp_args);
}

void DispatchCAbiVoid(void* sym, size_t n_int, size_t n_fp,
                      const std::array<uintptr_t, 16>& int_args,
                      const std::array<uint8_t, 16>& int_sizes,
                      const std::array<double, 8>& fp_args) noexcept {
  if (n_fp == 0u) {
    std::array<uintptr_t, 16> packed{};
    const size_t eff_n = PackStackArgsForAbi(n_int, int_args, int_sizes, packed);
    InvokeIntOnlyVoid(sym, eff_n, packed);
    return;
  }
  InvokeMixedRegBanks<void>(sym, int_args, fp_args);
}

}  // namespace svpp::dpi::detail
