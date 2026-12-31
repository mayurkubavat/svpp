// =============================================================================
// libs/svpp_dpi/src/dpi_export_stub_gen.cpp — Dynamic C Export Symbol Stubs
// =============================================================================
//
// @file dpi_export_stub_gen.cpp
// @brief Generates and globally loads minimal native assembly tail-jump stubs
//        for IEEE 1800-2023 §35.7/§35.8 `export "DPI-C"` functions and tasks so
//        standard C `extern` declarations resolve directly via `dlopen`.
//
// Invariants:
//   - Every `exp.c_name` is strictly validated as `[A-Za-z_][A-Za-z0-9_]*`
//     (length <= 256) before any shim slot allocation or assembly emission.
//   - Stub compilation uses argv-only `posix_spawn` (never `system()` or a
//     shell) inside a private `0700` directory created via `::mkdtemp()` and is
//     disabled under `SVPP_MAS_SANDBOX` and `_WIN32`.
//   - Temporary `.s` sources are removed immediately after compilation, and
//     loaded stub shared libraries plus their private temp directories are
//     closed and removed on `Detach()` (when no user libraries are open) or
//     `~DpiRuntime()` after unloading user libraries.
// =============================================================================

#include <fmt/format.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "dpi_internal.hpp"
#include "svpp/dpi/dpi.hpp"

#if !defined(SVPP_MAS_SANDBOX) && !defined(_WIN32)
#include <dlfcn.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace svpp::dpi {

namespace {

constexpr size_t kMaxExportIdentLen = 256u;

[[nodiscard]] bool IsValidCIdentifier(std::string_view name) noexcept {
  if (name.empty() || name.size() > kMaxExportIdentLen) {
    return false;
  }
  const auto is_start = [](char c) noexcept {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
  };
  const auto is_cont = [&](char c) noexcept { return is_start(c) || (c >= '0' && c <= '9'); };
  if (!is_start(name[0])) {
    return false;
  }
  for (size_t i = 1; i < name.size(); ++i) {
    if (!is_cont(name[i])) {
      return false;
    }
  }
  return true;
}

#if !defined(SVPP_MAS_SANDBOX) && !defined(_WIN32) && (defined(__aarch64__) || defined(__x86_64__))

struct StubBinding {
  std::string c_name;
  uint32_t slot = 0;
};

struct ExportStubLibrary {
  void* dl_handle = nullptr;
  std::filesystem::path stub_dir;

  ~ExportStubLibrary() {
    if (dl_handle != nullptr) {
      ::dlclose(dl_handle);
      dl_handle = nullptr;
    }
    if (!stub_dir.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(stub_dir, ec);
    }
  }
};

[[nodiscard]] std::optional<std::filesystem::path> FindExecutableInPath(std::string_view name) {
  const char* path_env = std::getenv("PATH");
  if (path_env == nullptr || path_env[0] == '\0') {
    return std::nullopt;
  }
  std::string_view remaining(path_env);
  std::error_code ec;
  while (!remaining.empty()) {
    const size_t pos = remaining.find(':');
    const std::string_view dir =
        (pos == std::string_view::npos) ? remaining : remaining.substr(0, pos);
    if (!dir.empty()) {
      const std::filesystem::path cand = std::filesystem::path(dir) / std::string(name);
      if (std::filesystem::is_regular_file(cand, ec) && !ec && ::access(cand.c_str(), X_OK) == 0) {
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

[[nodiscard]] std::optional<std::filesystem::path> FindCCompiler() {
  for (const std::string_view name : {"clang", "cc", "gcc"}) {
    if (auto found = FindExecutableInPath(name); found.has_value()) {
      return found;
    }
  }
  std::error_code ec;
  for (const char* fallback : {"/usr/bin/clang", "/usr/bin/cc", "/usr/bin/gcc"}) {
    const std::filesystem::path p(fallback);
    if (std::filesystem::is_regular_file(p, ec) && !ec && ::access(p.c_str(), X_OK) == 0) {
      return p;
    }
  }
  return std::nullopt;
}

[[nodiscard]] std::string EmitExportStubAssembly(const std::vector<StubBinding>& bindings) {
  std::string out;
  out.reserve(bindings.size() * 96u + 64u);
  out += ".text\n";
  for (const StubBinding& b : bindings) {
#if defined(__APPLE__)
    const std::string pub_sym = "_" + b.c_name;
    const std::string dst_sym = fmt::format("_svpp_dpi_export_shim_{}", b.slot);
#else
    const std::string pub_sym = b.c_name;
    const std::string dst_sym = fmt::format("svpp_dpi_export_shim_{}", b.slot);
#endif
#if defined(__aarch64__)
    out += fmt::format(".globl {}\n.p2align 2\n{}:\n  b {}\n", pub_sym, pub_sym, dst_sym);
#elif defined(__x86_64__)
#if defined(__APPLE__)
    out += fmt::format(".globl {}\n.p2align 4\n{}:\n  jmp {}\n", pub_sym, pub_sym, dst_sym);
#else
    out += fmt::format(".globl {}\n.p2align 4\n{}:\n  jmp {}@PLT\n", pub_sym, pub_sym, dst_sym);
#endif
#endif
  }
#if defined(__linux__)
  out += ".section .note.GNU-stack,\"\",@progbits\n";
#endif
  return out;
}

/// Spawns `exe` with explicit argument vector (never invoking a shell), capturing stdout/stderr.
[[nodiscard]] int SpawnCompilerCapture(const std::filesystem::path& exe,
                                       const std::vector<std::string>& args,
                                       std::string& diag_out) {
  diag_out.clear();
  std::vector<std::string> owned;
  owned.reserve(args.size() + 1u);
  owned.push_back(exe.string());
  for (const std::string& a : args) {
    owned.push_back(a);
  }
  std::vector<char*> argv;
  argv.reserve(owned.size() + 1u);
  for (std::string& s : owned) {
    argv.push_back(s.data());
  }
  argv.push_back(nullptr);

  int pipefd[2] = {-1, -1};
  if (::pipe(pipefd) != 0) {
    diag_out = "pipe() failed";
    return -1;
  }

  posix_spawn_file_actions_t actions;
  ::posix_spawn_file_actions_init(&actions);
  ::posix_spawn_file_actions_addclose(&actions, pipefd[0]);
  ::posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDOUT_FILENO);
  ::posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDERR_FILENO);
  if (pipefd[1] != STDOUT_FILENO && pipefd[1] != STDERR_FILENO) {
    ::posix_spawn_file_actions_addclose(&actions, pipefd[1]);
  }

  pid_t pid = -1;
  const int spawn_rc =
      ::posix_spawn(&pid, owned[0].c_str(), &actions, nullptr, argv.data(), environ);
  ::posix_spawn_file_actions_destroy(&actions);
  ::close(pipefd[1]);

  if (spawn_rc != 0) {
    ::close(pipefd[0]);
    diag_out = fmt::format("posix_spawn('{}') failed (errno={})", owned[0], spawn_rc);
    return -1;
  }

  std::array<char, 512> buf{};
  for (;;) {
    const ssize_t n = ::read(pipefd[0], buf.data(), buf.size());
    if (n > 0) {
      diag_out.append(buf.data(), static_cast<size_t>(n));
    } else if (n < 0 && errno == EINTR) {
      continue;
    } else {
      break;
    }
  }
  ::close(pipefd[0]);

  int status = 0;
  while (::waitpid(pid, &status, 0) < 0) {
    if (errno == EINTR) {
      continue;
    }
    return -1;
  }
  return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : 1;
}

#endif  // !defined(SVPP_MAS_SANDBOX) && !defined(_WIN32) && (defined(__aarch64__) ||
        // defined(__x86_64__))

}  // namespace

void DpiRuntime::ExportStubDeleter::operator()(void* p) const noexcept {
#if !defined(SVPP_MAS_SANDBOX) && !defined(_WIN32) && (defined(__aarch64__) || defined(__x86_64__))
  delete static_cast<ExportStubLibrary*>(p);
#else
  (void)p;
#endif
}

Status DpiRuntime::PrepareExportStubs(const ir::SimDesign& design) {
  if (!libs_.empty() && export_stub_ != nullptr) {
    return std::unexpected(Error::Make(
        ErrorCode::kRuntime,
        "cannot replace active DPI-C export stubs while user -sv_lib libraries are loaded"));
  }
  export_stub_.reset();
  if (design.dpi_exports.empty()) {
    return OkStatus();
  }

  // Pass 1: validate and deduplicate all export identifiers before allocating any shim slots.
  std::vector<std::string> unique_names;
  std::unordered_set<std::string> seen;
  unique_names.reserve(design.dpi_exports.size());
  for (const ir::SimDpiExport& exp : design.dpi_exports) {
    if (!IsValidCIdentifier(exp.c_name)) {
      return std::unexpected(Error::Make(
          ErrorCode::kRuntime, fmt::format("invalid DPI-C export identifier '{}'", exp.c_name)));
    }
    if (seen.insert(exp.c_name).second) {
      unique_names.push_back(exp.c_name);
    }
  }

#if !defined(SVPP_MAS_SANDBOX) && !defined(_WIN32) && (defined(__aarch64__) || defined(__x86_64__))
  // Pass 2: reserve shim slots for all validated export names.
  std::vector<StubBinding> bindings;
  bindings.reserve(unique_names.size());
  for (const std::string& c_name : unique_names) {
    const auto slot = detail::RegisterExportShimSlotIndex(c_name);
    if (!slot.has_value()) {
      return std::unexpected(
          Error::Make(ErrorCode::kRuntime,
                      fmt::format("DPI-C export shim capacity ({}) exhausted while preparing '{}'",
                                  detail::ExportShimCapacity(), c_name)));
    }
    bindings.push_back(StubBinding{.c_name = c_name, .slot = *slot});
  }

  RetainDpiAbiSymbols();

  const auto compiler = FindCCompiler();
  if (!compiler.has_value()) {
    return std::unexpected(Error::Make(
        ErrorCode::kRuntime,
        "cannot generate DPI-C export C symbol stubs: no clang/cc/gcc compiler found in PATH"));
  }

  std::error_code ec;
  const std::filesystem::path tmp_root = std::filesystem::temp_directory_path(ec);
  if (ec || tmp_root.empty()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo,
                    fmt::format("failed to locate temporary directory for DPI-C export stubs: {}",
                                ec.message())));
  }

  std::string dir_tmpl = (tmp_root / "svpp_dpi_expstub_XXXXXX").string();
  char* created_dir = ::mkdtemp(dir_tmpl.data());
  if (created_dir == nullptr) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("mkdtemp() failed for DPI-C export stubs (errno={})", errno)));
  }
  const std::filesystem::path stub_dir(created_dir);
  const std::filesystem::path asm_path = stub_dir / "stubs.s";
#if defined(__APPLE__)
  const std::filesystem::path lib_path = stub_dir / "stubs.dylib";
#else
  const std::filesystem::path lib_path = stub_dir / "stubs.so";
#endif

  {
    std::ofstream ofs(asm_path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
      std::filesystem::remove_all(stub_dir, ec);
      return std::unexpected(Error::Make(
          ErrorCode::kIo,
          fmt::format("failed to write DPI-C export stub assembly '{}'", asm_path.string())));
    }
    ofs << EmitExportStubAssembly(bindings);
    if (!ofs.good()) {
      ofs.close();
      std::filesystem::remove_all(stub_dir, ec);
      return std::unexpected(Error::Make(
          ErrorCode::kIo,
          fmt::format("failed writing DPI-C export stub assembly '{}'", asm_path.string())));
    }
  }

  std::vector<std::string> compile_args;
#if defined(__APPLE__)
  compile_args = {"-x", "assembler",       "-dynamiclib",    "-undefined", "dynamic_lookup",
                  "-o", lib_path.string(), asm_path.string()};
#else
  compile_args = {"-x", "assembler",       "-shared",        "-fPIC",
                  "-o", lib_path.string(), asm_path.string()};
#endif

  std::string diag;
  const int rc = SpawnCompilerCapture(*compiler, compile_args, diag);
  std::filesystem::remove(asm_path, ec);
  if (rc != 0) {
    std::filesystem::remove_all(stub_dir, ec);
    return std::unexpected(Error::Make(
        ErrorCode::kRuntime, fmt::format("failed compiling DPI-C export stub library with '{}': {}",
                                         compiler->string(), diag)));
  }

  void* dl_handle = ::dlopen(lib_path.c_str(), RTLD_NOW | RTLD_GLOBAL);
  if (dl_handle == nullptr) {
    const char* dl_err = ::dlerror();
    std::filesystem::remove_all(stub_dir, ec);
    return std::unexpected(
        Error::Make(ErrorCode::kRuntime,
                    fmt::format("dlopen('{}', RTLD_NOW | RTLD_GLOBAL) failed: {}",
                                lib_path.string(), dl_err != nullptr ? dl_err : "unknown error")));
  }

  export_stub_.reset(new ExportStubLibrary{.dl_handle = dl_handle, .stub_dir = stub_dir});
#else
  for (const std::string& c_name : unique_names) {
    if (!detail::RegisterExportShimSlotIndex(c_name).has_value()) {
      return std::unexpected(
          Error::Make(ErrorCode::kRuntime,
                      fmt::format("DPI-C export shim capacity ({}) exhausted while preparing '{}'",
                                  detail::ExportShimCapacity(), c_name)));
    }
  }
#endif

  return OkStatus();
}

namespace {

[[nodiscard]] std::string FormatCExportReturnType(const ir::SimSubprogram& sub) {
  if (sub.is_task) return "int";
  if (sub.returns_void || sub.return_dpi_type == ir::DpiTypeKind::kVoid) return "void";
  switch (sub.return_dpi_type) {
    case ir::DpiTypeKind::kInt8: return sub.return_signed ? "int8_t" : "uint8_t";
    case ir::DpiTypeKind::kInt16: return sub.return_signed ? "int16_t" : "uint16_t";
    case ir::DpiTypeKind::kInt32: return "int32_t";
    case ir::DpiTypeKind::kUint32: return "uint32_t";
    case ir::DpiTypeKind::kInt64: return sub.return_signed ? "int64_t" : "uint64_t";
    case ir::DpiTypeKind::kReal: return "double";
    case ir::DpiTypeKind::kShortReal: return "float";
    case ir::DpiTypeKind::kString: return "const char*";
    case ir::DpiTypeKind::kChandle: return "void*";
    case ir::DpiTypeKind::kBitScalar: return "svBit";
    case ir::DpiTypeKind::kLogicScalar: return "svLogic";
    case ir::DpiTypeKind::kBitVec: return "svBitVecVal";
    case ir::DpiTypeKind::kLogicVec: return "svLogicVecVal";
    case ir::DpiTypeKind::kUnpackedStruct: return "void*";
    case ir::DpiTypeKind::kVoid: return "void";
  }
  return "int32_t";
}

[[nodiscard]] std::string FormatCExportArgType(const ir::SubprogramArgMeta& arg) {
  const bool is_in = (arg.dir == ir::ArgDir::kInput);
  if (arg.is_open_array) return is_in ? "const svOpenArrayHandle" : "svOpenArrayHandle";
  if (!arg.dpi_fixed_dims.empty() || arg.dpi_type == ir::DpiTypeKind::kUnpackedStruct) {
    return is_in ? "const void*" : "void*";
  }
  switch (arg.dpi_type) {
    case ir::DpiTypeKind::kLogicVec: return is_in ? "const svLogicVecVal*" : "svLogicVecVal*";
    case ir::DpiTypeKind::kBitVec: return is_in ? "const svBitVecVal*" : "svBitVecVal*";
    case ir::DpiTypeKind::kString: return is_in ? "const char*" : "const char**";
    case ir::DpiTypeKind::kChandle: return is_in ? "void*" : "void**";
    case ir::DpiTypeKind::kReal: return is_in ? "double" : "double*";
    case ir::DpiTypeKind::kShortReal: return is_in ? "float" : "float*";
    case ir::DpiTypeKind::kBitScalar: return is_in ? "svBit" : "svBit*";
    case ir::DpiTypeKind::kLogicScalar: return is_in ? "svLogic" : "svLogic*";
    case ir::DpiTypeKind::kInt8:
      return is_in ? (arg.is_signed ? "int8_t" : "uint8_t")
                   : (arg.is_signed ? "int8_t*" : "uint8_t*");
    case ir::DpiTypeKind::kInt16:
      return is_in ? (arg.is_signed ? "int16_t" : "uint16_t")
                   : (arg.is_signed ? "int16_t*" : "uint16_t*");
    case ir::DpiTypeKind::kUint32: return is_in ? "uint32_t" : "uint32_t*";
    case ir::DpiTypeKind::kInt64:
      return is_in ? (arg.is_signed ? "int64_t" : "uint64_t")
                   : (arg.is_signed ? "int64_t*" : "uint64_t*");
    case ir::DpiTypeKind::kVoid:
    case ir::DpiTypeKind::kInt32: return is_in ? "int32_t" : "int32_t*";
    case ir::DpiTypeKind::kUnpackedStruct: return is_in ? "const void*" : "void*";
  }
  return is_in ? "int32_t" : "int32_t*";
}

}  // namespace

Status EmitDpiExportStubSource(const ir::SimDesign& design, std::ostream& out) {
  out << "/* Generated by sv++ (hermetic IEEE 1800-2023 Clause 35 DPI-C export stubs). */\n"
      << "#include <stddef.h>\n"
      << "#include <stdint.h>\n"
      << "#include <string.h>\n\n"
      << "#ifndef SVPP_DPI_EXPORT_API\n"
      << "#ifdef _WIN32\n"
      << "#define SVPP_DPI_EXPORT_API __declspec(dllexport)\n"
      << "#elif defined(__GNUC__) || defined(__clang__)\n"
      << "#define SVPP_DPI_EXPORT_API __attribute__((visibility(\"default\")))\n"
      << "#else\n"
      << "#define SVPP_DPI_EXPORT_API\n"
      << "#endif\n"
      << "#endif\n\n"
      << "#ifdef __cplusplus\n"
      << "extern \"C\" {\n"
      << "#endif\n\n"
      << "#if !defined(SVPP_DPI_SVDPI_H) && !defined(INCLUDED_SVDPI)\n"
      << "typedef uint8_t svBit;\n"
      << "typedef uint8_t svLogic;\n"
      << "typedef uint32_t svBitVecVal;\n"
      << "typedef struct t_vpi_vecval { uint32_t aval; uint32_t bval; } svLogicVecVal;\n"
      << "typedef void* svOpenArrayHandle;\n"
      << "#endif\n"
      << "#ifndef SVPP_DPI_SVDPI_H\n"
      << "extern void* svpp_dpi_get_export_shim(const char* name);\n"
      << "#endif\n\n";

  std::unordered_set<std::string> seen;
  for (const ir::SimDpiExport& exp : design.dpi_exports) {
    if (!IsValidCIdentifier(exp.c_name)) {
      return std::unexpected(Error::Make(
          ErrorCode::kRuntime, fmt::format("invalid DPI-C export identifier '{}'", exp.c_name)));
    }
    if (!seen.insert(exp.c_name).second) continue;

    const ir::SimSubprogram* sub =
        (exp.subprogram_id < design.subprograms.size()) ? &design.subprograms[exp.subprogram_id]
                                                        : nullptr;
    const std::string ret_ty = (sub != nullptr) ? FormatCExportReturnType(*sub) : "void";
    std::string param_types;
    std::string param_decls;
    std::string call_args;
    if (sub == nullptr || sub->args.empty()) {
      param_types = "void";
      param_decls = "void";
    } else {
      for (size_t i = 0u; i < sub->args.size(); ++i) {
        if (i > 0u) {
          param_types += ", ";
          param_decls += ", ";
          call_args += ", ";
        }
        const std::string aty = FormatCExportArgType(sub->args[i]);
        param_types += aty;
        param_decls += fmt::format("{} arg{}", aty, i);
        call_args += fmt::format("arg{}", i);
      }
    }

    out << "SVPP_DPI_EXPORT_API " << ret_ty << " " << exp.c_name << "(" << param_decls << ") {\n"
        << "  typedef " << ret_ty << " (*svpp_exp_fn_t)(" << param_types << ");\n"
        << "  void* raw = svpp_dpi_get_export_shim(\"" << exp.c_name << "\");\n"
        << "  svpp_exp_fn_t fn = (svpp_exp_fn_t)0;\n"
        << "  if (raw != (void*)0) {\n"
        << "    memcpy(&fn, &raw, sizeof(fn));\n"
        << "  }\n";
    if (ret_ty == "void") {
      out << "  if (fn != (svpp_exp_fn_t)0) {\n"
          << "    fn(" << call_args << ");\n"
          << "  }\n";
    } else {
      out << "  if (fn == (svpp_exp_fn_t)0) {\n"
          << "    " << ret_ty << " zero_ret;\n"
          << "    memset(&zero_ret, 0, sizeof(zero_ret));\n"
          << "    return zero_ret;\n"
          << "  }\n"
          << "  return fn(" << call_args << ");\n";
    }
    out << "}\n\n";
  }

  out << "#ifdef __cplusplus\n"
      << "}\n"
      << "#endif\n";
  if (!out.good()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "failed writing DPI-C export stub source stream"));
  }
  return OkStatus();
}

Status WriteDpiExportStubFile(const ir::SimDesign& design, const std::filesystem::path& out_path) {
  std::error_code ec;
  if (out_path.has_parent_path()) {
    std::filesystem::create_directories(out_path.parent_path(), ec);
    if (ec) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo,
                      fmt::format("failed creating parent directory for '{}': {}",
                                  out_path.string(), ec.message())));
    }
  }
  std::ofstream ofs(out_path, std::ios::binary | std::ios::trunc);
  if (!ofs.is_open()) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("failed opening '{}' for writing", out_path.string())));
  }
  SVPP_RETURN_IF_ERROR(EmitDpiExportStubSource(design, ofs));
  ofs.flush();
  if (!ofs.good()) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("failed flushing '{}'", out_path.string())));
  }
  return OkStatus();
}

}  // namespace svpp::dpi
