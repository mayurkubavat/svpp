// =============================================================================
// libs/svpp_vpi/src/vpi_cocotb.cpp — VPI Dynamic Plugin Loader & `cocotb` Bridge
// =============================================================================
//
// @file vpi_cocotb.cpp
// @brief Isolates `dlopen`/`dlsym`/`dlclose` plugin loading and POSIX
//        `fork`/`execvp` (Win32 `CreateProcessA`) `cocotb` Python discovery
//        for Mac App Store (MAS) sandbox separation.
//
// Invariants:
//   - No hardcoded machine-specific Python paths; candidates come from
//     `python_override`, `PYGPI_PYTHON_BIN`, `SVPP_PYTHON_BIN`, `PYTHON3`, and
//     `PATH` (`python3`).
//   - POSIX `read()` and `waitpid()` retry on `EINTR`, and parsed probe lines
//     strip trailing `\r`.
// =============================================================================

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
#include <fmt/format.h>

#include <array>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/base/fs_util.hpp"
#include "vpi_internal.hpp"

namespace svpp::vpi {

namespace {

void* DynOpen(const char* path, bool global) noexcept {
#ifdef _WIN32
  (void)global;
  return static_cast<void*>(::LoadLibraryA(path));
#else
  return ::dlopen(path, RTLD_NOW | (global ? RTLD_GLOBAL : RTLD_LOCAL));
#endif
}

void* DynSym(void* lib, const char* sym) noexcept {
#ifdef _WIN32
  return reinterpret_cast<void*>(::GetProcAddress(static_cast<HMODULE>(lib), sym));
#else
  return ::dlsym(lib, sym);
#endif
}

std::string DynError() {
#ifdef _WIN32
  return fmt::format("Win32 error {}", ::GetLastError());
#else
  const char* err = ::dlerror();
  return err != nullptr ? std::string(err) : std::string();
#endif
}

void SetEnvVar(const char* name, const char* value) noexcept {
#ifdef _WIN32
  (void)::_putenv_s(name, value);
#else
  (void)::setenv(name, value, 1);
#endif
}

}  // namespace

void DynCloseLib(void* lib) noexcept {
#ifdef _WIN32
  ::FreeLibrary(static_cast<HMODULE>(lib));
#else
  ::dlclose(lib);
#endif
}

void VpiSession::AddSearchRoot(std::filesystem::path root) {
  if (!root.empty()) {
    impl_->search_roots.push_back(std::move(root));
  }
}

Status VpiSession::LoadPlugin(const std::filesystem::path& plugin_path, bool global_symbols) {
  return LoadPlugin(plugin_path, global_symbols, {});
}

Status VpiSession::LoadPlugin(const std::filesystem::path& plugin_path, bool global_symbols,
                              std::span<const std::filesystem::path> search_roots) {
  RetainVpiAbiSymbols();
  std::vector<std::filesystem::path> all_roots;
  all_roots.reserve(search_roots.size() + impl_->search_roots.size());
  all_roots.insert(all_roots.end(), search_roots.begin(), search_roots.end());
  all_roots.insert(all_roots.end(), impl_->search_roots.begin(), impl_->search_roots.end());

  auto has_existing_candidate = [&](const std::filesystem::path& p) -> bool {
    const auto cands = base::CollectSharedLibCandidates(p, all_roots);
    std::error_code ec;
    for (const auto& cand : cands) {
      if (std::filesystem::exists(cand, ec)) {
        return true;
      }
    }
    return false;
  };

  // Support standard `<lib_path>:<entry_symbol>` syntax (even with extensionless / -sv_root libs).
  const std::string raw_spec = plugin_path.string();
  std::filesystem::path lib_path = plugin_path;
  std::string entry_sym;
  if (!has_existing_candidate(plugin_path)) {
    const size_t colon = raw_spec.rfind(':');
    if (colon != std::string::npos && colon > 1u && colon + 1u < raw_spec.size()) {
      const std::filesystem::path candidate(raw_spec.substr(0, colon));
      if (has_existing_candidate(candidate)) {
        lib_path = candidate;
        entry_sym = raw_spec.substr(colon + 1u);
      }
    }
  }

  std::string lib_str = lib_path.string();
  // When an external cocotb runner invokes `sv++ --vpi libcocotbvpi_*.so`, preload `LIBPYTHON_LOC`
  // with `RTLD_GLOBAL` and keep CPython resident so Python extensions resolve cleanly.
  std::error_code ec;
  const bool looks_like_cocotb =
      (lib_str.find("cocotb") != std::string::npos || lib_str.find("libgpi") != std::string::npos);
  if (looks_like_cocotb) {
    global_symbols = true;
    impl_->keep_libs_open = true;
    if (const char* libpy = std::getenv("LIBPYTHON_LOC");
        libpy != nullptr && libpy[0] != '\0' && std::filesystem::exists(libpy, ec)) {
      (void)DynOpen(libpy, /*global=*/true);
    }
  }

  const auto candidates = base::CollectSharedLibCandidates(lib_path, all_roots);
  void* lib = nullptr;
  std::string last_err;
  bool tried_existing = false;
  for (const std::filesystem::path& cand : candidates) {
    std::error_code cand_ec;
    if (!std::filesystem::exists(cand, cand_ec)) {
      continue;
    }
    tried_existing = true;
    const std::string cand_s = cand.string();
    lib = DynOpen(cand_s.c_str(), global_symbols);
    if (lib != nullptr) {
      lib_str = cand_s;
      break;
    }
    last_err = DynError();
  }
  if (lib == nullptr && !tried_existing) {
    lib = DynOpen(lib_str.c_str(), global_symbols);
    if (lib == nullptr) {
      last_err = DynError();
    }
  }
  if (lib == nullptr) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("failed to load VPI plugin '{}': {}", lib_str, last_err)));
  }
  impl_->loaded_libs.push_back(lib);

  using StartupFn = void (*)();
  if (!entry_sym.empty()) {
    void* fn = DynSym(lib, entry_sym.c_str());
    if (fn == nullptr) {
      return std::unexpected(Error::Make(
          ErrorCode::kRuntime,
          fmt::format("VPI plugin '{}' missing entry symbol '{}'", lib_str, entry_sym)));
    }
    reinterpret_cast<StartupFn>(fn)();
    return OkStatus();
  }

  void* sym = DynSym(lib, "vlog_startup_routines");
  if (sym == nullptr) {
    void* boot = DynSym(lib, "vlog_startup_routines_bootstrap");
    if (boot != nullptr) {
      reinterpret_cast<StartupFn>(boot)();
      return OkStatus();
    }
    return std::unexpected(
        Error::Make(ErrorCode::kRuntime, "VPI plugin missing 'vlog_startup_routines' table"));
  }
  auto* table = reinterpret_cast<StartupFn*>(sym);
  for (size_t i = 0; table[i] != nullptr; ++i) {
    table[i]();
  }
  return OkStatus();
}

Status VpiSession::LoadCocotb(const CocotbEnv& env, std::string_view test_module,
                              const std::optional<std::filesystem::path>& pythonpath) {
  // Export cocotb 2.x + 1.9.x GPI/PyGPI runtime environment variables before loading
  // `libcocotbvpi`.
  const std::string mod_str(test_module);
  SetEnvVar("COCOTB_TEST_MODULES", mod_str.c_str());
  SetEnvVar("MODULE", mod_str.c_str());
  const std::string libpy_str = env.libpython.string();
  const std::string pybin_str = env.python_bin.string();
  SetEnvVar("LIBPYTHON_LOC", libpy_str.c_str());
  SetEnvVar("PYGPI_PYTHON_BIN", pybin_str.c_str());
  if (!env.pygpi_entry.empty()) {
    SetEnvVar("PYGPI_ENTRY_POINT", env.pygpi_entry.c_str());
    const std::string gpi_users =
        !env.libpython.empty() ? (libpy_str + ";" + env.pygpi_entry) : env.pygpi_entry;
    SetEnvVar("GPI_USERS", gpi_users.c_str());
  }

  if (pythonpath.has_value()) {
    std::string pp = pythonpath->string();
    if (const char* cur = std::getenv("PYTHONPATH"); cur != nullptr && cur[0] != '\0') {
#ifdef _WIN32
      pp += ';';
#else
      pp += ':';
#endif
      pp += cur;
    }
    SetEnvVar("PYTHONPATH", pp.c_str());
  }

  // Keep CPython / libgpi resident for process lifetime (CPython cannot safely dlclose/reinit).
  impl_->keep_libs_open = true;
  std::error_code ec;
  if (!env.libpython.empty() && std::filesystem::exists(env.libpython, ec)) {
    (void)DynOpen(libpy_str.c_str(), /*global=*/true);
  }
  return LoadPlugin(env.vpi_lib, /*global_symbols=*/true);
}

Result<CocotbEnv> DiscoverCocotbEnv(std::optional<std::filesystem::path> python_override) {
  std::vector<std::filesystem::path> candidates;
  if (python_override.has_value()) {
    candidates.push_back(*python_override);
  } else {
    for (const char* env_name : {"PYGPI_PYTHON_BIN", "SVPP_PYTHON_BIN", "PYTHON3"}) {
      if (const char* env_py = std::getenv(env_name); env_py != nullptr && env_py[0] != '\0') {
        candidates.emplace_back(env_py);
      }
    }
    candidates.emplace_back("python3");
  }

  // Version-adaptive probe: supports cocotb 2.x (`cocotb_tools.config`) AND falls back to
  // cocotb 1.9.x (`cocotb.config`) for legacy pyuvm 3.x environments.
  constexpr const char* kProbe =
      "import os, sys, cocotb, find_libpython\n"
      "ver = getattr(cocotb, '__version__', '')\n"
      "is_1x = 0\n"
      "try:\n"
      "    import cocotb_tools.config as c\n"
      "    pygpi = str(c.pygpi_entry_point())\n"
      "except ImportError:\n"
      "    import cocotb.config as c\n"
      "    is_1x = 1\n"
      "    pygpi = ''\n"
      "vpi = os.environ.get('SVPP_VPI_LIB', '')\n"
      "if not vpi:\n"
      "    for sim in ('dsim', 'modelsim', 'icarus'):\n"
      "        try:\n"
      "            p = str(c.lib_name_path('vpi', sim))\n"
      "            if os.path.exists(p):\n"
      "                vpi = p\n"
      "                break\n"
      "        except Exception:\n"
      "            pass\n"
      "print('VER=' + ver)\n"
      "print('IS1X=' + str(is_1x))\n"
      "print('VPI=' + vpi)\n"
      "print('LIBS=' + str(getattr(c, 'libs_dir', '')))\n"
      "print('LIBPYTHON=' + str(find_libpython.find_libpython() or ''))\n"
      "print('PYGPI=' + pygpi)\n";

  for (const auto& py : candidates) {
    std::string out;
#ifdef _WIN32
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE rd = nullptr;
    HANDLE wr = nullptr;
    if (!::CreatePipe(&rd, &wr, &sa, 0)) {
      continue;
    }
    (void)::SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr;
    si.hStdError = ::GetStdHandle(STD_ERROR_HANDLE);
    si.hStdInput = ::GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION pi{};
    std::string cmdline = fmt::format("\"{}\" -c \"{}\"", py.string(), kProbe);
    const BOOL ok = ::CreateProcessA(nullptr, cmdline.data(), nullptr, nullptr, TRUE,
                                     CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    ::CloseHandle(wr);
    if (!ok) {
      ::CloseHandle(rd);
      continue;
    }
    std::array<char, 512> buf{};
    DWORD nread = 0;
    while (::ReadFile(rd, buf.data(), static_cast<DWORD>(buf.size()), &nread, nullptr) &&
           nread > 0) {
      out.append(buf.data(), static_cast<size_t>(nread));
    }
    ::CloseHandle(rd);
    (void)::WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exit_code = 1;
    (void)::GetExitCodeProcess(pi.hProcess, &exit_code);
    ::CloseHandle(pi.hProcess);
    ::CloseHandle(pi.hThread);
    if (exit_code != 0) {
      continue;
    }
#else
    std::array<int, 2> fds{-1, -1};
    if (::pipe(fds.data()) != 0) {
      continue;
    }
    const pid_t pid = ::fork();
    if (pid < 0) {
      ::close(fds[0]);
      ::close(fds[1]);
      continue;
    }
    if (pid == 0) {
      ::close(fds[0]);
      (void)::dup2(fds[1], STDOUT_FILENO);
      ::close(fds[1]);
      std::string py_str = py.string();
      std::string flag_c = "-c";
      std::string probe_str(kProbe);
      std::array<char*, 4> argv{py_str.data(), flag_c.data(), probe_str.data(), nullptr};
      ::execvp(py_str.c_str(), argv.data());
      ::_exit(127);
    }
    ::close(fds[1]);
    std::array<char, 512> buf{};
    while (true) {
      const ssize_t n = ::read(fds[0], buf.data(), buf.size());
      if (n < 0) {
        if (errno == EINTR) {
          continue;
        }
        break;
      }
      if (n == 0) {
        break;
      }
      out.append(buf.data(), static_cast<size_t>(n));
    }
    ::close(fds[0]);
    int status = 0;
    pid_t wrc = -1;
    do {
      wrc = ::waitpid(pid, &status, 0);
    } while (wrc < 0 && errno == EINTR);
    if (wrc < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
      continue;
    }
#endif

    CocotbEnv env;
    env.python_bin = py;
    size_t pos = 0;
    while (pos < out.size()) {
      size_t nl = out.find('\n', pos);
      if (nl == std::string::npos) {
        nl = out.size();
      }
      std::string_view line(out.data() + pos, nl - pos);
      if (!line.empty() && line.back() == '\r') {
        line.remove_suffix(1u);
      }
      pos = nl + 1u;
      if (line.starts_with("VER=")) {
        env.cocotb_version = std::string(line.substr(4));
      } else if (line.starts_with("IS1X=")) {
        env.is_cocotb_1x = (line.substr(5) == "1");
      } else if (line.starts_with("VPI=")) {
        env.vpi_lib = std::string(line.substr(4));
      } else if (line.starts_with("LIBS=")) {
        env.libs_dir = std::string(line.substr(5));
      } else if (line.starts_with("LIBPYTHON=")) {
        env.libpython = std::string(line.substr(10));
      } else if (line.starts_with("PYGPI=")) {
        env.pygpi_entry = std::string(line.substr(6));
      }
    }
    std::error_code ec;
    if (!env.vpi_lib.empty() && std::filesystem::exists(env.vpi_lib, ec) &&
        !env.libpython.empty()) {
      return env;
    }
  }
  return std::unexpected(
      Error::Make(ErrorCode::kIo, "cocotb (2.x or 1.9.x) Python environment not found on host"));
}

}  // namespace svpp::vpi
