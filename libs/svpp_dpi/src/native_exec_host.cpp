// =============================================================================
// svpp_dpi/src/native_exec_host.cpp — Host-Side Native Fused Model Compiler,
// Dynamic Library Loader & InFormal SEC Translation Validation Runner
// =============================================================================
//
// Isolated in `svpp_dpi` (never linked into sandboxed Mac App Store binaries)
// so `svpp_sim` remains strictly free of subprocess execution and `dlopen`.
// =============================================================================

#include <fmt/format.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#include <sys/wait.h>
#endif

#include <array>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "svpp/sim/ir_cache_codegen.hpp"

namespace svpp::sim {

namespace {

std::string QuoteShellArg(const std::filesystem::path& p) {
  std::string out = "'";
  for (char c : p.string()) {
    if (c == '\'') {
      out += "'\\''";
    } else {
      out.push_back(c);
    }
  }
  out.push_back('\'');
  return out;
}

std::string RunCommandCapture(const std::string& cmd, int& exit_code) {
  std::string out;
#ifdef _WIN32
  FILE* pipe = _popen(cmd.c_str(), "r");
#else
  // NOLINTNEXTLINE(bugprone-command-processor)
  FILE* pipe = popen(cmd.c_str(), "r");
#endif
  if (pipe == nullptr) {
    exit_code = -1;
    return out;
  }
  std::array<char, 512> buf{};
  while (std::fgets(buf.data(), static_cast<int>(buf.size()), pipe) != nullptr) {
    out += buf.data();
  }
#ifdef _WIN32
  exit_code = _pclose(pipe);
#else
  const int st = pclose(pipe);
  exit_code = WIFEXITED(st) ? WEXITSTATUS(st) : st;
#endif
  return out;
}

}  // namespace

Result<std::filesystem::path> CompileNativeEmbedLibrary(const NativeExportArtifacts& artifacts,
                                                        const std::filesystem::path& output_lib) {
  if (output_lib.has_parent_path()) {
    std::error_code ec;
    std::filesystem::create_directories(output_lib.parent_path(), ec);
  }
#ifdef __APPLE__
  const std::string shared_flag = "-dynamiclib";
#else
  const std::string shared_flag = "-shared";
#endif
  const std::string cmd =
      fmt::format("c++ -std=c++20 -O2 -ffp-contract=off -fPIC {} -I{} {} -o {} 2>&1", shared_flag,
                  QuoteShellArg(artifacts.header_path.parent_path()),
                  QuoteShellArg(artifacts.source_path), QuoteShellArg(output_lib));
  int rc = 0;
  const std::string log = RunCommandCapture(cmd, rc);
  if (rc != 0 || !std::filesystem::exists(output_lib)) {
    return std::unexpected(
        Error::Make(ErrorCode::kCompile,
                    fmt::format("native C++20 codegen compile failed (rc={}): {}", rc, log)));
  }
  return output_lib;
}

NativeModelHandle::~NativeModelHandle() {
  Close();
}

NativeModelHandle::NativeModelHandle(NativeModelHandle&& other) noexcept
    : dl_handle_(other.dl_handle_),
      model_ptr_(other.model_ptr_),
      fn_destroy_(other.fn_destroy_),
      fn_reset_(other.fn_reset_),
      fn_set_u64_(other.fn_set_u64_),
      fn_set_4s_(other.fn_set_4s_),
      fn_eval_(other.fn_eval_),
      fn_step_(other.fn_step_),
      fn_get_u64_(other.fn_get_u64_),
      fn_get_4s_(other.fn_get_4s_),
      fn_sig_count_(other.fn_sig_count_),
      fn_sig_name_(other.fn_sig_name_),
      fn_is_2s_(other.fn_is_2s_) {
  other.dl_handle_ = nullptr;
  other.model_ptr_ = nullptr;
}

NativeModelHandle& NativeModelHandle::operator=(NativeModelHandle&& other) noexcept {
  if (this != &other) {
    Close();
    dl_handle_ = other.dl_handle_;
    model_ptr_ = other.model_ptr_;
    fn_destroy_ = other.fn_destroy_;
    fn_reset_ = other.fn_reset_;
    fn_set_u64_ = other.fn_set_u64_;
    fn_set_4s_ = other.fn_set_4s_;
    fn_eval_ = other.fn_eval_;
    fn_step_ = other.fn_step_;
    fn_get_u64_ = other.fn_get_u64_;
    fn_get_4s_ = other.fn_get_4s_;
    fn_sig_count_ = other.fn_sig_count_;
    fn_sig_name_ = other.fn_sig_name_;
    fn_is_2s_ = other.fn_is_2s_;
    other.dl_handle_ = nullptr;
    other.model_ptr_ = nullptr;
  }
  return *this;
}

void NativeModelHandle::Close() noexcept {
  if (model_ptr_ != nullptr && fn_destroy_ != nullptr) {
    fn_destroy_(model_ptr_);
  }
  model_ptr_ = nullptr;
#ifndef _WIN32
  if (dl_handle_ != nullptr) {
    dlclose(dl_handle_);
  }
#endif
  dl_handle_ = nullptr;
}

Result<NativeModelHandle> NativeModelHandle::Load(const std::filesystem::path& lib_path,
                                                  std::string_view model_prefix) {
#ifdef _WIN32
  (void)lib_path;
  (void)model_prefix;
  return std::unexpected(
      Error::Make(ErrorCode::kUnsupportedConstruct, "dlopen unavailable on Windows"));
#else
  void* h = dlopen(lib_path.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (h == nullptr) {
    const char* err = dlerror();
    return std::unexpected(
        Error::Make(ErrorCode::kRuntime,
                    fmt::format("dlopen('{}') failed: {}", lib_path.string(), err ? err : "")));
  }
  auto lookup = [&](std::string_view suffix) -> void* {
    const std::string sym = std::string(model_prefix) + std::string(suffix);
    return dlsym(h, sym.c_str());
  };
  NativeModelHandle mh;
  mh.dl_handle_ = h;
  auto* fn_create = reinterpret_cast<void* (*)()>(lookup("_create"));
  mh.fn_destroy_ = reinterpret_cast<void (*)(void*)>(lookup("_destroy"));
  mh.fn_reset_ = reinterpret_cast<void (*)(void*)>(lookup("_reset"));
  mh.fn_set_u64_ = reinterpret_cast<void (*)(void*, uint32_t, uint64_t)>(lookup("_set_u64"));
  mh.fn_set_4s_ =
      reinterpret_cast<void (*)(void*, uint32_t, uint64_t, uint64_t)>(lookup("_set_4state"));
  mh.fn_eval_ = reinterpret_cast<void (*)(void*)>(lookup("_eval"));
  mh.fn_step_ = reinterpret_cast<void (*)(void*)>(lookup("_step"));
  mh.fn_get_u64_ = reinterpret_cast<uint64_t (*)(const void*, uint32_t)>(lookup("_get_u64"));
  mh.fn_get_4s_ = reinterpret_cast<void (*)(const void*, uint32_t, uint64_t*, uint64_t*)>(
      lookup("_get_4state"));
  mh.fn_sig_count_ = reinterpret_cast<uint32_t (*)(const void*)>(lookup("_signal_count"));
  mh.fn_sig_name_ =
      reinterpret_cast<const char* (*)(const void*, uint32_t)>(lookup("_signal_name"));
  mh.fn_is_2s_ = reinterpret_cast<int (*)(const void*)>(lookup("_is_two_state"));
  if (fn_create == nullptr || mh.fn_destroy_ == nullptr || mh.fn_eval_ == nullptr ||
      mh.fn_step_ == nullptr || mh.fn_get_4s_ == nullptr) {
    return std::unexpected(Error::Make(ErrorCode::kRuntime,
                                       "missing required exported C ABI symbol in native library"));
  }
  mh.model_ptr_ = fn_create();
  return mh;
#endif
}

void NativeModelHandle::Reset() noexcept {
  if (model_ptr_ != nullptr && fn_reset_ != nullptr) {
    fn_reset_(model_ptr_);
  }
}

void NativeModelHandle::SetU64(uint32_t sig_idx, uint64_t val) noexcept {
  if (model_ptr_ != nullptr && fn_set_u64_ != nullptr) {
    fn_set_u64_(model_ptr_, sig_idx, val);
  }
}

void NativeModelHandle::Set4State(uint32_t sig_idx, uint64_t aval, uint64_t bval) noexcept {
  if (model_ptr_ != nullptr && fn_set_4s_ != nullptr) {
    fn_set_4s_(model_ptr_, sig_idx, aval, bval);
  }
}

void NativeModelHandle::Eval() noexcept {
  if (model_ptr_ != nullptr && fn_eval_ != nullptr) {
    fn_eval_(model_ptr_);
  }
}

void NativeModelHandle::Step() noexcept {
  if (model_ptr_ != nullptr && fn_step_ != nullptr) {
    fn_step_(model_ptr_);
  }
}

uint64_t NativeModelHandle::GetU64(uint32_t sig_idx) const noexcept {
  return (model_ptr_ != nullptr && fn_get_u64_ != nullptr) ? fn_get_u64_(model_ptr_, sig_idx)
                                                           : 0ULL;
}

std::pair<uint64_t, uint64_t> NativeModelHandle::Get4State(uint32_t sig_idx) const noexcept {
  uint64_t a = 0;
  uint64_t b = 0;
  if (model_ptr_ != nullptr && fn_get_4s_ != nullptr) {
    fn_get_4s_(model_ptr_, sig_idx, &a, &b);
  }
  return {a, b};
}

uint32_t NativeModelHandle::SignalCount() const noexcept {
  return (model_ptr_ != nullptr && fn_sig_count_ != nullptr) ? fn_sig_count_(model_ptr_) : 0u;
}

std::string_view NativeModelHandle::SignalName(uint32_t sig_idx) const noexcept {
  if (model_ptr_ == nullptr || fn_sig_name_ == nullptr) {
    return {};
  }
  const char* s = fn_sig_name_(model_ptr_, sig_idx);
  return (s != nullptr) ? std::string_view(s) : std::string_view{};
}

bool NativeModelHandle::IsTwoState() const noexcept {
  return model_ptr_ != nullptr && fn_is_2s_ != nullptr && fn_is_2s_(model_ptr_) != 0;
}

std::optional<uint32_t> NativeModelHandle::FindSignal(std::string_view full_path) const noexcept {
  const uint32_t n = SignalCount();
  for (uint32_t i = 0u; i < n; ++i) {
    if (SignalName(i) == full_path) {
      return i;
    }
  }
  return std::nullopt;
}

Result<SecValidationResult> RunInformalSecValidation(const ir::SimDesign& design,
                                                     const std::filesystem::path& work_dir,
                                                     bool specialize_two_state, bool inject_mutant,
                                                     const std::filesystem::path& informal_bin) {
  std::error_code ec;
  std::filesystem::create_directories(work_dir, ec);
  SVPP_ASSIGN_OR_RETURN(std::string btor2,
                        EmitBtor2SecMiter(design, specialize_two_state, inject_mutant));
  const std::filesystem::path miter_path =
      work_dir / (inject_mutant ? "sec_miter_mutant.btor2" : "sec_miter_equiv.btor2");
  {
    std::ofstream ofs(miter_path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "failed writing Btor2 SEC miter"));
    }
    ofs << btor2;
  }

  std::filesystem::path solver = informal_bin;
  if (solver.empty()) {
    const std::filesystem::path default_informal =
        "/Users/mkubavat/Silicon/git/informal/target/release/informal";
    if (std::filesystem::exists(default_informal)) {
      solver = default_informal;
    }
  }
  if (solver.empty() || !std::filesystem::exists(solver)) {
    return std::unexpected(Error::Make(ErrorCode::kRuntime,
                                       "informal binary not found for SEC translation validation"));
  }

  const std::string cmd =
      fmt::format("{} check --json --only informal-kind,informal-bmc --timeout 15 {} 2>/dev/null",
                  QuoteShellArg(solver), QuoteShellArg(miter_path));
  int rc = 0;
  const std::string out = RunCommandCapture(cmd, rc);
  const bool is_safe = (out.find(R"("verdict": "safe")") != std::string::npos || rc == 20);
  const bool is_unsafe = (out.find(R"("verdict": "unsafe")") != std::string::npos || rc == 10);
  return SecValidationResult{
      .equivalent = is_safe && !is_unsafe,
      .counterexample_found = is_unsafe,
      .solver_used = solver.string(),
      .solver_output = out,
      .miter_path = miter_path,
  };
}

}  // namespace svpp::sim
