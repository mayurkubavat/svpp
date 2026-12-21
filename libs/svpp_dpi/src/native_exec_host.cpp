// =============================================================================
// svpp_dpi/src/native_exec_host.cpp — Host-Side Native Fused Model Compiler,
// Dynamic Library Loader & InFormal SEC Translation Validation Runner
// =============================================================================
//
// @file native_exec_host.cpp
// @brief Implements host-side C++20 native fused model compilation, `dlopen`
//        loading (`NativeModelHandle`), and formal SEC translation validation.
//
// Invariants:
//   - Isolated in `svpp_dpi` (never linked into sandboxed Mac App Store
//     binaries) so `svpp_sim` stays free of subprocess execution and `dlopen`.
//   - Formal binary discovery uses `SVPP_INFORMAL_BIN`, `INFORMAL_BIN`, and
//     `PATH` lookup with zero hardcoded developer paths.
// =============================================================================

#include <fmt/format.h>
#include <yyjson.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#include <sys/wait.h>
#endif

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "svpp/sim/ir_cache_codegen.hpp"

namespace svpp::sim {

namespace {

std::string QuoteShellArg(const std::filesystem::path& p) {
  const std::string raw = p.string();
#ifdef _WIN32
  std::string out = "\"";
  size_t backslashes = 0;
  for (char c : raw) {
    if (c == '\\') {
      ++backslashes;
    } else if (c == '"') {
      out.append(backslashes * 2u + 1u, '\\');
      out.push_back('"');
      backslashes = 0;
    } else {
      if (backslashes > 0u) {
        out.append(backslashes, '\\');
        backslashes = 0;
      }
      out.push_back(c);
    }
  }
  if (backslashes > 0u) {
    out.append(backslashes * 2u, '\\');
  }
  out.push_back('"');
  return out;
#else
  std::string out = "'";
  for (char c : raw) {
    if (c == '\'') {
      out += "'\\''";
    } else {
      out.push_back(c);
    }
  }
  out.push_back('\'');
  return out;
#endif
}

std::optional<std::filesystem::path> FindExecutableInPath(std::string_view name) {
  const char* path_env = std::getenv("PATH");
  if (path_env == nullptr || path_env[0] == '\0') {
    return std::nullopt;
  }
#ifdef _WIN32
  constexpr char kSep = ';';
#else
  constexpr char kSep = ':';
#endif
  std::string_view remaining(path_env);
  std::error_code ec;
  while (!remaining.empty()) {
    const size_t pos = remaining.find(kSep);
    const std::string_view dir =
        (pos == std::string_view::npos) ? remaining : remaining.substr(0, pos);
    if (!dir.empty()) {
      const std::filesystem::path cand = std::filesystem::path(dir) / std::string(name);
      if (std::filesystem::is_regular_file(cand, ec)) {
        return cand;
      }
    }
    if (pos == std::string_view::npos) {
      break;
    }
    remaining.remove_prefix(pos + 1u);
  }
  return std::nullopt;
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
  while (const size_t n = std::fread(buf.data(), 1, buf.size(), pipe)) {
    out.append(buf.data(), n);
  }
  const bool read_error = std::ferror(pipe) != 0;
#ifdef _WIN32
  exit_code = _pclose(pipe);
#else
  const int st = pclose(pipe);
  exit_code = st >= 0 && WIFEXITED(st) ? WEXITSTATUS(st) : -1;
#endif
  if (read_error) {
    exit_code = -1;
  }
  return out;
}

// Reject duplicate evidence fields rather than silently choosing the first.
yyjson_val* UniqueField(yyjson_val* object, const char* field) {
  if (!yyjson_is_obj(object)) {
    return nullptr;
  }
  yyjson_val* result = nullptr;
  yyjson_val* key = nullptr;
  yyjson_val* value = nullptr;
  size_t index = 0;
  size_t count = 0;
  yyjson_obj_foreach(object, index, count, key, value) {
    if (yyjson_equals_str(key, field)) {
      if (result != nullptr) {
        return nullptr;
      }
      result = value;
    }
  }
  return result;
}

// The portfolio can include an inconclusive engine alongside the winner.
// Check the top-level result, process exit, model and winning run together.
bool ValidSecReport(const std::string& out, int rc, const std::string& model) {
  if ((rc != 20 && rc != 10) || out.find('\0') != std::string::npos) {
    return false;
  }
  std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)> doc(
      yyjson_read(out.data(), out.size(), 0), yyjson_doc_free);
  if (!doc) {
    return false;
  }
  auto* root = yyjson_doc_get_root(doc.get());
  const char* expected = rc == 20 ? "safe" : "unsafe";
  auto* winner = UniqueField(root, "winner");
  auto* runs = UniqueField(root, "runs");
  if (!yyjson_equals_str(UniqueField(root, "schema"), "informal.check/1") ||
      !yyjson_equals_strn(UniqueField(root, "model"), model.data(), model.size()) ||
      !yyjson_equals_str(UniqueField(root, "verdict"), expected) || !yyjson_is_str(winner) ||
      !yyjson_is_arr(runs)) {
    return false;
  }
  bool matched = false;
  bool kind_seen = false;
  bool bmc_seen = false;
  for (size_t i = 0; i < yyjson_arr_size(runs); ++i) {
    auto* run = yyjson_arr_get(runs, i);
    auto* engine = UniqueField(run, "engine");
    auto* verdict = UniqueField(run, "verdict");
    const bool kind = yyjson_equals_str(engine, "informal-kind");
    const bool bmc = yyjson_equals_str(engine, "informal-bmc");
    if ((!kind && !bmc) || (kind && kind_seen) || (bmc && bmc_seen)) {
      return false;
    }
    kind_seen |= kind;
    bmc_seen |= bmc;
    if (yyjson_equals_str(verdict, "unknown")) {
      continue;
    }
    if (!yyjson_equals_str(verdict, expected)) {
      return false;
    }
    matched |= yyjson_equals_strn(winner, yyjson_get_str(engine), yyjson_get_len(engine));
  }
  return matched;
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
  std::error_code exists_ec;
  if (rc != 0 || !std::filesystem::exists(output_lib, exists_ec) || exists_ec) {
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
  if (mh.model_ptr_ == nullptr) {
    mh.Close();
    return std::unexpected(
        Error::Make(ErrorCode::kRuntime, "native model _create() returned null"));
  }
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
    if (const char* configured = std::getenv("SVPP_INFORMAL_BIN");
        configured != nullptr && configured[0] != '\0') {
      solver = configured;
    } else if (const char* env_bin = std::getenv("INFORMAL_BIN");
               env_bin != nullptr && env_bin[0] != '\0') {
      solver = env_bin;
    } else {
#ifdef _WIN32
      const auto found = FindExecutableInPath("informal.exe");
#else
      const auto found = FindExecutableInPath("informal");
#endif
      if (!found.has_value()) {
        return std::unexpected(Error::Make(
            ErrorCode::kRuntime,
            "informal binary not found (set SVPP_INFORMAL_BIN, INFORMAL_BIN, or add to PATH)"));
      }
      solver = *found;
    }
  }
  if (!std::filesystem::is_regular_file(solver, ec)) {
    return std::unexpected(Error::Make(
        ErrorCode::kRuntime, fmt::format("invalid informal executable: {}", solver.string())));
  }

  const std::string cmd =
      fmt::format("{} check --json --only informal-kind,informal-bmc --timeout 15 {} 2>/dev/null",
                  QuoteShellArg(solver), QuoteShellArg(miter_path));
  int rc = 0;
  const std::string out = RunCommandCapture(cmd, rc);
  if (!ValidSecReport(out, rc, miter_path.string())) {
    return std::unexpected(Error::Make(
        ErrorCode::kRuntime, fmt::format("invalid or inconclusive informal SEC report (rc={}): {}",
                                         rc, out.substr(0, 1024))));
  }
  return SecValidationResult{
      .equivalent = rc == 20,
      .counterexample_found = rc == 10,
      .solver_used = solver.string(),
      .solver_output = out,
      .miter_path = miter_path,
  };
}

}  // namespace svpp::sim
