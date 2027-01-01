// =============================================================================
// libs/svpp_dpi/src/dpi_fiber_abi.cpp — IEEE 1800-2023 §35 Multi-Arg / FP ABI
// & Cooperative Suspending DPI-C Task Fibers
// =============================================================================
//
// @file dpi_fiber_abi.cpp
// @brief Implements native C ABI import invocation (`InvokeNativeDpiImport`)
//        and cooperative lockstep fiber sessions for suspending DPI-C tasks.
//
// Invariants:
//   - System V AMD64 assembly is guarded with `&& !defined(_WIN32)`.
//   - `InvokeNativeDpiImport()` validates `args.size() >= sub.args.size()`
//     before marshaling any arguments or writing back output parameters.
// =============================================================================

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <bit>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "dpi_internal.hpp"

extern "C" {

struct SvppDpiAbiRet {
  uint64_t gpr0;
  uint64_t fpr0;
};

#if defined(__aarch64__)
void svpp_dpi_arm64_call(void* fn, const uint64_t* gpr, const uint64_t* fpr,
                         const uint8_t* stack_data, size_t stack_bytes, SvppDpiAbiRet* ret);
#elif defined(__x86_64__) && !defined(_WIN32)
void svpp_dpi_x64_call(void* fn, const uint64_t* gpr, const uint64_t* fpr,
                       const uint8_t* stack_data, size_t stack_bytes, SvppDpiAbiRet* ret);
#endif

}  // extern "C"

#if defined(__APPLE__)
#define SVPP_ASM_SYM(name) "_" #name
#else
#define SVPP_ASM_SYM(name) #name
#endif

#if defined(__aarch64__)

__asm__(
    ".text\n"
    ".globl " SVPP_ASM_SYM(svpp_dpi_arm64_call) "\n"
    ".p2align 2\n"
    SVPP_ASM_SYM(svpp_dpi_arm64_call) ":\n"
    "  stp x29, x30, [sp, #-32]!\n"
    "  stp x19, x20, [sp, #16]\n"
    "  mov x29, sp\n"
    "  mov x19, x5\n"
    "  mov x16, x0\n"
    "  mov x9, x1\n"
    "  mov x10, x2\n"
    "  cbz x4, 2f\n"
    "  sub sp, sp, x4\n"
    "  mov x11, sp\n"
    "  mov x12, x3\n"
    "  mov x13, x4\n"
    "1:\n"
    "  ldp x14, x15, [x12], #16\n"
    "  stp x14, x15, [x11], #16\n"
    "  subs x13, x13, #16\n"
    "  b.ne 1b\n"
    "2:\n"
    "  ldp d0, d1, [x10, #0]\n"
    "  ldp d2, d3, [x10, #16]\n"
    "  ldp d4, d5, [x10, #32]\n"
    "  ldp d6, d7, [x10, #48]\n"
    "  ldp x0, x1, [x9, #0]\n"
    "  ldp x2, x3, [x9, #16]\n"
    "  ldp x4, x5, [x9, #32]\n"
    "  ldp x6, x7, [x9, #48]\n"
    "  blr x16\n"
    "  str x0, [x19, #0]\n"
    "  str d0, [x19, #8]\n"
    "  mov sp, x29\n"
    "  ldp x19, x20, [sp, #16]\n"
    "  ldp x29, x30, [sp], #32\n"
    "  ret\n");

#elif defined(__x86_64__) && !defined(_WIN32)

__asm__(
    ".text\n"
    ".globl " SVPP_ASM_SYM(svpp_dpi_x64_call) "\n"
    ".p2align 4\n"
    SVPP_ASM_SYM(svpp_dpi_x64_call) ":\n"
    "  pushq %rbp\n"
    "  movq %rsp, %rbp\n"
    "  pushq %rbx\n"
    "  pushq %r12\n"
    "  movq %r9, %rbx\n"
    "  movq %rdi, %r11\n"
    "  movq %rsi, %r10\n"
    "  movq %rdx, %r12\n"
    "  testq %r8, %r8\n"
    "  jz 2f\n"
    "  subq %r8, %rsp\n"
    "  movq %rsp, %rdi\n"
    "  movq %rcx, %rsi\n"
    "  movq %r8, %rcx\n"
    "  rep movsb\n"
    "2:\n"
    "  movsd 0(%r12), %xmm0\n"
    "  movsd 8(%r12), %xmm1\n"
    "  movsd 16(%r12), %xmm2\n"
    "  movsd 24(%r12), %xmm3\n"
    "  movsd 32(%r12), %xmm4\n"
    "  movsd 40(%r12), %xmm5\n"
    "  movsd 48(%r12), %xmm6\n"
    "  movsd 56(%r12), %xmm7\n"
    "  movq 0(%r10), %rdi\n"
    "  movq 8(%r10), %rsi\n"
    "  movq 16(%r10), %rdx\n"
    "  movq 24(%r10), %rcx\n"
    "  movq 32(%r10), %r8\n"
    "  movq 40(%r10), %r9\n"
    "  xorl %eax, %eax\n"
    "  call *%r11\n"
    "  movq %rax, 0(%rbx)\n"
    "  movsd %xmm0, 8(%rbx)\n"
    "  leaq -16(%rbp), %rsp\n"
    "  popq %r12\n"
    "  popq %rbx\n"
    "  popq %rbp\n"
    "  ret\n");

#endif

namespace svpp::dpi::detail {

namespace {

thread_local bool g_dpi_disabled_state = false;

struct FiberBridge {
  enum class Phase : uint8_t {
    kRunningFiber,
    kYieldedExport,
    kCompleted,
    kAborted,
  };

  std::mutex mu;
  std::condition_variable cv;
  Phase phase = Phase::kRunningFiber;

  uint32_t req_export_sub_id = 0;
  std::vector<sim::DpiArgVal> req_export_args;
  std::vector<sim::DpiArgVal> rep_export_args;
  sim::DpiArgVal rep_export_ret;
  bool rep_export_failed = false;

  sim::DpiArgVal final_import_ret;
  std::optional<Error> final_error;
};

thread_local FiberBridge* g_active_fiber_bridge = nullptr;

class DpiTaskFiberSessionImpl final : public sim::DpiTaskFiberSession {
 public:
  DpiTaskFiberSessionImpl(void* sym, const ir::SimSubprogram& sub, svScope call_scope,
                          void* parent_dpi_state, std::vector<sim::DpiArgVal> args)
      : args_(std::move(args)), bridge_(std::make_shared<FiberBridge>()) {
    worker_ =
        std::thread([this, sym, sub_ptr = &sub, call_scope, parent_dpi_state, br = bridge_]() {
          BindFiberActiveDpiStatePtr(parent_dpi_state);
          g_active_fiber_bridge = br.get();
          svScope prev_scope = svSetScope(call_scope);

          auto res = InvokeNativeDpiImport(sym, *sub_ptr, args_);

          svSetScope(prev_scope);
          g_active_fiber_bridge = nullptr;
          BindFiberActiveDpiStatePtr(nullptr);

          {
            std::scoped_lock lk(br->mu);
            if (br->phase != FiberBridge::Phase::kAborted) {
              if (res.has_value()) {
                br->final_import_ret = std::move(*res);
              } else {
                br->final_error = std::move(res).error();
              }
              br->phase = FiberBridge::Phase::kCompleted;
            }
          }
          br->cv.notify_one();
        });
  }

  ~DpiTaskFiberSessionImpl() override { Abort(); }

  sim::DpiFiberYield WaitForFiberEvent() {
    std::unique_lock<std::mutex> lk(bridge_->mu);
    bridge_->cv.wait(lk, [&]() { return bridge_->phase != FiberBridge::Phase::kRunningFiber; });
    if (bridge_->phase == FiberBridge::Phase::kYieldedExport) {
      return sim::DpiFiberYield{
          .kind = sim::DpiFiberYield::Kind::kYieldForExport,
          .export_sub_id = bridge_->req_export_sub_id,
          .export_args = std::move(bridge_->req_export_args),
      };
    }
    if (bridge_->final_error.has_value()) {
      sim::DpiFiberYield y{
          .kind = sim::DpiFiberYield::Kind::kError,
          .error = std::move(bridge_->final_error),
      };
      lk.unlock();
      JoinIfNeeded();
      return y;
    }
    sim::DpiFiberYield y{
        .kind = sim::DpiFiberYield::Kind::kCompleted,
        .import_ret = std::move(bridge_->final_import_ret),
    };
    lk.unlock();
    JoinIfNeeded();
    return y;
  }

  sim::DpiFiberYield ResumeFromExport(const std::vector<sim::DpiArgVal>& updated_export_args,
                                      const sim::DpiArgVal& export_ret, bool failed) override {
    {
      std::scoped_lock lk(bridge_->mu);
      if (bridge_->phase == FiberBridge::Phase::kCompleted ||
          bridge_->phase == FiberBridge::Phase::kAborted) {
        return sim::DpiFiberYield{.kind = sim::DpiFiberYield::Kind::kCompleted};
      }
      bridge_->rep_export_args = updated_export_args;
      bridge_->rep_export_ret = export_ret;
      bridge_->rep_export_failed = failed;
      bridge_->phase = FiberBridge::Phase::kRunningFiber;
    }
    bridge_->cv.notify_one();
    return WaitForFiberEvent();
  }

  std::vector<sim::DpiArgVal>& ImportArgs() noexcept override { return args_; }

  void Abort() noexcept override {
    {
      std::scoped_lock lk(bridge_->mu);
      bridge_->phase = FiberBridge::Phase::kAborted;
      bridge_->rep_export_failed = true;
    }
    bridge_->cv.notify_one();
    JoinIfNeeded();
  }

 private:
  void JoinIfNeeded() noexcept {
    if (worker_.joinable()) {
      worker_.join();
    }
  }

  std::vector<sim::DpiArgVal> args_;
  std::shared_ptr<FiberBridge> bridge_;
  std::thread worker_;
};

struct AbiArgPushState {
  static constexpr size_t kGprLimit =
#if defined(__aarch64__)
      8u;
#elif defined(__x86_64__) && !defined(_WIN32)
      6u;
#else
      8u;
#endif
  static constexpr size_t kFprLimit = 8u;

  std::array<uint64_t, 8> gpr{};
  std::array<uint64_t, 8> fpr{};
  std::array<uint8_t, 512> stack_inline{};
  std::vector<uint8_t> stack_heap;
  size_t ngpr = 0;
  size_t nfpr = 0;
  size_t stack_off = 0;

  void WriteStack(size_t align, const void* src, size_t nbytes) {
    stack_off = AlignUp(stack_off, align);
    const size_t end = stack_off + nbytes;
    if (stack_heap.empty() && end <= stack_inline.size()) {
      std::memcpy(stack_inline.data() + stack_off, src, nbytes);
    } else {
      if (stack_heap.empty()) {
        stack_heap.assign(stack_inline.begin(),
                          stack_inline.begin() + static_cast<std::ptrdiff_t>(stack_off));
      }
      if (stack_heap.size() < end) {
        stack_heap.resize(end, 0u);
      }
      std::memcpy(stack_heap.data() + stack_off, src, nbytes);
    }
    stack_off = end;
  }

  [[nodiscard]] const uint8_t* StackData(size_t aligned_bytes) {
    if (stack_heap.empty() && aligned_bytes <= stack_inline.size()) {
      return stack_inline.data();
    }
    if (stack_heap.empty()) {
      stack_heap.assign(stack_inline.begin(),
                        stack_inline.begin() + static_cast<std::ptrdiff_t>(stack_off));
    }
    if (stack_heap.size() < aligned_bytes) {
      stack_heap.resize(aligned_bytes, 0u);
    }
    return stack_heap.data();
  }

  void PushGpr(uint64_t val, size_t byte_size) {
    if (ngpr < kGprLimit) {
      gpr[ngpr++] = val;
      return;
    }
#if defined(__aarch64__) && defined(__APPLE__)
    const size_t align = std::clamp<size_t>(byte_size, 1u, 8u);
    WriteStack(align, &val, byte_size);
#else
    (void)byte_size;
    WriteStack(8u, &val, 8u);
#endif
  }

  void PushDouble(double d) {
    const auto bits = std::bit_cast<uint64_t>(d);
    if (nfpr < kFprLimit) {
      fpr[nfpr++] = bits;
      return;
    }
    WriteStack(8u, &bits, 8u);
  }

  void PushFloat(float f) {
    const auto bits32 = std::bit_cast<uint32_t>(f);
    if (nfpr < kFprLimit) {
      fpr[nfpr++] = static_cast<uint64_t>(bits32);
      return;
    }
#if defined(__aarch64__) && defined(__APPLE__)
    WriteStack(4u, &bits32, 4u);
#else
    const uint64_t bits64 = static_cast<uint64_t>(bits32);
    WriteStack(8u, &bits64, 8u);
#endif
  }
};

}  // namespace

void SetThreadDpiDisabledState(bool disabled) noexcept {
  g_dpi_disabled_state = disabled;
}

bool TryYieldActiveFiberForExport(uint32_t export_sub_id, std::vector<sim::DpiArgVal>& args,
                                  sim::DpiArgVal& out_ret, bool& out_failed) {
  FiberBridge* br = g_active_fiber_bridge;
  if (br == nullptr) {
    return false;
  }
  std::unique_lock<std::mutex> lk(br->mu);
  if (br->phase == FiberBridge::Phase::kAborted) {
    g_dpi_disabled_state = true;
    out_failed = true;
    return true;
  }
  br->req_export_sub_id = export_sub_id;
  br->req_export_args = args;
  br->phase = FiberBridge::Phase::kYieldedExport;
  br->cv.notify_one();

  br->cv.wait(lk, [&]() {
    return br->phase == FiberBridge::Phase::kRunningFiber ||
           br->phase == FiberBridge::Phase::kAborted;
  });
  if (br->phase == FiberBridge::Phase::kAborted || br->rep_export_failed) {
    if (br->phase == FiberBridge::Phase::kAborted) g_dpi_disabled_state = true;
    out_failed = true;
    return true;
  }
  args = std::move(br->rep_export_args);
  out_ret = std::move(br->rep_export_ret);
  out_failed = false;
  return true;
}

Result<sim::DpiArgVal> InvokeNativeDpiImport(void* sym, const ir::SimSubprogram& sub,
                                             std::vector<sim::DpiArgVal>& args) {
  if (args.size() < sub.args.size()) {
    return std::unexpected(Error::Make(
        ErrorCode::kRuntime, fmt::format("DPI-C import '{}' requires {} arguments, got {}",
                                         sub.dpi_c_name, sub.args.size(), args.size())));
  }
  if (!sub.returns_void &&
      (sub.return_dpi_type == ir::DpiTypeKind::kLogicVec ||
       sub.return_dpi_type == ir::DpiTypeKind::kBitVec) &&
      sub.return_width > 32u) {
    return std::unexpected(Error::Make(
        ErrorCode::kRuntime,
        fmt::format(
            "DPI-C import '{}' has {}-bit {} vector return; IEEE 1800 §35.5.5 limits "
            "packed vector DPI function return values to <= 32 bits (use an output argument "
            "instead)",
            sub.dpi_c_name, sub.return_width,
            sub.return_dpi_type == ir::DpiTypeKind::kLogicVec ? "4-state" : "2-state")));
  }

  struct ArgStorage {
    std::vector<svLogicVecVal> logic_vec;
    std::vector<svBitVecVal> bit_vec;
    std::unique_ptr<OpenArrayBox> open_array;
    std::vector<uint8_t> raw_buf;
    std::deque<std::string> str_arena;
    svLogic logic_scalar = sv_x;
    svBit bit_scalar = sv_0;
    int8_t i8 = 0;
    int16_t i16 = 0;
    int32_t i32 = 0;
    uint32_t u32 = 0;
    int64_t i64 = 0;
    double f64 = 0.0;
    float f32 = 0.0F;
    const char* cstr = nullptr;
  };
  std::vector<ArgStorage> storage(sub.args.size());
  AbiArgPushState abi;

  for (size_t i = 0; i < sub.args.size(); ++i) {
    const ir::SubprogramArgMeta& meta = sub.args[i];
    const sim::DpiArgVal& av = args[i];
    const bool is_out = (meta.dir != ir::ArgDir::kInput);

    if (meta.is_open_array && av.is_open_array) {
      storage[i].open_array = std::make_unique<OpenArrayBox>();
      storage[i].open_array->elem_struct_fields = meta.dpi_struct_fields;
      MarshalOpenArrayToBox(av.open_array, *storage[i].open_array);
      abi.PushGpr(reinterpret_cast<uintptr_t>(storage[i].open_array.get()), sizeof(void*));
      continue;
    }
    if (!meta.dpi_fixed_dims.empty()) {
      if (av.is_open_array && av.open_array.has_flat_buf && av.open_array.flat_byte_size > 0u &&
          !av.open_array.flat_buf.empty()) {
        abi.PushGpr(reinterpret_cast<uintptr_t>(args[i].open_array.flat_buf.data()), sizeof(void*));
        continue;
      }
      MarshalFixedArrayToC(meta, av.open_array, storage[i].raw_buf, storage[i].str_arena);
      if (storage[i].raw_buf.empty()) {
        return std::unexpected(Error::Make(
            ErrorCode::kRuntime, fmt::format("DPI-C import '{}' arg #{} fixed-array layout invalid "
                                             "or exceeds size limit",
                                             sub.dpi_c_name, i)));
      }
      abi.PushGpr(reinterpret_cast<uintptr_t>(storage[i].raw_buf.data()), sizeof(void*));
      continue;
    }

    switch (meta.dpi_type) {
      case ir::DpiTypeKind::kUnpackedStruct: {
        MarshalUnpackedStructToC(meta.dpi_struct_fields, av.bits, av.struct_strings,
                                 storage[i].raw_buf, storage[i].str_arena);
        if (storage[i].raw_buf.empty()) {
          return std::unexpected(Error::Make(
              ErrorCode::kRuntime, fmt::format("DPI-C import '{}' arg #{} unpacked-struct layout "
                                               "invalid or exceeds size/depth limit",
                                               sub.dpi_c_name, i)));
        }
        abi.PushGpr(reinterpret_cast<uintptr_t>(storage[i].raw_buf.data()), sizeof(void*));
        break;
      }
      case ir::DpiTypeKind::kInt8: {
        storage[i].i8 = static_cast<int8_t>(
            av.bits.ToTwoState().Resize(8, meta.is_signed).ToU64().value_or(0));
        if (is_out) {
          abi.PushGpr(reinterpret_cast<uintptr_t>(&storage[i].i8), sizeof(void*));
        } else {
          const uint64_t ext = meta.is_signed
                                   ? static_cast<uint64_t>(static_cast<int64_t>(storage[i].i8))
                                   : static_cast<uint64_t>(static_cast<uint8_t>(storage[i].i8));
          abi.PushGpr(ext, sizeof(int8_t));
        }
        break;
      }
      case ir::DpiTypeKind::kInt16: {
        storage[i].i16 = static_cast<int16_t>(
            av.bits.ToTwoState().Resize(16, meta.is_signed).ToU64().value_or(0));
        if (is_out) {
          abi.PushGpr(reinterpret_cast<uintptr_t>(&storage[i].i16), sizeof(void*));
        } else {
          const uint64_t ext = meta.is_signed
                                   ? static_cast<uint64_t>(static_cast<int64_t>(storage[i].i16))
                                   : static_cast<uint64_t>(static_cast<uint16_t>(storage[i].i16));
          abi.PushGpr(ext, sizeof(int16_t));
        }
        break;
      }
      case ir::DpiTypeKind::kLogicVec: {
        storage[i].logic_vec = Logic4ToSvLogicVec(av.bits.Resize(meta.width, meta.is_signed));
        if (storage[i].logic_vec.empty()) {
          storage[i].logic_vec.push_back(svLogicVecVal{.aval = 0u, .bval = 0u});
        }
        abi.PushGpr(reinterpret_cast<uintptr_t>(storage[i].logic_vec.data()), sizeof(void*));
        break;
      }
      case ir::DpiTypeKind::kBitVec: {
        storage[i].bit_vec = Logic4ToSvBitVec(av.bits.Resize(meta.width, meta.is_signed));
        if (storage[i].bit_vec.empty()) {
          storage[i].bit_vec.push_back(0u);
        }
        abi.PushGpr(reinterpret_cast<uintptr_t>(storage[i].bit_vec.data()), sizeof(void*));
        break;
      }
      case ir::DpiTypeKind::kLogicScalar: {
        storage[i].logic_scalar = Bit4ToSvLogic(av.bits.Bit(0));
        if (is_out) {
          abi.PushGpr(reinterpret_cast<uintptr_t>(&storage[i].logic_scalar), sizeof(void*));
        } else {
          abi.PushGpr(static_cast<uint64_t>(storage[i].logic_scalar), sizeof(svLogic));
        }
        break;
      }
      case ir::DpiTypeKind::kBitScalar: {
        storage[i].bit_scalar = (av.bits.Bit(0) == Bit4::kOne) ? sv_1 : sv_0;
        if (is_out) {
          abi.PushGpr(reinterpret_cast<uintptr_t>(&storage[i].bit_scalar), sizeof(void*));
        } else {
          abi.PushGpr(static_cast<uint64_t>(storage[i].bit_scalar), sizeof(svBit));
        }
        break;
      }
      case ir::DpiTypeKind::kString: {
        storage[i].cstr = av.str.c_str();
        if (is_out) {
          abi.PushGpr(reinterpret_cast<uintptr_t>(&storage[i].cstr), sizeof(void*));
        } else {
          abi.PushGpr(reinterpret_cast<uintptr_t>(storage[i].cstr), sizeof(void*));
        }
        break;
      }
      case ir::DpiTypeKind::kReal: {
        storage[i].f64 = av.is_real
                             ? av.real_val
                             : std::bit_cast<double>(av.bits.Resize(64, false).ToU64().value_or(0));
        if (is_out) {
          abi.PushGpr(reinterpret_cast<uintptr_t>(&storage[i].f64), sizeof(void*));
        } else {
          abi.PushDouble(storage[i].f64);
        }
        break;
      }
      case ir::DpiTypeKind::kShortReal: {
        const double d = av.is_real
                             ? av.real_val
                             : std::bit_cast<double>(av.bits.Resize(64, false).ToU64().value_or(0));
        storage[i].f32 = static_cast<float>(d);
        if (is_out) {
          abi.PushGpr(reinterpret_cast<uintptr_t>(&storage[i].f32), sizeof(void*));
        } else {
          abi.PushFloat(storage[i].f32);
        }
        break;
      }
      case ir::DpiTypeKind::kInt64:
      case ir::DpiTypeKind::kChandle: {
        storage[i].i64 = static_cast<int64_t>(
            av.bits.ToTwoState()
                .Resize(64, meta.dpi_type == ir::DpiTypeKind::kInt64 && meta.is_signed)
                .ToU64()
                .value_or(0));
        if (is_out) {
          abi.PushGpr(reinterpret_cast<uintptr_t>(&storage[i].i64), sizeof(void*));
        } else {
          abi.PushGpr(static_cast<uint64_t>(storage[i].i64), sizeof(int64_t));
        }
        break;
      }
      case ir::DpiTypeKind::kUint32: {
        storage[i].u32 =
            static_cast<uint32_t>(av.bits.ToTwoState().Resize(32, false).ToU64().value_or(0));
        if (is_out) {
          abi.PushGpr(reinterpret_cast<uintptr_t>(&storage[i].u32), sizeof(void*));
        } else {
          abi.PushGpr(static_cast<uint64_t>(storage[i].u32), sizeof(uint32_t));
        }
        break;
      }
      case ir::DpiTypeKind::kVoid:
      case ir::DpiTypeKind::kInt32: {
        storage[i].i32 = static_cast<int32_t>(
            av.bits.ToTwoState().Resize(32, meta.is_signed).ToU64().value_or(0));
        if (is_out) {
          abi.PushGpr(reinterpret_cast<uintptr_t>(&storage[i].i32), sizeof(void*));
        } else {
          abi.PushGpr(static_cast<uint64_t>(static_cast<int64_t>(storage[i].i32)), sizeof(int32_t));
        }
        break;
      }
    }
  }

  const size_t stack_bytes = AlignUp(abi.stack_off, 16u);
  const uint8_t* stack_ptr = abi.StackData(stack_bytes);
  SvppDpiAbiRet raw_ret{.gpr0 = 0, .fpr0 = 0};
#if defined(__aarch64__)
  svpp_dpi_arm64_call(sym, abi.gpr.data(), abi.fpr.data(), stack_ptr, stack_bytes, &raw_ret);
#elif defined(__x86_64__) && !defined(_WIN32)
  svpp_dpi_x64_call(sym, abi.gpr.data(), abi.fpr.data(), stack_ptr, stack_bytes, &raw_ret);
#else
  (void)sym;
  (void)stack_bytes;
  (void)stack_ptr;
  return std::unexpected(
      Error::Make(ErrorCode::kUnsupportedConstruct, "unsupported CPU ABI for native DPI-C call"));
#endif

  sim::DpiArgVal ret;
  if (sub.returns_void || sub.return_dpi_type == ir::DpiTypeKind::kVoid) {
    ret.bits = Logic4::Zero(1);
  } else if (sub.return_dpi_type == ir::DpiTypeKind::kReal) {
    const auto d = std::bit_cast<double>(raw_ret.fpr0);
    ret.is_real = true;
    ret.real_val = d;
    ret.bits = Logic4::FromU64(64u, std::bit_cast<uint64_t>(d), false);
  } else if (sub.return_dpi_type == ir::DpiTypeKind::kShortReal) {
    const auto f = std::bit_cast<float>(static_cast<uint32_t>(raw_ret.fpr0 & 0xFFFF'FFFFu));
    const auto d = static_cast<double>(f);
    ret.is_real = true;
    ret.real_val = d;
    ret.bits = Logic4::FromU64(64u, std::bit_cast<uint64_t>(d), false);
  } else if (sub.return_dpi_type == ir::DpiTypeKind::kString) {
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    const auto* s = reinterpret_cast<const char*>(static_cast<uintptr_t>(raw_ret.gpr0));
    ret.is_string = true;
    ret.str = (s != nullptr) ? std::string(s) : std::string{};
    ret.bits = Logic4::Zero(1);
  } else if (sub.return_dpi_type == ir::DpiTypeKind::kLogicScalar) {
    Logic4 lv(1, false);
    lv.SetBit(0, SvLogicToBit4(static_cast<svLogic>(raw_ret.gpr0 & 0xFFu)));
    ret.bits = std::move(lv);
  } else if (sub.return_dpi_type == ir::DpiTypeKind::kBitScalar) {
    ret.bits = Logic4::FromU64(1, raw_ret.gpr0 & 1u, false);
  } else if (sub.return_dpi_type == ir::DpiTypeKind::kLogicVec) {
    // IEEE 1800 §35.5.5: <=32-bit 4-state `svLogicVecVal` returns `{aval, bval}` packed in GPR0.
    const svLogicVecVal v{
        .aval = static_cast<uint32_t>(raw_ret.gpr0 & 0xFFFF'FFFFu),
        .bval = static_cast<uint32_t>(raw_ret.gpr0 >> 32u),
    };
    const uint32_t safe_w = std::min<uint32_t>(sub.return_width, 32u);
    ret.bits = SvLogicVecToLogic4(&v, safe_w, sub.return_signed);
  } else if (sub.return_dpi_type == ir::DpiTypeKind::kBitVec) {
    ret.bits = Logic4::FromU64(sub.return_width, raw_ret.gpr0, sub.return_signed);
  } else if (sub.return_dpi_type == ir::DpiTypeKind::kInt64 ||
             sub.return_dpi_type == ir::DpiTypeKind::kChandle) {
    ret.bits = Logic4::FromU64(sub.return_width, raw_ret.gpr0, sub.return_signed);
  } else if (sub.return_dpi_type == ir::DpiTypeKind::kInt8) {
    const auto v8 = static_cast<int8_t>(raw_ret.gpr0 & 0xFFu);
    ret.bits = sub.return_signed ? Logic4::FromI64(sub.return_width, v8, true)
                                 : Logic4::FromU64(sub.return_width, raw_ret.gpr0 & 0xFFu, false);
  } else if (sub.return_dpi_type == ir::DpiTypeKind::kInt16) {
    const auto v16 = static_cast<int16_t>(raw_ret.gpr0 & 0xFFFFu);
    ret.bits = sub.return_signed ? Logic4::FromI64(sub.return_width, v16, true)
                                 : Logic4::FromU64(sub.return_width, raw_ret.gpr0 & 0xFFFFu, false);
  } else {
    const auto v32 = static_cast<int32_t>(raw_ret.gpr0 & 0xFFFF'FFFFu);
    ret.bits = sub.return_signed
                   ? Logic4::FromI64(sub.return_width, v32, true)
                   : Logic4::FromU64(sub.return_width, raw_ret.gpr0 & 0xFFFF'FFFFu, false);
  }

  for (size_t i = 0; i < sub.args.size(); ++i) {
    const ir::SubprogramArgMeta& meta = sub.args[i];
    if (meta.dir == ir::ArgDir::kInput) {
      continue;
    }
    if (meta.is_open_array && args[i].is_open_array && storage[i].open_array != nullptr) {
      MarshalBoxToOpenArray(*storage[i].open_array, args[i].open_array);
      continue;
    }
    if (!meta.dpi_fixed_dims.empty()) {
      if (args[i].is_open_array && args[i].open_array.has_flat_buf) continue;
      args[i].is_open_array = true;
      UnmarshalCToFixedArray(meta, storage[i].raw_buf.data(), storage[i].raw_buf.size(),
                             args[i].open_array);
      continue;
    }
    switch (meta.dpi_type) {
      case ir::DpiTypeKind::kUnpackedStruct:
        UnmarshalCToUnpackedStruct(meta.dpi_struct_fields, storage[i].raw_buf.data(),
                                   storage[i].raw_buf.size(), meta.width, args[i].bits,
                                   args[i].struct_strings);
        break;
      case ir::DpiTypeKind::kInt8:
        args[i].bits = meta.is_signed
                           ? Logic4::FromI64(meta.width, storage[i].i8, true)
                           : Logic4::FromU64(meta.width, static_cast<uint8_t>(storage[i].i8), false);
        break;
      case ir::DpiTypeKind::kInt16:
        args[i].bits =
            meta.is_signed
                ? Logic4::FromI64(meta.width, storage[i].i16, true)
                : Logic4::FromU64(meta.width, static_cast<uint16_t>(storage[i].i16), false);
        break;
      case ir::DpiTypeKind::kLogicVec:
        args[i].bits = SvLogicVecToLogic4(storage[i].logic_vec.data(), meta.width, meta.is_signed);
        break;
      case ir::DpiTypeKind::kBitVec:
        args[i].bits = SvBitVecToLogic4(storage[i].bit_vec.data(), meta.width, meta.is_signed);
        break;
      case ir::DpiTypeKind::kLogicScalar: {
        Logic4 lv(1, false);
        lv.SetBit(0, SvLogicToBit4(storage[i].logic_scalar));
        args[i].bits = std::move(lv);
        break;
      }
      case ir::DpiTypeKind::kBitScalar:
        args[i].bits = Logic4::FromU64(1, (storage[i].bit_scalar & 1u) != 0u ? 1u : 0u, false);
        break;
      case ir::DpiTypeKind::kString:
        args[i].is_string = true;
        args[i].str = (storage[i].cstr != nullptr) ? std::string(storage[i].cstr) : std::string{};
        break;
      case ir::DpiTypeKind::kReal:
        args[i].is_real = true;
        args[i].real_val = storage[i].f64;
        args[i].bits = Logic4::FromU64(64u, std::bit_cast<uint64_t>(storage[i].f64), false);
        break;
      case ir::DpiTypeKind::kShortReal: {
        const auto d = static_cast<double>(storage[i].f32);
        args[i].is_real = true;
        args[i].real_val = d;
        args[i].bits = Logic4::FromU64(64u, std::bit_cast<uint64_t>(d), false);
        break;
      }
      case ir::DpiTypeKind::kInt64:
      case ir::DpiTypeKind::kChandle:
        args[i].bits = Logic4::FromI64(meta.width, storage[i].i64, meta.is_signed);
        break;
      case ir::DpiTypeKind::kUint32:
        args[i].bits = Logic4::FromU64(meta.width, storage[i].u32, false);
        break;
      case ir::DpiTypeKind::kVoid:
      case ir::DpiTypeKind::kInt32:
        args[i].bits = Logic4::FromI64(meta.width, storage[i].i32, meta.is_signed);
        break;
    }
  }
  return ret;
}

std::unique_ptr<sim::DpiTaskFiberSession> StartNativeDpiTaskFiber(void* sym,
                                                                  const ir::SimSubprogram& sub,
                                                                  svScope call_scope,
                                                                  std::vector<sim::DpiArgVal> args,
                                                                  sim::DpiFiberYield& first_yield) {
  void* parent_state = CaptureActiveDpiStatePtr();
  auto session = std::make_unique<DpiTaskFiberSessionImpl>(sym, sub, call_scope, parent_state,
                                                           std::move(args));
  first_yield = session->WaitForFiberEvent();
  return session;
}

}  // namespace svpp::dpi::detail

extern "C" {

int svIsDisabledState(void) {
  return svpp::dpi::detail::g_dpi_disabled_state ? 1 : 0;
}

void svAckDisabledState(void) {
  svpp::dpi::detail::g_dpi_disabled_state = false;
}

}  // extern "C"
